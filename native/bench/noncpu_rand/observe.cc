#include <windows.h>

#include <array>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>
#include "board_bind.hh"

namespace {

using Clock = std::chrono::steady_clock;
constexpr std::array<int64_t, 8> targets{0, 1, 2, 3, 1048576, 4294967294, 4294967295, 4294967296};
constexpr unsigned sample_count = 45;
constexpr uint8_t cycle_speed_command = 2;
constexpr int64_t uncapped_speed_millihz = 1000000000000;

const TCHost* host = nullptr;
TCBoardApiV4 boards{};
tc::sim_channel::Api channels{};
tc::simulation::Api simulation{};
tc::TCSimGetSettingFn read_command = nullptr;
tc::TCSimSetSettingFn write_command = nullptr;
const volatile float* frequency = nullptr;
const volatile double* phase = nullptr;
std::filesystem::path output;
TCGameHandle board{};
std::array<TCSimChannelV1, 2> signals{};
std::array<TCSimChannelV1, 6> phase_signals{};
bool phase_check = false;
struct PhaseReading {
    int64_t cycle{};
    std::array<uint64_t, 6> values{};
};
std::array<PhaseReading, 4> before_refresh{};
std::array<TCSimulationControlV1, 4> phase_requests{};
PhaseReading after_refresh{};

struct Observation {
    int64_t cycle{};
    std::array<uint64_t, 2> values{};
    unsigned stable_frames{};
};
struct Sample {
    double time{};
    double span{};
    int64_t cycle{};
    double hz{};
    double phase{};
};

std::array<Observation, targets.size()> proof{};
std::array<Sample, sample_count> samples{};
std::size_t checkpoint = 0;
std::size_t proof_count = 4;
std::size_t sample_index = 0;
Observation paused{};
unsigned stable_frames = 0;
Clock::time_point started;
int64_t previous_cycle = -2;
int64_t speed_millihz = 0;
int64_t original_speed_millihz = 0;
bool uncapped = false;

enum class Stage {
    wait_for_capture, wait_for_proof, reset_before_proof, check_target, check_phase_refresh,
    reset_after_proof, wait_for_measure, measure, pause, reset_after_measure,
    complete, failed,
};
Stage stage = Stage::wait_for_capture;

void fail(const char* reason)
{
    if (stage == Stage::measure || stage == Stage::check_target)
        tc::simulation::pause(simulation);
    if (uncapped)
        write_command(cycle_speed_command, original_speed_millihz);
    stage = Stage::failed;
    host->log(host->context, reason);
    std::ofstream error(output / "observation-error.txt");
    error << reason << '\n';
}

template<class Write>
bool publish(const char* name, Write write)
{
    const auto path = output / name;
    auto part = path;
    part += ".part";
    std::ofstream file(part);
    file << std::setprecision(17);
    file << "{\"pid\":" << GetCurrentProcessId() << ",\"generation\":" << board.generation;
    write(file);
    file << "}\n";
    file.close();
    return file && MoveFileExW(part.c_str(), path.c_str(), MOVEFILE_WRITE_THROUGH) != 0;
}

bool requested(const char* marker)
{
    return GetFileAttributesW((output / marker).c_str()) != INVALID_FILE_ATTRIBUTES;
}

bool same_board()
{
    TCGameHandle current{};
    return boards.get_current(boards.context, &current) == TC_HANDLE_OK &&
           current.generation == board.generation && current.token == board.token;
}

bool bind_board()
{
    const auto binding = rand_board::bind(boards, channels, simulation);
    board = binding.board;
    const bool diagnostic_written = publish("binding.json", [&](std::ostream& file) {
        rand_board::write_diagnostic(file, binding);
    });
    if (binding.error) {
        const std::string message = std::string("rand-1: board binding failed at ") + binding.error +
                                    (diagnostic_written ? " (binding.json)" : " (diagnostic write failed)");
        fail(message.c_str());
        return false;
    }
    if (!diagnostic_written) {
        fail("rand-1: cannot write binding.json");
        return false;
    }
    for (std::size_t i = 0; i < signals.size(); ++i) {
        const auto& signal = binding.signals[i];
        const auto& channel = signal.candidates[*signal.selected].info;
        signals[i] = {sizeof(TCSimChannelV1), TCSIM_CHANNEL_VERSION_1,
                      channel.channel_id, channel.byte_offset, channel.bits, 0};
    }
    if (publish("board.json", [&](std::ostream& file) { rand_board::write_board(file, binding); }))
        return true;
    fail("rand-1: cannot write board.json");
    return false;
}

bool begin_reset(Stage next)
{
    stable_frames = 0;
    if (tc::simulation::reset(simulation) != TC_SIMULATION_OK)
        return false;
    stage = next;
    return true;
}

bool load_phase_slots()
{
    std::ifstream file(output / "phase-slots");
    uint64_t pid{}, generation{}, state_bytes{};
    if (!(file >> pid >> generation >> state_bytes) || pid != GetCurrentProcessId() ||
        generation != board.generation || state_bytes > tc::simulation::stateSize(simulation))
        return false;
    for (std::size_t i = 0; i < phase_signals.size(); ++i) {
        uint64_t offset{};
        const uint32_t bits = i < 4 ? 32u : 1u;
        const uint64_t bytes = (bits + 7) / 8;
        if (!(file >> offset) || offset >= state_bytes || bytes > state_bytes - offset)
            return false;
        if (i < signals.size()) {
            if (signals[i].byte_offset != offset || signals[i].bits != bits)
                return false;
            phase_signals[i] = signals[i];
        } else {
            phase_signals[i] = {sizeof(TCSimChannelV1), TCSIM_CHANNEL_VERSION_1,
                                0, offset, bits, 0};
        }
        for (std::size_t j = 0; j < i; ++j) {
            const auto& other = phase_signals[j];
            if (offset < other.byte_offset + (other.bits + 7) / 8 &&
                other.byte_offset < offset + bytes)
                return false;
        }
    }
    file >> std::ws;
    return file.eof();
}

bool begin_target()
{
    stable_frames = 0;
    if (tc::simulation::runTo(simulation, targets[checkpoint]) != TC_SIMULATION_OK)
        return false;
    if (phase_check && tc::simulation::control(simulation, &phase_requests[checkpoint]) !=
                           TC_SIMULATION_OK)
        return false;
    stage = Stage::check_target;
    return true;
}

bool reset_stable(int64_t cycle)
{
    if (cycle == -1)
        return ++stable_frames >= 3;
    stable_frames = 0;
    return false;
}

bool sample_phase(PhaseReading& reading, uint32_t& stable)
{
    return tc::simulation::sample(simulation, phase_signals.data(), phase_signals.size(),
                                  reading.values.data(), &reading.cycle, &stable) == TC_SIMULATION_OK;
}

void observe_target(int64_t cycle)
{
    const auto target = targets[checkpoint];
    if (cycle > target) {
        fail("rand-1: SDK run exceeded the requested target");
        return;
    }
    if (cycle != target) {
        stable_frames = 0;
        return;
    }
    uint32_t stable = 0;
    Observation now{};
    PhaseReading current_phase{};
    bool sampled = false;
    if (phase_check) {
        sampled = sample_phase(current_phase, stable);
        now.cycle = current_phase.cycle;
        now.values = {current_phase.values[0], current_phase.values[1]};
    } else {
        sampled = tc::simulation::sample(simulation, signals.data(), signals.size(),
                                         now.values.data(), &now.cycle, &stable) == TC_SIMULATION_OK;
    }
    if (!sampled) {
        fail("rand-1: SDK state snapshot failed");
        return;
    }
    if (!stable || now.cycle != target) {
        stable_frames = 0;
        return;
    }
    if (proof[checkpoint].values != now.values ||
        (phase_check && before_refresh[checkpoint].values != current_phase.values))
        stable_frames = 0;
    now.stable_frames = ++stable_frames;
    proof[checkpoint] = now;
    if (phase_check)
        before_refresh[checkpoint] = current_phase;
    if (stable_frames < 3)
        return;
    std::ostringstream line;
    line << "rand-1: cycle=" << now.cycle << " visible=" << now.values[0]
         << " feedback=" << now.values[1];
    host->log(host->context, line.str().c_str());
    if (++checkpoint == proof_count) {
        if (phase_check) {
            if (tc::simulation::pause(simulation) != TC_SIMULATION_OK) {
                fail("rand-1: SDK diagnostic pause/refresh failed");
                return;
            }
            stable_frames = 0;
            stage = Stage::check_phase_refresh;
        } else if (!begin_reset(Stage::reset_after_proof)) {
            fail("rand-1: SDK reset after proof failed");
        }
    } else if (!begin_target()) {
        fail("rand-1: SDK run request failed");
    }
}

void write_observation(std::ostream& file, const Observation& row)
{
    file << "{\"cycle\":" << row.cycle << ",\"visible\":" << row.values[0]
         << ",\"feedback\":" << row.values[1] << ",\"stable_frames\":"
         << row.stable_frames << '}';
}

void write_phase_reading(std::ostream& file, const PhaseReading& row)
{
    file << "{\"cycle\":" << row.cycle << ",\"visible\":" << row.values[0]
         << ",\"feedback\":" << row.values[1] << ",\"word_memory\":" << row.values[2]
         << ",\"word_cache\":" << row.values[3] << ",\"boot_memory\":" << row.values[4]
         << ",\"boot_cache\":" << row.values[5] << '}';
}

bool publish_phase()
{
    return publish("phase.json", [](std::ostream& file) {
        file << ",\"targets\":[";
        for (std::size_t i = 0; i < before_refresh.size(); ++i) {
            if (i)
                file << ',';
            const auto& request = phase_requests[i];
            file << "{\"target\":" << targets[i] << ",\"sdk_target\":" << request.last_target
                 << ",\"sdk_effective\":" << request.last_effective << ",\"sdk_start\":"
                 << request.last_cycle << ",\"sdk_requests\":" << request.requests
                 << ",\"sdk_clamped\":" << request.clamped << ",\"sdk_slice\":" << request.slice
                 << ",\"before_explicit_refresh\":";
            write_phase_reading(file, before_refresh[i]);
            file << '}';
        }
        file << "],\"pause_refresh_target\":" << targets[before_refresh.size() - 1]
             << ",\"pause_status\":" << TC_SIMULATION_OK << ",\"after_explicit_refresh\":";
        write_phase_reading(file, after_refresh);
    });
}

void observe_phase_refresh()
{
    PhaseReading reading{};
    uint32_t stable = 0;
    if (!sample_phase(reading, stable)) {
        fail("rand-1: SDK snapshot after diagnostic pause/refresh failed");
        return;
    }
    if (!stable) {
        stable_frames = 0;
        return;
    }
    if (reading.cycle != before_refresh.back().cycle) {
        fail("rand-1: diagnostic pause/refresh changed cycle");
        return;
    }
    if (reading.values != after_refresh.values)
        stable_frames = 0;
    after_refresh = reading;
    if (++stable_frames >= 3 && (!publish_phase() || !begin_reset(Stage::reset_after_proof)))
        fail("rand-1: cannot write phase evidence or reset after proof");
}

bool publish_proof()
{
    return publish("state.json", [](std::ostream& file) {
        file << ",\"reset_before\":-1,\"reset_after\":-1,\"checkpoints\":[";
        for (std::size_t i = 0; i < proof_count; ++i) {
            if (i)
                file << ',';
            write_observation(file, proof[i]);
        }
        file << ']';
    });
}

void sample_window()
{
    const auto before = Clock::now();
    const double elapsed = std::chrono::duration<double>(before - started).count();
    if (elapsed < static_cast<double>(sample_index + 1))
        return;
    const auto cycle = tc::simulation::cycle(simulation);
    const double first_phase = *phase;
    const double hz = *frequency;
    const double last_phase = *phase;
    const auto after = Clock::now();
    if (read_command(cycle_speed_command) != speed_millihz || first_phase != last_phase ||
        !std::isfinite(hz) || !std::isfinite(last_phase) ||
        elapsed > static_cast<double>(sample_index + 1) + 0.15) {
        fail("rand-1: missed fixed sampling slot or clock target changed");
        return;
    }
    samples[sample_index++] = {elapsed, std::chrono::duration<double>(after - before).count(),
                               cycle, hz, last_phase};
    if (sample_index != samples.size())
        return;
    if (tc::simulation::pause(simulation) != TC_SIMULATION_OK) {
        fail("rand-1: SDK pause request failed");
        return;
    }
    stable_frames = 0;
    stage = Stage::pause;
}

bool publish_samples()
{
    return publish("samples.json", [](std::ostream& file) {
        file << ",\"clock_target_millihz\":" << speed_millihz
             << ",\"original_clock_target_millihz\":" << original_speed_millihz << ",\"paused\":";
        write_observation(file, paused);
        file << ",\"reset_cycle\":-1,\"rows\":[";
        const char* separator = "";
        for (std::size_t i = 0; i < samples.size(); ++i) {
            const auto& row = samples[i];
            file << separator << "{\"slot\":" << i + 1 << ",\"t\":" << row.time
                 << ",\"read_span\":" << row.span << ",\"cycle\":" << row.cycle
                 << ",\"hz\":" << row.hz << ",\"phase\":" << row.phase << '}';
            separator = ",";
        }
        file << ']';
    });
}

void frame(void*, const TCFrame*)
{
    if (stage == Stage::complete || stage == Stage::failed)
        return;
    if (stage == Stage::wait_for_capture) {
        if (requested("bind") && bind_board())
            stage = Stage::wait_for_proof;
        return;
    }
    if (!same_board()) {
        fail("rand-1: board generation changed");
        return;
    }
    if (stage == Stage::measure) {
        sample_window();
        return;
    }
    const auto cycle = tc::simulation::cycle(simulation);
    switch (stage) {
    case Stage::wait_for_proof:
        if (requested("prove")) {
            phase_check = requested("phase-slots");
            if (phase_check && (requested("prove-long") || !load_phase_slots())) {
                fail("rand-1: invalid diagnostic phase layout or mode");
                break;
            }
            if (requested("prove-long"))
                proof_count = targets.size();
            if (!begin_reset(Stage::reset_before_proof))
                fail("rand-1: SDK reset before proof failed");
        }
        break;
    case Stage::reset_before_proof:
        if (reset_stable(cycle) && !begin_target())
            fail("rand-1: initial SDK run request failed");
        break;
    case Stage::check_target:
        observe_target(cycle);
        break;
    case Stage::check_phase_refresh:
        observe_phase_refresh();
        break;
    case Stage::reset_after_proof:
        if (reset_stable(cycle)) {
            if (publish_proof())
                stage = Stage::wait_for_measure;
            else
                fail("rand-1: cannot write state proof");
        }
        break;
    case Stage::wait_for_measure:
        if (requested("measure")) {
            original_speed_millihz = read_command(cycle_speed_command);
            if (phase_check && requested("measure-uncapped")) {
                if (!write_command) {
                    fail("rand-1: SDK command-setting alias unavailable");
                    break;
                }
                uncapped = true;
                write_command(cycle_speed_command, uncapped_speed_millihz);
            }
            speed_millihz = read_command(cycle_speed_command);
            started = Clock::now();
            if (cycle != -1 || speed_millihz <= 0 ||
                (uncapped && speed_millihz != uncapped_speed_millihz) ||
                tc::simulation::runTo(simulation, INT64_MAX) != TC_SIMULATION_OK)
                fail("rand-1: cannot start steady run at reset state");
            else
                stage = Stage::measure;
        }
        break;
    case Stage::pause: {
        uint32_t stable = 0;
        Observation now{};
        if (cycle != previous_cycle) {
            stable_frames = 0;
            previous_cycle = cycle;
            break;
        }
        if (tc::simulation::sample(simulation, signals.data(), signals.size(), now.values.data(),
                                   &now.cycle, &stable) != TC_SIMULATION_OK) {
            fail("rand-1: paused SDK state snapshot failed");
            break;
        }
        if (!stable || now.cycle != cycle) {
            stable_frames = 0;
            break;
        }
        if (paused.values != now.values)
            stable_frames = 0;
        now.stable_frames = ++stable_frames;
        paused = now;
        if (stable_frames >= 3 && !begin_reset(Stage::reset_after_measure))
            fail("rand-1: SDK reset after measurement failed");
        break;
    }
    case Stage::reset_after_measure:
        if (reset_stable(cycle)) {
            if (uncapped) {
                write_command(cycle_speed_command, original_speed_millihz);
                uncapped = false;
            }
            if (publish_samples())
                stage = Stage::complete;
            else
                fail("rand-1: cannot write fixed window samples");
        }
        break;
    default:
        break;
    }
}

}  // namespace

extern "C" TC_MOD_EXPORT int tc_mod_load(const TCHost* sdk, TCPlugin* plugin)
{
    wchar_t path[MAX_PATH]{};
    const DWORD length = GetEnvironmentVariableW(L"TC_NONCPU_EVIDENCE", path, MAX_PATH);
    if (!sdk || !plugin || sdk->api_version != TC_MOD_API_VERSION ||
        plugin->size < sizeof(*plugin) || !sdk->log || !sdk->resolve_symbol ||
        !sdk->query_service || !length || length >= MAX_PATH - 32)
        return 1;
    host = sdk;
    output = path;
    if (sdk->query_service(sdk->context, TC_SERVICE_BOARD, TC_BOARD_API_VERSION_4,
                           &boards, sizeof(boards)) != TC_SERVICE_OK ||
        boards.version != TC_BOARD_API_VERSION_4 || boards.size < sizeof(boards) ||
        !boards.get_current || !boards.capture_objects || !boards.read_component ||
        !boards.read_wire || !tc::simulation::table(sdk, &simulation) ||
        !tc::sim_channel::table(sdk, &channels))
        return 2;
    read_command = reinterpret_cast<tc::TCSimGetSettingFn>(
        sdk->resolve_symbol(sdk->context, "get_command_setting__modelZsimulator95types_u124"));
    if (sdk->resolve_alias)
        write_command = reinterpret_cast<tc::TCSimSetSettingFn>(
            sdk->resolve_alias(sdk->context, "sim.setting.set"));
    frequency = static_cast<volatile const float*>(sdk->resolve_symbol(
        sdk->context, "sim_speed__presenterZutilities_u29531"));
    phase = static_cast<volatile const double*>(sdk->resolve_symbol(
        sdk->context, "last_speed_check__presenterZutilities_u29534"));
    if (!read_command || !frequency || !phase)
        return 3;
    plugin->on_frame = frame;
    host->log(host->context, "rand-1: SDK observer armed");
    return 0;
}
