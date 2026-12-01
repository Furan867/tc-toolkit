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

void insert_halt_witness(SemanticGraph& graph, Action origin, std::uint32_t input_offset) {
    const auto commit = std::ranges::find_if(graph.effects, [&](const Effect& effect) {
        return effect.origin == origin && std::holds_alternative<StateWrite>(effect.op);
    });
    require(commit != graph.effects.end(), "halt witness must precede a late commit");
    const auto position = std::ranges::find(graph.original_order, Step{commit->id});
    require(position != graph.original_order.end(), "halt witness commit missing from order");
    const ValueId guard{static_cast<std::uint32_t>(graph.definitions.size())};
    const EffectId halt{static_cast<std::uint32_t>(graph.effects.size())};
    graph.definitions.push_back({guard, origin, Width::u1, Input{input_offset}, {}});
    graph.effects.push_back({halt, origin, guard, Halt{}});
    graph.original_order.insert(position, {Step{guard}, Step{halt}});
}

std::string audit_pairs(const SemanticGraph& graph, const RunTemplateBindings& bindings) {
    std::map<Action, const Effect*> effects;
    for (const auto& effect : graph.effects) {
        if (!std::holds_alternative<Halt>(effect.op)) {
            require(effects.emplace(effect.origin, &effect).second, "extra state pair effect");
        }
    }
    require(effects.size() == 2 * bindings.state_pairs.size(), "missing state pair effect");
    std::string result;
    for (const auto& pair : bindings.state_pairs) {
        const auto& cache = *effects.at({pair.early_record, Phase::early});
        const auto& late = *effects.at({pair.late_record, Phase::late});
        const auto& cached = std::get<CacheWrite>(cache.op);
        const auto& committed = std::get<StateWrite>(late.op);
        const auto& old = graph.definitions.at(cached.value.index);
        const auto& load = std::get<StateRead>(old.op);
        require(old.origin == cache.origin && load.source.slot == pair.state && load.source.version.index == 0 &&
                    cached.result.slot == pair.cache && cached.result.version.index == 1 && !cache.guard &&
                    committed.result.slot == pair.state && committed.result.version.index == 1,
                "state pair effect or reaching version mismatch");
        result += "RESULT " + std::to_string(pair.early_record) + ' ' + std::to_string(old.id.index) + '\n';
    }
    return result;
}

void emit_fixture(std::istream& input) {
    auto request = read_prepared_request(input);
    RunTemplateBindings bindings{request.identity, {}, {}, {}, {}};
    expect(input, "extended_state_pairs");
    read(input, bindings.enable_extended_state_pairs);
    bindings.state_pairs.resize(count(input, "state_pairs", 128));
    for (auto& pair : bindings.state_pairs) {
        read(input, pair.early_record, pair.late_record, pair.state.index, pair.cache.index);
    }
    bindings.external_input_nets.resize(count(input, "external_input_nets", 256));
    for (auto& net : bindings.external_input_nets) read(input, net);
    bindings.output_boundaries.resize(count(input, "output_boundaries", 256));
    for (auto& boundary : bindings.output_boundaries) {
        read(input, boundary.record_index, boundary.pin, boundary.readers.complete,
             boundary.readers.has_out_of_region_readers);
    }
    expect(input, "bit_reader");
    std::uint32_t bit_reader = 0;
    read(input, bit_reader);
    expect(input, "observe_halt");
    bool observe_halt = false;
    read(input, observe_halt);
    Action halt_before{0, Phase::late};
    std::uint32_t halt_input = 0;
    if (observe_halt) read(input, halt_before.record_index, halt_input);
    finish(input);
    auto graph = build_run_graph(std::move(request), bindings);
    if (observe_halt) insert_halt_witness(graph, halt_before, halt_input);
    const auto audit = audit_pairs(graph, bindings);
    const auto bit = std::ranges::find_if(graph.definitions, [&](const Definition& definition) {
        return definition.origin.record_index == bit_reader && std::holds_alternative<BitNot>(definition.op);
    });
    require(bit != graph.definitions.end(), "missing post-commit bit reader");
    const auto region = emit_run(graph, original_plan(graph));
    std::cout << audit << "BIT_RESULT " << bit->id.index << '\n' << region;
}
}  // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 2, "usage: run_state_pairs_test PREPARED");
        std::ifstream input(argv[1]);
        emit_fixture(input);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL state pairs: " << error.what() << '\n';
        return 1;
    }
}
