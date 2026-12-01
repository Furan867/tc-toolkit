#include "prepared_run_test_input.hh"
#include "run_templates.hh"

#include <algorithm>
#include <fstream>
#include <iostream>
#include <utility>

namespace {
using namespace tc::si;
using namespace tc::si::test_input;

void emit_fixture(std::istream& input) {
    auto request = read_prepared_request(input);
    RunTemplateBindings bindings{request.identity, {}, {}, {}, {}};
    require(request.state_slots.empty(), "shared action fixture needs no state slots");
    bindings.external_input_nets.resize(count(input, "external_input_nets", 4096));
    for (auto& net : bindings.external_input_nets) read(input, net);
    bindings.parent_actions.resize(count(input, "parent_actions", 256));
    for (auto& parent : bindings.parent_actions) {
        read(input, parent.record_index, parent.permanent_id);
        parent.aliases.resize(count(input, "aliases", 256));
        for (auto& alias : parent.aliases) {
            read(input, alias.pin, alias.net, alias.tagged, alias.owns_bus_tail);
        }
    }
    bindings.shared_buses.resize(count(input, "shared_buses", 256));
    for (auto& bus : bindings.shared_buses) {
        read(input, bus.net, bus.tail_record, bus.tail_pin);
        bus.contributors.resize(count(input, "contributors", 256));
        for (auto& driver : bus.contributors) read(input, driver);
    }
    bindings.output_boundaries.resize(count(input, "output_boundaries", 256));
    for (auto& boundary : bindings.output_boundaries) {
        read(input, boundary.record_index, boundary.pin);
        boundary.readers = {true, {}, true};
    }
    finish(input);
    const auto graph = build_run_graph(std::move(request), bindings);
    const auto plan = original_plan(graph);
    std::string results;
    std::size_t effect_count = 0;
    for (std::size_t i = 0; i < graph.original_order.size(); ++i) {
        const auto* id = std::get_if<EffectId>(&graph.original_order[i]);
        if (!id) continue;
        const auto& effect = graph.effects.at(id->index);
        const auto& bus = bindings.shared_buses.at(effect_count++);
        require(std::holds_alternative<Halt>(effect.op) && effect.guard &&
                    effect.origin.record_index == bus.tail_record,
                "shared tail did not own the halt effect");
        auto omitted = plan;
        auto& steps = omitted.blocks.at(0).steps;
        require(std::erase(steps, Step{*id}) == 1, "cannot remove diagnostic from original plan");
        bool rejected = false;
        try {
            static_cast<void>(emit_run(graph, omitted));
        } catch (const RunPlanError&) {
            rejected = true;
        }
        require(rejected, "validator accepted a plan missing a shared bus diagnostic");
        const auto& conflict = std::get<UnsignedCompare>(graph.definitions.at(effect.guard->index).op);
        const auto valid_id = std::get<ValueId>(graph.original_order.at(i + 1));
        const auto& valid_def = graph.definitions.at(valid_id.index);
        const auto& valid = std::get<UnsignedCompare>(valid_def.op);
        require(valid_def.origin == effect.origin && conflict.relation == UnsignedRelation::greater &&
                    valid.relation == UnsignedRelation::greater_equal &&
                    conflict.lhs == valid.lhs && conflict.rhs == valid.rhs,
                "shared tail did not publish matching validity");
        results += "BUS " + std::to_string(bus.net) + ' ' + std::to_string(bus.tail_record) + ' ' +
                   std::to_string(valid.lhs.index) + ' ' + std::to_string(valid_id.index) + '\n';
    }
    require(effect_count == bindings.shared_buses.size(), "missing shared tail effect");
    for (const auto& boundary : bindings.output_boundaries) {
        for (const auto& definition : graph.definitions) {
            if (definition.origin.record_index == boundary.record_index && definition.boundary.complete) {
                results += "OUT " + std::to_string(boundary.record_index) + ' ' +
                           std::to_string(definition.id.index) + '\n';
            }
        }
    }
    std::cout << results << emit_run(graph, plan);
}
}  // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 2, "usage: run_shared_actions_test PREPARED");
        std::ifstream input(argv[1]);
        emit_fixture(input);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL shared action fixture: " << error.what() << '\n';
        return 1;
    }
}
