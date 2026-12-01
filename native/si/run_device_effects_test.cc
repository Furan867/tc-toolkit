#include "prepared_run_test_input.hh"
#include "run_templates.hh"

#include <algorithm>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <string>
#include <utility>

namespace {
using namespace tc::si;
using namespace tc::si::test_input;

void emit_device(std::istream& input) {
    auto request = read_prepared_request(input);
    require(!request.records.empty() && request.records.size() <= 2 && request.state_slots.empty(),
            "expected device projection with an optional consumer");
    RunTemplateBindings bindings{request.identity, {}, {}, {}, {}};
    RunDeviceBinding binding{};
    expect(input, "device");
    std::string kind;
    read(input, binding.record_index, binding.permanent_id, kind);
    if (kind == "halt") {
        HaltMessageBinding message;
        auto quoted_message = std::quoted(message.message);
        read(input, quoted_message);
        binding.device = std::move(message);
    } else if (kind == "screen") {
        ScreenBankBinding screen{};
        read(input, screen.byte_offset);
        binding.device = screen;
    } else if (kind == "time") {
        binding.device = TimeBinding{};
    } else if (kind == "coordinate_keyboard") {
        std::uint64_t byte_offset = 0;
        read(input, byte_offset);
        constexpr StateSlotId cache{0};
        request.state_slots.push_back({cache, Width::u32, byte_offset});
        binding.device = CoordinateKeyboardBinding{cache};
    } else {
        throw RunPlanError("unsupported device configuration");
    }
    bindings.devices.push_back(std::move(binding));
    bindings.external_input_nets.resize(count(input, "external_input_nets", 3));
    for (auto& net : bindings.external_input_nets) read(input, net);
    bindings.output_boundaries.resize(count(input, "output_boundaries", 4));
    for (auto& boundary : bindings.output_boundaries) {
        read(input, boundary.record_index, boundary.pin, boundary.readers.complete,
             boundary.readers.has_out_of_region_readers);
    }
    finish(input);
    const auto graph = build_run_graph(std::move(request), bindings);
    const auto plan = original_plan(graph);
    require(graph.effects.size() == 1, "expected one ordered device effect");
    auto dropped = plan;
    std::erase(dropped.blocks.front().steps, Step{graph.effects.front().id});
    bool rejected = false;
    try {
        validate_plan(graph, dropped);
    } catch (const RunPlanError&) {
        rejected = true;
    }
    require(rejected, "plan dropped device effect");

    std::string mapping;
    for (const auto& output : graph.published_outputs) {
        const auto port = std::ranges::find_if(graph.request.ports, [&](const Port& p) {
            return p.record_index == output.action.record_index &&
                   p.direction == PortDirection::output && p.pin == output.pin;
        });
        require(port != graph.request.ports.end(), "projection result has no matching output pin");
        mapping += "RESULT " + std::to_string(port->net) + ' ' + std::to_string(output.value.index) + '\n';
    }
    std::cout << mapping << emit_run(graph, plan);
}
}  // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 2, "usage: run_device_effects_test PREPARED");
        std::ifstream input(argv[1], std::ios::binary);
        emit_device(input);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL device projection: " << error.what() << '\n';
        return 1;
    }
}
