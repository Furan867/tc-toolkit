#include "prepared_run_test_input.hh"
#include "run_templates.hh"

#include <algorithm>
#include <fstream>
#include <iostream>
#include <utility>

namespace {
using namespace tc::si;
using namespace tc::si::test_input;

void check_effect_cannot_be_omitted(const SemanticGraph& graph, ExecutionPlan plan, EffectId effect) {
    require(std::erase(plan.blocks.front().steps, Step{effect}) == 1, "effect missing in original plan");
    try {
        validate_plan(graph, plan);
    } catch (const RunPlanError&) {
        return;
    }
    throw RunPlanError("plan accepted a missing bus or cache effect");
}

void emit_fixture(std::istream& input) {
    auto request = read_prepared_request(input);
    RunTemplateBindings bindings{request.identity, {}, {}, {}, {}};
    require(request.state_slots.empty(), "unexpected legacy slot table");
    bindings.external_input_nets.resize(count(input, "external_input_nets", 2048));
    for (auto& net : bindings.external_input_nets) read(input, net);
    bindings.parent_actions.resize(count(input, "parent_actions", 256));
    for (auto& parent : bindings.parent_actions) {
        read(input, parent.record_index, parent.permanent_id);
        parent.aliases.resize(count(input, "aliases", 256));
        for (auto& alias : parent.aliases) {
            read(input, alias.pin, alias.net);
            alias.tagged = true;
            alias.owns_bus_tail = true;
        }
    }
    bindings.shared_buses.resize(count(input, "shared_buses", 256));
    for (auto& bus : bindings.shared_buses) {
        read(input, bus.net, bus.tail_record, bus.tail_pin);
        bus.contributors.resize(count(input, "contributors", 256));
        for (auto& driver : bus.contributors) read(input, driver);
        bus.early_value_readers.resize(count(input, "early_value_readers", 256));
        for (auto& reader : bus.early_value_readers) read(input, reader.record_index, reader.pin);
    }
    bindings.projected_guarded_drives.resize(count(input, "projected_guarded_drives", 256));
    for (auto& drive : bindings.projected_guarded_drives) {
        std::uint64_t cache_offset = 0;
        read(input, drive.record_index, drive.permanent_id, drive.data_input_offset, cache_offset);
        drive.cache = {drive.record_index};
        request.state_slots.push_back({drive.cache, Width::u32, cache_offset});
    }
    bindings.output_boundaries.resize(count(input, "buffer_outputs", 256));
    for (auto& boundary : bindings.output_boundaries) {
        read(input, boundary.record_index);
        boundary.pin = 0;
        boundary.readers = {true, {}, true};
    }
    finish(input);
    const auto graph = build_run_graph(std::move(request), bindings);
    const auto plan = original_plan(graph);
    const auto region = emit_run(graph, plan);
    std::size_t tails = 0;
    std::size_t caches = 0;
    for (std::size_t i = 0; i < graph.original_order.size(); ++i) {
        const auto* id = std::get_if<EffectId>(&graph.original_order[i]);
        if (!id) continue;
        const auto& effect = graph.effects.at(id->index);
        check_effect_cannot_be_omitted(graph, plan, *id);
        if (const auto* cache = std::get_if<CacheWrite>(&effect.op)) {
            require(!effect.guard && cache->result.slot.index == effect.origin.record_index,
                    "expected an unconditional cache write");
            ++caches;
            continue;
        }
        const auto& bus = bindings.shared_buses.at(tails++);
        require(std::holds_alternative<Halt>(effect.op) && effect.guard &&
                    effect.origin.record_index == bus.tail_record,
                "wrong diagnostic owner");
        const auto& conflict = std::get<UnsignedCompare>(graph.definitions.at(effect.guard->index).op);
        const auto valid_id = std::get<ValueId>(graph.original_order.at(i + 1));
        const auto& valid_def = graph.definitions.at(valid_id.index);
        const auto& valid = std::get<UnsignedCompare>(valid_def.op);
        require(valid_def.origin == effect.origin && conflict.relation == UnsignedRelation::greater &&
                    valid.relation == UnsignedRelation::greater_equal &&
                    conflict.lhs == valid.lhs && conflict.rhs == valid.rhs,
                "wrong settlement comparisons");
        std::cout << "BUS " << bus.net << ' ' << valid.lhs.index << ' ' << valid.rhs.index
                  << ' ' << valid_id.index << '\n';
    }
    require(tails == bindings.shared_buses.size() && caches == bindings.projected_guarded_drives.size(),
            "missing settlement or cache write");
    for (const auto& bound : bindings.output_boundaries) {
        const auto def = std::ranges::find_if(graph.definitions, [&](const Definition& value) {
            return value.origin.record_index == bound.record_index && value.boundary.complete;
        });
        require(def != graph.definitions.end(), "missing buffer output");
        std::cout << "BUFFER " << bound.record_index << ' ' << def->id.index << '\n';
    }
    std::cout << "SI\n" << region;
}
}  // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 2, "usage: run_guarded_drive_test PREPARED");
        std::ifstream input(argv[1]);
        emit_fixture(input);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL guarded drive fixture: " << error.what() << '\n';
        return 1;
    }
}
