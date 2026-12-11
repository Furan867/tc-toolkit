#include <windows.h>

#include <bit>
#include <cstdio>
#include <cstring>
#include <cwchar>

#include "tc_event.h"
#include "tc_game_model.h"
#include "tc_simulation.h"

namespace {

constexpr const char* first_board = "sandbox";
constexpr const char* other_board = "and_gate";

const TCHost* host = nullptr;
tc::simulation::Api simulation{};
tc::TCRawNewStringFn new_string = nullptr;
void (*load_level)(void*, const tc::TCNimString*) = nullptr;
void* board_model = nullptr;
unsigned requested_visit = 1;
unsigned loaded_visit = 0;
unsigned load_events = 0;
bool failed = false;

void report(const char* message)
{
    host->log(host->context, message);
}

void level_loaded(TCEvent* event)
{
    const char* name = tc::events::levelName(event);
    const char* expected = requested_visit == 2 ? other_board : first_board;
    if (!name || std::strcmp(name, expected) != 0) {
        report("resident: unexpected level");
        failed = true;
        return;
    }
    board_model = tc::events::levelBoardModel(event);
    if (loaded_visit != requested_visit) {
        loaded_visit = requested_visit;
        load_events = 0;
    }
    ++load_events;
    char line[160];
    std::snprintf(line, sizeof line, "resident: level visit=%u name=%s pid=%lu event=%u",
                  loaded_visit, name, static_cast<unsigned long>(GetCurrentProcessId()),
                  load_events);
    report(line);
}

void switch_board(const char* name)
{
    tc::TCNimString level{};
    const auto length = std::strlen(name);
    new_string(&level, static_cast<int64_t>(length));
    if (!level.data) {
        report("resident: cannot allocate level name");
        failed = true;
        return;
    }
    auto* text = static_cast<char*>(level.data) + 8;
    std::memcpy(text, name, length + 1);
    level.length = length;
    load_level(board_model, &level);
}

void frame(void*, const TCFrame*)
{
    if (failed || !board_model)
        return;
    // Closed sentinel files hand one request at a time to the game's main thread.
    static unsigned step = 0;
    static constexpr const wchar_t* requests[] = {
        L"run", L"pause", L"paused", L"reset", L"reset-cycle",
        L"switch-to-and_gate", L"switch-to-sandbox",
    };
    if (step >= sizeof requests / sizeof *requests)
        return;
    wchar_t path[MAX_PATH];
    const DWORD length = GetEnvironmentVariableW(L"TC_RESIDENT_COMMANDS", path, MAX_PATH);
    if (!length || length >= MAX_PATH - 32)
        return;
    path[length] = L'\\';
    std::wcscpy(path + length + 1, requests[step]);
    if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES)
        return;
    const auto cycle = tc::simulation::cycle(simulation);
    int status = TC_SIMULATION_OK;
    switch (step) {
    case 0:
        status = tc::simulation::runTo(simulation, INT64_MAX);
        break;
    case 1:
        status = tc::simulation::pause(simulation);
        break;
    case 3:
        status = tc::simulation::reset(simulation);
        break;
    case 5:
        if (loaded_visit != 1)
            return;
        requested_visit = 2;
        switch_board(other_board);
        break;
    case 6:
        if (loaded_visit != 2)
            return;
        requested_visit = 3;
        switch_board(first_board);
        break;
    default:
        break;
    }
    TCGameHandle board{};
    const int handle_status = tc::currentGameHandle(host, TC_GAME_OBJECT_BOARD, &board);
    char line[232];
    std::snprintf(line, sizeof line,
                  "resident: action=%u result=%d cycle=%lld handle_status=%d generation=%llu",
                  step, status, static_cast<long long>(cycle), handle_status,
                  static_cast<unsigned long long>(board.generation));
    report(line);
    failed = failed || status != TC_SIMULATION_OK || handle_status != TC_HANDLE_OK;
    ++step;
}

} // namespace

extern "C" TC_MOD_EXPORT int tc_mod_load(const TCHost* sdk, TCPlugin* plugin)
{
    if (!sdk || !plugin || sdk->api_version != TC_MOD_API_VERSION ||
        plugin->size < sizeof *plugin || !sdk->log || !sdk->resolve_symbol)
        return 1;
    host = sdk;
    load_level = reinterpret_cast<decltype(load_level)>(tc::resolveAlias(sdk, "level.load"));
    new_string = reinterpret_cast<tc::TCRawNewStringFn>(
        sdk->resolve_symbol(sdk->context, "rawNewString"));
    if (!load_level || !new_string || !tc::simulation::table(sdk, &simulation) ||
        tc::events::onLevelLoad(sdk, level_loaded, nullptr) != TC_EVENT_OK)
        return 2;
    HMODULE recorder = LoadLibraryExW(L"tc_bench_probe.dll", nullptr,
                                      LOAD_LIBRARY_SEARCH_APPLICATION_DIR);
    if (!recorder)
        recorder = LoadLibraryExW(L"compile.dll", nullptr, LOAD_LIBRARY_SEARCH_APPLICATION_DIR);
    const auto start_capture = std::bit_cast<int (*)()>(
        recorder ? GetProcAddress(recorder, "tc_bench_start_capture") : nullptr);
    if (!start_capture || start_capture() != 0) {
        report("resident: compiler/JIT recorder unavailable");
        return 3;
    }
    plugin->on_frame = frame;
    report("resident: armed");
    return 0;
}
