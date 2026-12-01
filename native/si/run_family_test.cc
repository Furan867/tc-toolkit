#include "prepared_run_test_input.hh"
#include "run_templates.hh"

#include <algorithm>
#include <fstream>
#include <iostream>
#include <map>
#include <utility>

namespace {
using namespace tc::si;
using namespace tc::si::test_input;

void emit_fixture(std::istream& input) {
    auto request = read_prepared_request(input);
    RunTemplateBindings bindings{request.identity, {}, {}, {}, {}};
    require(request.state_slots.empty(), "family fixture cannot observe state effects");
    std::map<std::uint32_t, std::uint32_t> output_widths;
    for (const Port& port : request.ports) {
        if (port.direction == PortDirection::output) {
            require(port.pin == 0 && output_widths.emplace(port.record_index, port.bits).second,
                    "family fixture needs one output pin per record");
        }
    }
    for (auto& record : request.records) {
        if (record.kind != 101) continue;
        StaticIndexerFields fields{};
        SavedStaticIndexerBinding saved{};
        expect(input, "saved_static_indexer");
        read(input, fields.output_bits, fields.config_length, fields.config_payload,
             saved.record_index, saved.permanent_id, saved.lsb_offset);
        record.static_indexer = fields;
        bindings.saved_static_indexers.push_back(saved);
    }
    bindings.external_input_nets.resize(count(input, "external_input_nets", 4096));
    for (auto& net : bindings.external_input_nets) read(input, net);
    bindings.output_boundaries.resize(count(input, "output_boundaries", 4096));
    for (auto& boundary : bindings.output_boundaries) {
        read(input, boundary.record_index, boundary.pin, boundary.readers.complete,
             boundary.readers.has_out_of_region_readers);
    }
    finish(input);
    const auto graph = build_run_graph(std::move(request), bindings);
    require(graph.effects.empty(), "family fixture cannot observe graph effects");
    std::map<Action, ValueId> outputs;
    for (const Step& step : graph.original_order) {
        const auto id = std::get<ValueId>(step);
        const auto& def = graph.definitions.at(id.index);
        if (!std::holds_alternative<ExternalInput>(def.op)) {
            // The pure one-output family actions publish their final definition.
            outputs.insert_or_assign(def.origin, id);
        }
    }
    std::string result;
    for (const Action& action : graph.request.actions) {
        const auto id = outputs.at(action);
        const auto& definition = graph.definitions.at(id.index);
        require(static_cast<std::uint32_t>(definition.width) == output_widths.at(action.record_index),
                "family result width disagrees with output pin");
        const auto boundary = std::ranges::find_if(bindings.output_boundaries, [&](const auto& entry) {
            return entry.record_index == action.record_index && entry.pin == 0;
        });
        require(boundary != bindings.output_boundaries.end() &&
                    definition.boundary.complete == boundary->readers.complete &&
                    definition.boundary.has_out_of_region_readers == boundary->readers.has_out_of_region_readers,
                "family result did not preserve output boundary evidence");
        result += "RESULT " + std::to_string(action.record_index) + ' ' + std::to_string(id.index) + '\n';
    }
    std::cout << result << emit_run(graph, original_plan(graph));
}
}  // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 2, "usage: run_family_test PREPARED");
        std::ifstream input(argv[1]);
        emit_fixture(input);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL family fixture: " << error.what() << '\n';
        return 1;
    }
}
