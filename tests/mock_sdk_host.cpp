#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>

#include "scssdk_telemetry.h"
#include "eurotrucks2/scssdk_eut2.h"
#include "eurotrucks2/scssdk_telemetry_eut2.h"

namespace {

std::map<scs_event_t, scs_telemetry_event_callback_t> g_events;
std::map<std::string, scs_telemetry_channel_callback_t> g_channels;
bool g_inside_tolerance = false;

void SCSAPIFUNC mock_log(scs_log_type_t type, scs_string_t message) {
    std::printf("LOG[%d] %s\n", static_cast<int>(type), message ? message : "<null>");
    if (message && std::strstr(message, "inside tolerance")) {
        g_inside_tolerance = true;
    }
}

scs_result_t SCSAPIFUNC register_event(
    scs_event_t event,
    scs_telemetry_event_callback_t callback,
    scs_context_t) {
    g_events[event] = callback;
    std::printf("REGISTER EVENT %u\n", event);
    return SCS_RESULT_ok;
}

scs_result_t SCSAPIFUNC unregister_event(scs_event_t event) {
    g_events.erase(event);
    return SCS_RESULT_ok;
}

scs_result_t SCSAPIFUNC register_channel(
    scs_string_t name,
    scs_u32_t,
    scs_value_type_t type,
    scs_u32_t,
    scs_telemetry_channel_callback_t callback,
    scs_context_t) {
    g_channels[name] = callback;
    std::printf("REGISTER CHANNEL %s TYPE %d\n", name, static_cast<int>(type));
    return SCS_RESULT_ok;
}

scs_result_t SCSAPIFUNC unregister_channel(
    scs_string_t name,
    scs_u32_t,
    scs_value_type_t) {
    g_channels.erase(name);
    return SCS_RESULT_ok;
}

}  // namespace

int wmain(int argc, wchar_t **argv) {
    if (argc != 2 && argc != 7) {
        std::fwprintf(
            stderr,
            L"usage: mock_sdk_host.exe <plugin.dll> [x z speed_kmh limit_kmh offence]\n");
        return 2;
    }

    HMODULE module = LoadLibraryW(argv[1]);
    if (!module) {
        std::fwprintf(stderr, L"LoadLibraryW failed: %lu\n", GetLastError());
        return 3;
    }

    using init_fn = scs_result_t(SCSAPIFUNC *)(
        scs_u32_t, const scs_telemetry_init_params_t *);
    using shutdown_fn = void(SCSAPIFUNC *)();

    auto init = reinterpret_cast<init_fn>(GetProcAddress(module, "scs_telemetry_init"));
    auto shutdown = reinterpret_cast<shutdown_fn>(
        GetProcAddress(module, "scs_telemetry_shutdown"));
    if (!init || !shutdown) {
        std::fprintf(stderr, "Required exports are missing.\n");
        FreeLibrary(module);
        return 4;
    }

    scs_telemetry_init_params_v101_t params{};
    params.common.game_name = "Euro Truck Simulator 2";
    params.common.game_id = SCS_GAME_ID_EUT2;
    params.common.game_version = SCS_TELEMETRY_EUT2_GAME_VERSION_CURRENT;
    params.common.log = mock_log;
    params.register_for_event = register_event;
    params.unregister_from_event = unregister_event;
    params.register_for_channel = register_channel;
    params.unregister_from_channel = unregister_channel;

    const scs_result_t result = init(
        SCS_TELEMETRY_VERSION_1_01,
        reinterpret_cast<const scs_telemetry_init_params_t *>(&params));
    std::printf("INIT RESULT %d\n", static_cast<int>(result));
    std::printf("EVENT COUNT %zu\n", g_events.size());
    std::printf("CHANNEL COUNT %zu\n", g_channels.size());

    if (result == SCS_RESULT_ok) {
        if (argc == 7) {
            const double x = std::wcstod(argv[2], nullptr);
            const double z = std::wcstod(argv[3], nullptr);
            const float speed_kmh = static_cast<float>(std::wcstod(argv[4], nullptr));
            const float limit_kmh = static_cast<float>(std::wcstod(argv[5], nullptr));

            scs_value_t placement{};
            placement.type = SCS_VALUE_TYPE_dplacement;
            placement.value_dplacement.position.x = x;
            placement.value_dplacement.position.z = z;
            g_channels.at("truck.world.placement")(
                "truck.world.placement", SCS_U32_NIL, &placement, nullptr);

            scs_value_t limit{};
            limit.type = SCS_VALUE_TYPE_float;
            limit.value_float.value = limit_kmh / 3.6f;
            g_channels.at("truck.navigation.speed.limit")(
                "truck.navigation.speed.limit", SCS_U32_NIL, &limit, nullptr);

            scs_value_t speed{};
            speed.type = SCS_VALUE_TYPE_float;
            speed.value_float.value = speed_kmh / 3.6f;
            g_channels.at("truck.speed")(
                "truck.speed", SCS_U32_NIL, &speed, nullptr);

            const std::string offence(argv[6], argv[6] + std::wcslen(argv[6]));
            scs_named_value_t attributes[3]{};
            attributes[0].name = SCS_TELEMETRY_GAMEPLAY_EVENT_ATTRIBUTE_fine_offence;
            attributes[0].index = SCS_U32_NIL;
            attributes[0].value.type = SCS_VALUE_TYPE_string;
            attributes[0].value.value_string.value = offence.c_str();
            attributes[1].name = SCS_TELEMETRY_GAMEPLAY_EVENT_ATTRIBUTE_fine_amount;
            attributes[1].index = SCS_U32_NIL;
            attributes[1].value.type = SCS_VALUE_TYPE_s64;
            attributes[1].value.value_s64.value = 1000;

            scs_telemetry_gameplay_event_t gameplay{};
            gameplay.id = SCS_TELEMETRY_GAMEPLAY_EVENT_player_fined;
            gameplay.attributes = attributes;
            g_events.at(SCS_TELEMETRY_EVENT_gameplay)(
                SCS_TELEMETRY_EVENT_gameplay, &gameplay, nullptr);
            std::printf("INSIDE TOLERANCE %s\n", g_inside_tolerance ? "yes" : "no");
        }
        shutdown();
    }
    FreeLibrary(module);
    return result == SCS_RESULT_ok ? 0 : 5;
}
