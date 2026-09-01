#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <mmsystem.h>
#include <winver.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include "scssdk_telemetry.h"
#include "common/scssdk_telemetry_common_gameplay_events.h"
#include "common/scssdk_telemetry_truck_common_channels.h"
#include "eurotrucks2/scssdk_eut2.h"

namespace radar {
struct Camera { double x, y, z; };
struct Placement { float x, y, z; std::int16_t cx, cz; float rotation[4]; };
static_assert(sizeof(Placement) == 32);
struct Signature { std::uintptr_t rva; std::size_t size; std::uint32_t hash; };
// Entire native method fingerprints, not wildcards; ETS2 1.60.1.7 x64 only.
constexpr Signature kSignatures[] = {
    {0xA4BA70, 0x3E, 0x5256B9D9}, {0xA4BAB0, 0x22, 0xBC923FC7},
    {0xA4BBF0, 0x2D7, 0x27FDB8D4}, {0xA4BED0, 0x1E, 0xB939C909},
    {0x446A00, 0x90, 0x8FE438C3}, {0xA4BF10, 0x181, 0xA7586A79},
};
constexpr std::uintptr_t kVtable = 0x21D30C0;
constexpr std::size_t kSlotOffsets[] = {0, 8, 0x60, 0x68};
constexpr std::uintptr_t kOriginalRvas[] = {0xA4BA70, 0xA4BAB0, 0xA4BBF0, 0xA4BED0};
using InitFunction = std::uintptr_t(__fastcall *)(void *, void *, const void *, void *, unsigned char);
using DestroyFunction = void *(__fastcall *)(void *, unsigned int);
using ReleaseFunction = std::uintptr_t(__fastcall *)(void *);
using UpdateFunction = std::uintptr_t(__fastcall *)(void *, void *, unsigned char);
using GetPlacement = const Placement *(__fastcall *)(void *);

HMODULE module = nullptr;
scs_log_t game_log = nullptr;
InitFunction original_init = nullptr;
DestroyFunction original_destroy = nullptr;
ReleaseFunction original_release = nullptr;
UpdateFunction original_update = nullptr;
GetPlacement get_placement = nullptr;
unsigned char *game_base = nullptr;
std::atomic<bool> discovery{false}, enabled{true}, driving{false}, running{false};
std::atomic<unsigned long long> captures{0}, removals{0}, capture_errors{0};
std::atomic<unsigned long long> alerts{0}, beeps{0}, audio_errors{0};
std::atomic<unsigned long long> camera_fines{0}, police_fines{0};
std::atomic<float> speed_mps{0.0f};
std::atomic<ULONGLONG> speed_tick{0};
std::mutex camera_mutex, state_mutex;
std::unordered_map<std::uintptr_t, Camera> cameras;
scs_value_dplacement_t truck{};
ULONGLONG truck_tick = 0;
bool truck_valid = false;
thread_local unsigned int init_depth = 0;
HANDLE stop_event = nullptr;
std::thread worker;

struct Config {
    int radius = 1200, min_interval = 140, max_interval = 2400, duration = 65;
    int min_hz = 900, max_hz = 1450, cone = 120, max_height = 50;
    bool custom_wav = true;
} config;
std::wstring wav_path;

void Log(scs_log_type_t level, const char *message) {
    if (game_log) game_log(level, message);
}
void CountsLog(const char *event) {
    char message[320];
    std::size_t count;
    { std::lock_guard<std::mutex> lock(camera_mutex); count = cameras.size(); }
    std::snprintf(message, sizeof(message),
        "[HotColdRadar] %s: active=%zu captured=%llu removed=%llu errors=%llu alerts=%llu beeps=%llu audio_errors=%llu camera_fines=%llu police_fines=%llu.",
        event, count, captures.load(), removals.load(), capture_errors.load(),
        alerts.load(), beeps.load(), audio_errors.load(), camera_fines.load(), police_fines.load());
    Log(SCS_LOG_TYPE_message, message);
}

std::uint32_t Fingerprint(const unsigned char *bytes, std::size_t size) {
    std::uint32_t hash = 2166136261u;
    for (std::size_t i = 0; i < size; ++i) hash = (hash ^ bytes[i]) * 16777619u;
    return hash;
}

bool VerifyImage(unsigned char *base, std::size_t size) {
    if (!base || size < kVtable + 0x110) return false;
    for (const auto &s : kSignatures) {
        if (s.rva + s.size > size || Fingerprint(base + s.rva, s.size) != s.hash) return false;
    }
    for (std::size_t i = 0; i < 4; ++i) {
        void *value;
        std::memcpy(&value, base + kVtable + kSlotOffsets[i], sizeof(value));
        if (value != base + kOriginalRvas[i]) return false;
    }
    // The action slot must remain the genuine camera-fine handler.
    void *action;
    std::memcpy(&action, base + kVtable + 0xF0, sizeof(action));
    return action == base + 0xA4BF10;
}

bool ExactVersion() {
    wchar_t path[32768];
    if (!GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)))) return false;
    DWORD unused = 0;
    const DWORD length = GetFileVersionInfoSizeW(path, &unused);
    if (!length || length > 1024 * 1024) return false;
    std::string bytes(length, '\0');
    if (!GetFileVersionInfoW(path, 0, length, bytes.data())) return false;
    VS_FIXEDFILEINFO *info = nullptr;
    UINT info_size = 0;
    return VerQueryValueW(bytes.data(), L"\\", reinterpret_cast<void **>(&info), &info_size) &&
        info && info_size >= sizeof(*info) && info->dwFileVersionMS == ((1u << 16) | 60u) &&
        info->dwFileVersionLS == ((1u << 16) | 7u);
}

bool ValidCamera(const Camera &c) {
    return std::isfinite(c.x) && std::isfinite(c.y) && std::isfinite(c.z) &&
        std::abs(c.x) < 16777216.0 && std::abs(c.z) < 16777216.0 && std::abs(c.y) < 100000.0;
}

// Called only while native lifecycle method owns a live instance, never by the
// audio worker. It stores values, not pointers that could be dereferenced later.
void Capture(void *object, bool require_existing = false) noexcept {
    if (!object || !discovery.load(std::memory_order_acquire) || !get_placement) return;
    try {
        if (require_existing) {
            std::lock_guard<std::mutex> lock(camera_mutex);
            if (!cameras.count(reinterpret_cast<std::uintptr_t>(object))) return;
        }
        // Same world-placement getter used by speed_camera_u's native handler.
        const Placement *p = get_placement(static_cast<unsigned char *>(object) + 0x10);
        if (!p) return;
        const Camera camera{p->x + 512.0 * p->cx, p->y, p->z + 512.0 * p->cz};
        if (!ValidCamera(camera)) { capture_errors.fetch_add(1); return; }
        bool inserted = false;
        {
            std::lock_guard<std::mutex> lock(camera_mutex);
            const auto key = reinterpret_cast<std::uintptr_t>(object);
            if (cameras.size() >= 100000 && !cameras.count(key)) {
                capture_errors.fetch_add(1);
                return;
            }
            inserted = cameras.insert_or_assign(key, camera).second;
        }
        if (inserted) {
            const auto count = captures.fetch_add(1) + 1;
            if (count <= 20 || count % 100 == 0) {
                char message[320];
                std::snprintf(message, sizeof(message),
                    "[HotColdRadar] Native camera #%llu registered at x=%.1f y=%.1f z=%.1f.",
                    count, camera.x, camera.y, camera.z);
                Log(SCS_LOG_TYPE_message, message);
                CountsLog("Camera registration totals");
            }
        }
    } catch (...) {
        capture_errors.fetch_add(1);
    }
}

void Forget(void *object) noexcept {
    try {
        std::lock_guard<std::mutex> lock(camera_mutex);
        if (cameras.erase(reinterpret_cast<std::uintptr_t>(object))) removals.fetch_add(1);
    } catch (...) { capture_errors.fetch_add(1); }
}

std::uintptr_t __fastcall InitHook(void *self, void *parent, const void *placement, void *arg4, unsigned char arg5) {
    // The base init invokes the update slot before the camera finishes its own
    // transform; do not register that intermediate placement.
    ++init_depth;
    std::uintptr_t result;
    try { result = original_init(self, parent, placement, arg4, arg5); }
    catch (...) { --init_depth; throw; }
    --init_depth;
    Capture(self);
    return result;
}
void *__fastcall DestroyHook(void *self, unsigned int flags) {
    Forget(self);
    return original_destroy(self, flags);
}
std::uintptr_t __fastcall ReleaseHook(void *self) {
    Forget(self);
    return original_release(self);
}
std::uintptr_t __fastcall UpdateHook(void *self, void *arg2, unsigned char arg3) {
    const auto result = original_update(self, arg2, arg3);
    if (init_depth == 0) Capture(self, true);
    return result;
}

void *Replacement(std::size_t index) {
    switch (index) {
        case 0: return reinterpret_cast<void *>(&DestroyHook);
        case 1: return reinterpret_cast<void *>(&ReleaseHook);
        case 2: return reinterpret_cast<void *>(&InitHook);
        default: return reinterpret_cast<void *>(&UpdateHook);
    }
}

void RemoveHooks() {
    discovery.store(false, std::memory_order_release);
    if (!game_base) return;
    auto *table = game_base + kVtable;
    DWORD previous = 0;
    if (!VirtualProtect(table, 0x70, PAGE_READWRITE, &previous)) {
        Log(SCS_LOG_TYPE_error, "[HotColdRadar] Cannot restore camera lifecycle slots; DLL remains pinned.");
        return;
    }
    for (std::size_t i = 0; i < 4; ++i) {
        InterlockedCompareExchangePointer(reinterpret_cast<void *volatile *>(table + kSlotOffsets[i]),
            game_base + kOriginalRvas[i], Replacement(i));
    }
    DWORD ignored;
    VirtualProtect(table, 0x70, previous, &ignored);
}

bool InstallHooks() {
    if (!ExactVersion()) {
        Log(SCS_LOG_TYPE_warning, "[HotColdRadar] LIVE DETECTION DISABLED: expected ETS2 1.60.1.7 x64. No game memory changed.");
        return false;
    }
    auto *base = reinterpret_cast<unsigned char *>(GetModuleHandleW(nullptr));
    const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
    if (!base || dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 ||
        !VerifyImage(base, nt->OptionalHeader.SizeOfImage)) {
        Log(SCS_LOG_TYPE_error, "[HotColdRadar] LIVE DETECTION DISABLED: camera signature mismatch. No game memory changed.");
        return false;
    }
    // Prevent a third party retaining a callback from causing a DLL-unload UAF.
    HMODULE pinned = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCWSTR>(&InitHook), &pinned)) return false;
    original_init = reinterpret_cast<InitFunction>(base + kOriginalRvas[2]);
    original_destroy = reinterpret_cast<DestroyFunction>(base + kOriginalRvas[0]);
    original_release = reinterpret_cast<ReleaseFunction>(base + kOriginalRvas[1]);
    original_update = reinterpret_cast<UpdateFunction>(base + kOriginalRvas[3]);
    get_placement = reinterpret_cast<GetPlacement>(base + 0x446A00);
    DWORD previous = 0;
    auto *table = base + kVtable;
    if (!VirtualProtect(table, 0x70, PAGE_READWRITE, &previous)) {
        Log(SCS_LOG_TYPE_error, "[HotColdRadar] LIVE DETECTION DISABLED: cannot change lifecycle slots.");
        return false;
    }
    game_base = base;
    bool installed = true;
    for (std::size_t i = 0; i < 4; ++i) {
        if (InterlockedCompareExchangePointer(reinterpret_cast<void *volatile *>(table + kSlotOffsets[i]),
                Replacement(i), base + kOriginalRvas[i]) != base + kOriginalRvas[i]) {
            installed = false;
            break;
        }
    }
    DWORD ignored;
    VirtualProtect(table, 0x70, previous, &ignored);
    if (!installed) {
        RemoveHooks();
        Log(SCS_LOG_TYPE_error, "[HotColdRadar] LIVE DETECTION DISABLED: lifecycle slots changed concurrently.");
        return false;
    }
    discovery.store(true, std::memory_order_release);
    Log(SCS_LOG_TYPE_message,
        "[HotColdRadar] LIVE camera discovery active for ETS2 1.60.1.7; native speed_camera_u lifecycle. No CSV required; fine handler unchanged.");
    return true;
}

struct Detection {
    bool found = false;
    bool close_fallback = false;
    double distance = 0;
    double direction_dot = 0;
    std::uintptr_t id = 0;
    Camera camera{};
};

struct CameraProbe {
    bool found = false;
    double distance = 0;
    double height_difference = 0;
    double direction_dot = 0;
    std::uintptr_t id = 0;
    Camera camera{};
};

CameraProbe NearestProbe(const scs_value_dplacement_t &p) {
    CameraProbe probe;
    probe.distance = std::numeric_limits<double>::infinity();
    const double angle = p.orientation.heading * 6.2831853071795864769;
    const double fx = -std::sin(angle), fz = -std::cos(angle);
    std::lock_guard<std::mutex> lock(camera_mutex);
    for (const auto &[id, camera] : cameras) {
        const double dx = camera.x - p.position.x;
        const double dz = camera.z - p.position.z;
        const double distance = std::hypot(dx, dz);
        if (!std::isfinite(distance) || distance >= probe.distance) continue;
        probe = {
            true,
            distance,
            std::abs(camera.y - p.position.y),
            distance > 0.001 ? (dx * fx + dz * fz) / distance : 1.0,
            id,
            camera,
        };
    }
    return probe;
}

Detection Nearest(const scs_value_dplacement_t &p) {
    Detection best;
    best.distance = config.radius + 1.0;
    Detection close;
    const double close_radius = std::min(450.0, static_cast<double>(config.radius));
    close.distance = close_radius + 1.0;
    const double angle = p.orientation.heading * 6.2831853071795864769;
    const double fx = -std::sin(angle), fz = -std::cos(angle);
    const double minimum_dot = std::cos(config.cone * 0.017453292519943295);
    std::lock_guard<std::mutex> lock(camera_mutex);
    for (const auto &[id, c] : cameras) {
        const double dx = c.x - p.position.x, dz = c.z - p.position.z;
        const double distance = std::hypot(dx, dz);
        if (distance < 0.001 || distance > config.radius ||
            std::abs(c.y - p.position.y) > config.max_height) continue;
        const double dot = (dx * fx + dz * fz) / distance;
        if (distance <= close_radius && distance < close.distance) {
            close = {true, true, distance, dot, id, c};
        }
        if (dot >= minimum_dot && distance < best.distance) {
            best = {true, false, distance, dot, id, c};
        }
    }
    // Native camera placement can sit beside or slightly behind the actual road
    // trigger. Close range therefore wins even outside the broad heading cone.
    return close.found && (!best.found || close.distance < best.distance) ? close : best;
}
int Interval(double distance) {
    const double fraction = std::clamp(distance / config.radius, 0.0, 1.0);
    return static_cast<int>(config.min_interval + (config.max_interval - config.min_interval) * std::pow(fraction, 1.65));
}
bool Foreground() {
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId();
}
bool UsableTelemetry(ULONGLONG now, bool foreground) {
    return foreground && driving.load() && truck_valid && truck_tick != 0 &&
        now - truck_tick <= 1500 && speed_tick.load() != 0 && now - speed_tick.load() <= 1500 &&
        std::isfinite(speed_mps.load()) && speed_mps.load() > 0.5f;
}
bool Play(double distance) {
    BOOL played = FALSE;
    if (config.custom_wav && GetFileAttributesW(wav_path.c_str()) != INVALID_FILE_ATTRIBUTES) {
        played = PlaySoundW(wav_path.c_str(), nullptr, SND_FILENAME | SND_ASYNC | SND_NODEFAULT);
    }
    if (!played) {
        const double fraction = std::clamp(distance / config.radius, 0.0, 1.0);
        const auto hz = static_cast<DWORD>(config.max_hz - (config.max_hz - config.min_hz) * fraction);
        played = Beep(hz, config.duration);
    }
    if (!played) played = MessageBeep(MB_OK);
    if (played) {
        beeps.fetch_add(1);
        return true;
    }
    const auto failures = audio_errors.fetch_add(1) + 1;
    if (failures <= 5 || failures % 100 == 0) {
        char message[192];
        std::snprintf(message, sizeof(message),
            "[HotColdRadar] Audio playback failed #%llu; Win32 error=%lu.",
            failures, static_cast<unsigned long>(GetLastError()));
        Log(SCS_LOG_TYPE_warning, message);
    }
    return false;
}
void Worker() {
    bool f10_before = (GetAsyncKeyState(VK_F10) & 0x8000) != 0;
    bool playing = false;
    ULONGLONG next = 0, status_due = GetTickCount64() + 30000;
    ULONGLONG probe_due = 0;
    std::uintptr_t last_camera = 0;
    while (WaitForSingleObject(stop_event, 25) == WAIT_TIMEOUT) {
        const auto now = GetTickCount64();
        const bool foreground = Foreground();
        const bool f10 = (GetAsyncKeyState(VK_F10) & 0x8000) != 0;
        if (foreground && f10 && !f10_before) {
            const bool sound_test = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
            if (sound_test) {
                const bool played = Play(0.0);
                Log(played ? SCS_LOG_TYPE_message : SCS_LOG_TYPE_warning,
                    played ? "[HotColdRadar] Ctrl+F10 sound test succeeded."
                           : "[HotColdRadar] Ctrl+F10 sound test failed.");
            } else {
                enabled.store(!enabled.load());
                Log(SCS_LOG_TYPE_message, enabled.load() ? "[HotColdRadar] F10: enabled." : "[HotColdRadar] F10: disabled.");
                CountsLog("F10 status");
            }
            next = 0;
        }
        f10_before = f10;
        scs_value_dplacement_t position{};
        bool usable;
        {
            std::lock_guard<std::mutex> lock(state_mutex);
            usable = UsableTelemetry(now, foreground);
            position = truck;
        }
        Detection detection;
        if (usable && enabled.load() && discovery.load()) detection = Nearest(position);
        if (!detection.found) {
            if (last_camera != 0) {
                Log(SCS_LOG_TYPE_message, "[HotColdRadar] Camera alert cleared.");
            }
            if (playing) PlaySoundW(nullptr, nullptr, 0);
            playing = false;
            last_camera = 0;
            next = 0;
            if (usable && enabled.load() && discovery.load() && now >= probe_due) {
                const CameraProbe probe = NearestProbe(position);
                if (probe.found) {
                    const double minimum_dot = std::cos(config.cone * 0.017453292519943295);
                    const double close_radius = std::min(450.0, static_cast<double>(config.radius));
                    const char *reason = probe.distance > config.radius ? "outside-radius" :
                        probe.height_difference > config.max_height ? "height-difference" :
                        probe.distance > close_radius && probe.direction_dot < minimum_dot ? "heading" :
                        "transient-state";
                    char message[512];
                    std::snprintf(message, sizeof(message),
                        "[HotColdRadar] Nearest native camera not alerting: reason=%s distance=%.1f height_diff=%.1f dot=%.3f camera=(%.1f,%.1f,%.1f) truck=(%.1f,%.1f,%.1f) limits=(radius=%d height=%d cone=%d).",
                        reason, probe.distance, probe.height_difference, probe.direction_dot,
                        probe.camera.x, probe.camera.y, probe.camera.z,
                        position.position.x, position.position.y, position.position.z,
                        config.radius, config.max_height, config.cone);
                    Log(SCS_LOG_TYPE_message, message);
                }
                probe_due = now + 10000;
            }
        } else {
            const int interval = Interval(detection.distance);
            if (last_camera != detection.id) {
                const auto alert = alerts.fetch_add(1) + 1;
                char message[512];
                std::snprintf(message, sizeof(message),
                    "[HotColdRadar] Alert #%llu started: distance=%.1f mode=%s dot=%.3f camera=(%.1f,%.1f,%.1f) truck=(%.1f,%.1f,%.1f) heading=%.4f.",
                    alert, detection.distance, detection.close_fallback ? "close-fallback" : "directional",
                    detection.direction_dot, detection.camera.x, detection.camera.y, detection.camera.z,
                    position.position.x, position.position.y, position.position.z,
                    position.orientation.heading);
                Log(SCS_LOG_TYPE_message, message);
                next = now;
            } else if (next > now + interval) {
                next = now;
            }
            if (now >= next) {
                playing = Play(detection.distance);
                next = now + interval;
            }
            last_camera = detection.id;
            probe_due = 0;
        }
        if (usable && now >= status_due) {
            CountsLog("Live status");
            status_due = now + 60000;
        }
    }
    if (playing) PlaySoundW(nullptr, nullptr, 0);
}

void LoadConfig() {
    wchar_t path[32768]{};
    GetModuleFileNameW(module, path, static_cast<DWORD>(std::size(path)));
    const std::wstring full(path);
    const std::wstring dir = full.substr(0, full.find_last_of(L"\\/"));
    const std::wstring ini = dir + L"\\hotcold_radar.ini";
    wav_path = dir + L"\\hotcold_beep.wav";
    auto setting = [&](const wchar_t *key, int value, int low, int high) {
        return std::clamp(static_cast<int>(GetPrivateProfileIntW(L"radar", key, value, ini.c_str())), low, high);
    };
    config.radius = setting(L"detection_radius_m", 1200, 100, 5000);
    config.min_interval = setting(L"min_interval_ms", 140, 80, 2000);
    config.max_interval = setting(L"max_interval_ms", 2400, config.min_interval, 10000);
    config.duration = setting(L"beep_duration_ms", 65, 25, 300);
    config.min_hz = setting(L"min_frequency_hz", 900, 200, 3000);
    config.max_hz = setting(L"max_frequency_hz", 1450, config.min_hz, 4000);
    config.cone = setting(L"heading_cone_degrees", 120, 10, 180);
    config.max_height = setting(L"maximum_height_difference_m", 50, 2, 500);
    config.custom_wav = setting(L"use_custom_wav", 1, 0, 1) != 0;
}

void SCSAPIFUNC PlacementEvent(scs_string_t, scs_u32_t, const scs_value_t *value, scs_context_t) {
    std::lock_guard<std::mutex> lock(state_mutex);
    truck_valid = value && value->type == SCS_VALUE_TYPE_dplacement;
    if (truck_valid) {
        const auto &v = value->value_dplacement;
        truck_valid = ValidCamera({v.position.x, v.position.y, v.position.z}) && std::isfinite(v.orientation.heading);
        if (truck_valid) { truck = v; truck_tick = GetTickCount64(); }
    }
    if (!truck_valid) truck_tick = 0;
}
void SCSAPIFUNC SpeedEvent(scs_string_t, scs_u32_t, const scs_value_t *value, scs_context_t) {
    const float speed = value && value->type == SCS_VALUE_TYPE_float ? value->value_float.value : 0.0f;
    speed_mps.store(std::isfinite(speed) ? speed : 0.0f);
    speed_tick.store(value ? GetTickCount64() : 0);
}
void SCSAPIFUNC GameplayEvent(scs_event_t, const void *event_info, scs_context_t) {
    if (!event_info) return;
    const auto &gameplay = *static_cast<const scs_telemetry_gameplay_event_t *>(event_info);
    if (!gameplay.id ||
        std::strcmp(gameplay.id, SCS_TELEMETRY_GAMEPLAY_EVENT_player_fined) != 0) return;
    for (const scs_named_value_t *attribute = gameplay.attributes;
         attribute && attribute->name; ++attribute) {
        if (std::strcmp(attribute->name,
                SCS_TELEMETRY_GAMEPLAY_EVENT_ATTRIBUTE_fine_offence) != 0 ||
            attribute->value.type != SCS_VALUE_TYPE_string ||
            !attribute->value.value_string.value) continue;
        const char *offence = attribute->value.value_string.value;
        if (std::strcmp(offence, "speeding_camera") == 0) {
            camera_fines.fetch_add(1);
            CountsLog("Native speeding_camera fine observed");
        } else if (std::strcmp(offence, "speeding") == 0) {
            police_fines.fetch_add(1);
            CountsLog("Native speeding police fine observed");
        }
        return;
    }
}
void SCSAPIFUNC Event(scs_event_t event, const void *, scs_context_t) {
    driving.store(event == SCS_TELEMETRY_EVENT_started);
    if (!driving.load()) {
        std::lock_guard<std::mutex> lock(state_mutex);
        truck_valid = false;
        truck_tick = 0;
        speed_tick.store(0);
    }
}
} // namespace radar

SCSAPI_RESULT scs_telemetry_init(scs_u32_t version, const scs_telemetry_init_params_t *params) {
    using namespace radar;
    if (version != SCS_TELEMETRY_VERSION_1_00 && version != SCS_TELEMETRY_VERSION_1_01) return SCS_RESULT_unsupported;
    if (!params) return SCS_RESULT_invalid_parameter;
    const auto *p = static_cast<const scs_telemetry_init_params_v100_t *>(params);
    if (!p->common.game_id || std::strcmp(p->common.game_id, SCS_GAME_ID_EUT2) != 0) return SCS_RESULT_unsupported;
    if (running.load()) return SCS_RESULT_generic_error;
    game_log = p->common.log;
    LoadConfig();
    const auto flags = SCS_TELEMETRY_CHANNEL_FLAG_each_frame | SCS_TELEMETRY_CHANNEL_FLAG_no_value;
    const bool gameplay_registered = version == SCS_TELEMETRY_VERSION_1_00 ||
        p->register_for_event(SCS_TELEMETRY_EVENT_gameplay, GameplayEvent, nullptr) == SCS_RESULT_ok;
    if (!gameplay_registered ||
        p->register_for_event(SCS_TELEMETRY_EVENT_started, Event, nullptr) != SCS_RESULT_ok ||
        p->register_for_event(SCS_TELEMETRY_EVENT_paused, Event, nullptr) != SCS_RESULT_ok ||
        p->register_for_channel(SCS_TELEMETRY_TRUCK_CHANNEL_world_placement, SCS_U32_NIL,
            SCS_VALUE_TYPE_dplacement, flags, PlacementEvent, nullptr) != SCS_RESULT_ok ||
        p->register_for_channel(SCS_TELEMETRY_TRUCK_CHANNEL_speed, SCS_U32_NIL,
            SCS_VALUE_TYPE_float, flags, SpeedEvent, nullptr) != SCS_RESULT_ok) {
        p->unregister_from_event(SCS_TELEMETRY_EVENT_started);
        p->unregister_from_event(SCS_TELEMETRY_EVENT_paused);
        if (version != SCS_TELEMETRY_VERSION_1_00) {
            p->unregister_from_event(SCS_TELEMETRY_EVENT_gameplay);
        }
        p->unregister_from_channel(SCS_TELEMETRY_TRUCK_CHANNEL_world_placement, SCS_U32_NIL, SCS_VALUE_TYPE_dplacement);
        p->unregister_from_channel(SCS_TELEMETRY_TRUCK_CHANNEL_speed, SCS_U32_NIL, SCS_VALUE_TYPE_float);
        Log(SCS_LOG_TYPE_error, "[HotColdRadar] SDK registration failed.");
        return SCS_RESULT_generic_error;
    }
    // Failed compatibility validation leaves SDK status/logging available, but
    // never falls back to the obsolete coordinate CSV.
    InstallHooks();
    stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!stop_event) { RemoveHooks(); return SCS_RESULT_generic_error; }
    running.store(true);
    try { worker = std::thread(Worker); }
    catch (...) { running.store(false); RemoveHooks(); CloseHandle(stop_event); stop_event = nullptr; return SCS_RESULT_generic_error; }
    Log(SCS_LOG_TYPE_message,
        "[HotColdRadar] Loaded LIVE v3. F10 toggle; Ctrl+F10 sound test; broad native-camera detection active.");
    return SCS_RESULT_ok;
}

SCSAPI_VOID scs_telemetry_shutdown() {
    using namespace radar;
    driving.store(false);
    running.store(false);
    if (stop_event) SetEvent(stop_event);
    if (worker.joinable()) worker.join();
    if (stop_event) CloseHandle(stop_event);
    stop_event = nullptr;
    RemoveHooks();
    CountsLog("Shutdown");
    { std::lock_guard<std::mutex> lock(camera_mutex); cameras.clear(); }
    { std::lock_guard<std::mutex> lock(state_mutex); truck_valid = false; truck_tick = 0; }
    game_log = nullptr;
}

BOOL APIENTRY DllMain(HMODULE instance, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) { radar::module = instance; DisableThreadLibraryCalls(instance); }
    return TRUE;
}
