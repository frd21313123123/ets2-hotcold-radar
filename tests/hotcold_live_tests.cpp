#include "../src/hotcold_live.cpp"
#include <fstream>
#include <vector>
#include <limits>

namespace {
int checks = 0;
void Check(bool ok, const char *message) {
    ++checks;
    if (!ok) { std::fprintf(stderr, "FAIL %d: %s\n", checks, message); std::exit(1); }
}
struct FakeCamera { unsigned char prefix[0x10]; radar::Placement placement; };
void *expected_self = nullptr, *expected_parent = nullptr, *expected_arg4 = nullptr;
const void *expected_placement = nullptr;
unsigned char expected_arg5 = 0;
int init_calls = 0, update_calls = 0, destroy_calls = 0, release_calls = 0;
const radar::Placement *__fastcall PlacementStub(void *pointer) {
    return static_cast<const radar::Placement *>(pointer);
}
std::uintptr_t __fastcall UpdateStub(void *self, void *arg, unsigned char flag) {
    Check(self == expected_self && arg == expected_arg4 && flag == expected_arg5, "update ABI arguments");
    ++update_calls;
    return 0x1234567812345678ull;
}
std::uintptr_t __fastcall InitStub(void *self, void *parent, const void *placement, void *arg4, unsigned char arg5) {
    Check(self == expected_self && parent == expected_parent && placement == expected_placement &&
        arg4 == expected_arg4 && arg5 == expected_arg5, "five-argument init ABI");
    ++init_calls;
    radar::UpdateHook(self, arg4, arg5);
    Check(!radar::cameras.count(reinterpret_cast<std::uintptr_t>(self)), "do not capture intermediate base initialization");
    return 0xABCDEF9876543210ull;
}
void *__fastcall DestroyStub(void *self, unsigned int flags) {
    Check(self == expected_self && flags == 3, "destructor ABI");
    Check(!radar::cameras.count(reinterpret_cast<std::uintptr_t>(self)), "remove snapshot before destructor");
    ++destroy_calls;
    return self;
}
std::uintptr_t __fastcall ReleaseStub(void *self) {
    Check(self == expected_self, "release ABI");
    Check(!radar::cameras.count(reinterpret_cast<std::uintptr_t>(self)), "remove snapshot before native release");
    ++release_calls;
    return 0x9876543210ABCDEFull;
}
}

int main(int argc, char **argv) {
    using namespace radar;
    Check(argc == 1 || argc == 2, "optional exe argument");
    Check(config.cone == 120 && config.max_height == 50,
        "broad production defaults tolerate roadside trigger placement");
    original_init = InitStub; original_update = UpdateStub;
    original_destroy = DestroyStub; original_release = ReleaseStub;
    get_placement = PlacementStub;
    discovery.store(true);
    FakeCamera object{};
    object.placement = {100, 7, 200, 4, -3, {1, 0, 0, 0}};
    expected_self = &object; expected_parent = reinterpret_cast<void *>(0x12345678);
    expected_placement = &object.placement; expected_arg4 = reinterpret_cast<void *>(0x76543210);
    expected_arg5 = 1;
    Check(InitHook(&object, expected_parent, expected_placement, expected_arg4, 1) == 0xABCDEF9876543210ull, "init return unchanged");
    const auto key = reinterpret_cast<std::uintptr_t>(&object);
    Check(cameras.size() == 1 && init_calls == 1 && update_calls == 1, "one initialized camera");
    Check(cameras.at(key).x == 2148 && cameras.at(key).z == -1336 && cameras.at(key).y == 7, "signed cell conversion");
    object.placement.x = 150;
    Check(cameras.at(key).x == 2148, "worker snapshots do not reference native memory");
    Check(UpdateHook(&object, expected_arg4, 1) == 0x1234567812345678ull, "update return unchanged");
    Check(cameras.at(key).x == 2198 && cameras.size() == 1, "movement updates existing snapshot");
    Check(ReleaseHook(&object) == 0x9876543210ABCDEFull && release_calls == 1, "release return unchanged");
    UpdateHook(&object, expected_arg4, 1);
    Check(cameras.empty(), "update does not resurrect uninitialized camera");
    InitHook(&object, expected_parent, expected_placement, expected_arg4, 1);
    Check(DestroyHook(&object, 3) == &object && destroy_calls == 1 && cameras.empty(), "stream unload removes camera");
    object.placement.x = std::numeric_limits<float>::quiet_NaN();
    InitHook(&object, expected_parent, expected_placement, expected_arg4, 1);
    Check(cameras.empty() && capture_errors.load() == 1, "invalid native placement excluded");
    object.placement.x = 0;
    discovery.store(false);
    Capture(&object);
    Check(cameras.empty(), "disabled discovery never captures");
    discovery.store(true);

    scs_value_dplacement_t p{};
    config.cone = 75;
    config.max_height = 12;
    const Camera cardinal[] = {{0,0,-500}, {-500,0,0}, {0,0,500}, {500,0,0}};
    for (int h = 0; h < 4; ++h) {
        p.orientation.heading = h * .25f;
        for (int c = 0; c < 4; ++c) {
            cameras = {{1, cardinal[c]}};
            Check(Nearest(p).found == (h == c), "cardinal camera ahead/side/behind filter");
        }
    }
    p = {};
    for (int distance : {0, 1, 100, 600, 1200, 1201, 5000}) {
        cameras = {{1, {0,0,-static_cast<double>(distance)}}};
        Check(Nearest(p).found == (distance > 0 && distance <= 1200), "live radius boundary");
    }
    for (int height : {-30, -13, -12, 0, 12, 13, 30}) {
        cameras = {{1, {0,static_cast<double>(height),-100}}};
        Check(Nearest(p).found == (std::abs(height) <= 12), "different road elevations");
    }
    cameras = {{1, {0,0,-500}}, {2, {0,0,-100}}};
    Check(Nearest(p).id == 2, "nearest live camera");
    Forget(reinterpret_cast<void *>(2));
    Check(Nearest(p).id == 1, "unloaded camera is no longer detected");
    p.position.z = -1000;
    Check(!Nearest(p).found, "passed cameras stop alerting");
    p = {};
    cameras = {{1, {0,0,300}}};
    Check(Nearest(p).found && Nearest(p).close_fallback,
        "close native camera warns even when its anchor is behind the trigger");
    cameras = {{1, {0,0,451}}};
    Check(!Nearest(p).found, "far camera behind remains filtered");
    config.cone = 120;
    cameras = {{1, {-500,0,0}}};
    Check(Nearest(p).found && !Nearest(p).close_fallback,
        "broad default cone accepts roadside camera anchor");
    cameras = {{1, {0,20,300}}, {2, {0,3,-700}}};
    const CameraProbe probe = NearestProbe(p);
    Check(probe.found && probe.id == 1 && probe.distance == 300 &&
        probe.height_difference == 20 && probe.direction_dot == -1,
        "diagnostic probe reports the nearest native camera without filtering it");
    int last_interval = 10000;
    for (int distance = 1200; distance >= 0; --distance) {
        const int interval = Interval(distance);
        Check(interval <= last_interval && interval >= 140 && interval <= 2400, "monotonic hot/cold audio timing");
        last_interval = interval;
    }
    const auto now = GetTickCount64();
    driving.store(true); truck_valid = true; truck_tick = now;
    speed_mps.store(20); speed_tick.store(now);
    Check(UsableTelemetry(now, true), "fresh driving telemetry");
    Check(!UsableTelemetry(now, false), "Alt+Tab mute");
    driving.store(false); Check(!UsableTelemetry(now, true), "menu mute"); driving.store(true);
    speed_mps.store(0); Check(!UsableTelemetry(now, true), "stopped mute");
    speed_mps.store(-2); Check(!UsableTelemetry(now, true), "reverse mute");
    speed_mps.store(20); Check(!UsableTelemetry(now + 2000, true), "stale telemetry mute");
    scs_value_t invalid{}; invalid.type = SCS_VALUE_TYPE_dplacement;
    invalid.value_dplacement.position.x = std::numeric_limits<double>::infinity();
    PlacementEvent(nullptr, 0, &invalid, nullptr);
    Check(!truck_valid, "invalid SDK coordinate rejected");
    PlacementEvent(nullptr, 0, nullptr, nullptr);
    Check(!truck_valid, "SDK no-value notification");
    scs_named_value_t attributes[2]{};
    attributes[0].name = SCS_TELEMETRY_GAMEPLAY_EVENT_ATTRIBUTE_fine_offence;
    attributes[0].index = SCS_U32_NIL;
    attributes[0].value.type = SCS_VALUE_TYPE_string;
    attributes[0].value.value_string.value = "speeding_camera";
    scs_telemetry_gameplay_event_t gameplay{};
    gameplay.id = SCS_TELEMETRY_GAMEPLAY_EVENT_player_fined;
    gameplay.attributes = attributes;
    GameplayEvent(SCS_TELEMETRY_EVENT_gameplay, &gameplay, nullptr);
    Check(camera_fines.load() == 1 && police_fines.load() == 0,
        "native camera fine telemetry is counted separately");
    attributes[0].value.value_string.value = "speeding";
    GameplayEvent(SCS_TELEMETRY_EVENT_gameplay, &gameplay, nullptr);
    Check(camera_fines.load() == 1 && police_fines.load() == 1,
        "native police fine telemetry is counted separately");

    if (argc == 1) {
        cameras.clear();
        std::printf("HotCold LIVE: %d checks, 0 failures. Native-EXE fingerprint checks SKIPPED: supply local EXE as argument. No game started or audio played.\n", checks);
        return 0;
    }
    std::ifstream input(argv[1], std::ios::binary | std::ios::ate);
    Check(bool(input), "open exact installed EXE read-only");
    std::vector<unsigned char> file(static_cast<std::size_t>(input.tellg()));
    input.seekg(0); input.read(reinterpret_cast<char *>(file.data()), file.size());
    const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(file.data());
    const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(file.data() + dos->e_lfanew);
    const auto size = nt->OptionalHeader.SizeOfImage;
    auto *fixture = static_cast<unsigned char *>(VirtualAlloc(nullptr, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    Check(fixture != nullptr, "allocate non-executable verification fixture");
    const auto *section = IMAGE_FIRST_SECTION(nt);
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        std::memcpy(fixture + section[i].VirtualAddress, file.data() + section[i].PointerToRawData, section[i].SizeOfRawData);
    }
    for (std::size_t i = 0; i < 4; ++i) {
        *reinterpret_cast<void **>(fixture + kVtable + kSlotOffsets[i]) = fixture + kOriginalRvas[i];
    }
    *reinterpret_cast<void **>(fixture + kVtable + 0xF0) = fixture + 0xA4BF10;
    Check(VerifyImage(fixture, size), "all six native fingerprints and slots match installed EXE");
    for (const auto &signature : kSignatures) {
        fixture[signature.rva + signature.size / 2] ^= 1;
        Check(!VerifyImage(fixture, size), "modified native function disables detection");
        fixture[signature.rva + signature.size / 2] ^= 1;
    }
    for (std::size_t i = 0; i < 4; ++i) {
        *reinterpret_cast<void **>(fixture + kVtable + kSlotOffsets[i]) = Replacement(i);
    }
    auto *fine_slot = fixture + kVtable + 0xF0;
    void *fine_before = *reinterpret_cast<void **>(fine_slot);
    game_base = fixture;
    RemoveHooks();
    Check(VerifyImage(fixture, size), "all lifecycle slots restored");
    Check(*reinterpret_cast<void **>(fine_slot) == fine_before, "camera fine action never modified");
    *reinterpret_cast<void **>(fixture + kVtable) = reinterpret_cast<void *>(0x1234567890ull);
    RemoveHooks();
    Check(*reinterpret_cast<void **>(fixture + kVtable) == reinterpret_cast<void *>(0x1234567890ull), "do not overwrite another plugin callback");
    game_base = nullptr;
    VirtualFree(fixture, 0, MEM_RELEASE);
    cameras.clear();
    std::printf("HotCold LIVE: %d checks, 0 failures. Native lifecycle ABI, snapshots, unload, geometry, timing, telemetry, exact-EXE fingerprints, restoration verified. No game started or audio played.\n", checks);
}
