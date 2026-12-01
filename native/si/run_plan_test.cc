#include "run_plan.hh"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string_view>

namespace {

using namespace tc::si;

constexpr Action early{0, Phase::early};
constexpr Action late{0, Phase::late};
constexpr StateSlotId state{0};
constexpr StateSlotId cache{1};
constexpr ValueId set{0};
constexpr ValueId value{1};
constexpr ValueId old{2};
constexpr ValueId one{3};
constexpr ValueId increment{4};
constexpr ValueId selected{5};
constexpr EffectId save{0};
constexpr EffectId commit{1};
constexpr EffectId output{2};

SemanticGraph counter_graph() {
    return {
        {{"offline", "counter-test", "manual", 0, 4, std::string(64, 'a')},
         {{0, 0, 0}}, {}, {{state, Width::u8, 0}, {cache, Width::u8, 1}},
         {early, late}, ActionOrderEvidence::observed_region},
        {{set, early, Width::u1, Input{0}, {}},
         {value, early, Width::u8, Input{1}, {}},
         {old, early, Width::u8, StateRead{{state, {0}}}, {}},
         {one, late, Width::u8, Constant{1}, {}},
         {increment, late, Width::u8, Binary{BitOp::add, old, one}, {true, {}}},
         {selected, late, Width::u8, Select{set, value, increment}, {}}},
        {{save, early, {}, CacheWrite{{cache, {1}}, old}},
         {commit, late, {}, StateWrite{{state, {1}}, selected}},
         {output, late, {}, Output{0, old}}},
        {set, value, old, save, one, increment, selected, commit, output}
    };
}

ExecutionPlan demand_plan(const SemanticGraph& graph) {
    return {graph.request.identity, {0}, {
        {{0}, {}, {set, value, old, save, one}, Branch{set, {1}, {2}, {3}}},
        {{1}, {}, {}, {}},
        {{2}, {}, {increment}, {}},
        {{3}, {{selected, value, increment}}, {commit, output}, {}}
    }};
}

void require(bool condition, std::string_view message) {
    if (!condition) throw std::runtime_error(std::string(message));
}

void reject(const SemanticGraph& graph, const ExecutionPlan& plan, std::string_view name,
            std::string_view diagnostic) {
    try {
        (void)emit_run(graph, plan);
    } catch (const RunPlanError& error) {
        require(std::string_view(error.what()).find(diagnostic) != std::string_view::npos,
                std::string(name) + " wrong diagnostic: " + error.what());
        std::cout << "PASS rejected " << name << ": " << error.what() << '\n';
        return;
    }
    throw std::runtime_error("accepted " + std::string(name));
}

void write_region(const std::filesystem::path& path, const std::string& region) {
    std::ofstream out(path, std::ios::binary);
    out << region;
    require(static_cast<bool>(out), "cannot write " + path.string());
}

void test_negatives(const SemanticGraph& graph, const ExecutionPlan& demand) {
    auto wrong_request = demand;
    ++wrong_request.request.request_index;
    reject(graph, wrong_request, "wrong request", "request identity");

    auto extra_reader = graph;
    std::get<Output>(extra_reader.effects.back().op).value = increment;
    reject(extra_reader, demand, "unconditional reader", "additional graph reader");

    auto unknown = graph;
    unknown.definitions[increment.index].boundary.complete = false;
    reject(unknown, demand, "unknown boundary", "unknown boundary");

    auto external = graph;
    external.definitions[increment.index].boundary.readers = {late};
    reject(external, demand, "known external reader", "external boundary reader");

    auto outside = graph;
    outside.definitions[increment.index].boundary.has_out_of_region_readers = true;
    (void)emit_run(outside, original_plan(outside));
    reject(outside, demand, "known reader outside the region", "external boundary reader");

    auto wrong_state = graph;
    wrong_state.definitions.push_back({{6}, late, Width::u8, StateRead{{state, {0}}}, {}});
    wrong_state.original_order.insert(wrong_state.original_order.end() - 1, ValueId{6});
    auto wrong_state_plan = demand;
    wrong_state_plan.blocks.back().steps.insert(wrong_state_plan.blocks.back().steps.end() - 1,
                                               ValueId{6});
    reject(wrong_state, wrong_state_plan, "stale read after state write", "state read version");

    auto wrong_arm = demand;
    wrong_arm.blocks.back().merges.front().from_true = old;
    reject(graph, wrong_arm, "wrong available merge input", "merge sources");

    auto missing_arm = demand;
    missing_arm.blocks[2].steps.clear();
    reject(graph, missing_arm, "unavailable merge input", "branch-local producer");

    auto same_value = graph;
    std::get<CacheWrite>(same_value.effects.front().op).result = {state, {1}};
    std::get<StateWrite>(same_value.effects[commit.index].op).result.version = {2};
    validate_graph(same_value);  // CacheWrite now stores old back to the very same slot.
    (void)emit_run(same_value, demand);
    auto missing_effect = demand;
    std::erase(missing_effect.blocks.front().steps, Step{save});
    reject(same_value, missing_effect, "omitted same-value store", "original steps");

    auto duplicate_effect = demand;
    duplicate_effect.blocks.back().steps.push_back(output);
    reject(graph, duplicate_effect, "duplicate output effect", "original steps");

    auto reordered_effects = original_plan(graph);
    std::iter_swap(reordered_effects.blocks.front().steps.end() - 2,
                   reordered_effects.blocks.front().steps.end() - 1);
    reject(graph, reordered_effects, "reordered state write and output", "original steps");

    auto moved_read = demand;
    std::erase(moved_read.blocks.front().steps, Step{old});
    moved_read.blocks.back().steps.insert(moved_read.blocks.back().steps.end() - 1, old);
    reject(graph, moved_read, "moved state read across write", "original steps");

    auto guarded = graph;
    guarded.definitions[increment.index].width = Width::u1;
    guarded.definitions[increment.index].op = Convert{old};
    guarded.definitions.push_back({{6}, early, Width::u1, Convert{value}, {}});
    guarded.original_order.insert(guarded.original_order.begin() + 2, ValueId{6});
    guarded.definitions[selected.index] = {
        selected, late, Width::u1, Select{set, {6}, increment}, {}};
    guarded.definitions.push_back({{7}, late, Width::u8, Convert{selected}, {}});
    guarded.original_order.insert(guarded.original_order.end() - 2, ValueId{7});
    std::get<StateWrite>(guarded.effects[commit.index].op).value = {7};
    guarded.effects[output.index].guard = increment;
    auto guarded_plan = demand;
    guarded_plan.blocks.front().steps.insert(guarded_plan.blocks.front().steps.begin() + 2,
                                             ValueId{6});
    guarded_plan.blocks.back().merges.front().from_true = ValueId{6};
    guarded_plan.blocks.back().steps.insert(guarded_plan.blocks.back().steps.begin(), ValueId{7});
    validate_graph(guarded);
    reject(guarded, guarded_plan, "effect guard reader", "additional graph reader");

    auto wrong_branch = demand;
    wrong_branch.blocks.front().branch->condition = old;
    reject(graph, wrong_branch, "branch condition from another value", "condition must match");
}

}  // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 2, "usage: run_plan_test OUTPUT_DIRECTORY");
        const std::filesystem::path work = argv[1];
        const SemanticGraph graph = counter_graph();
        const ExecutionPlan demand = demand_plan(graph);
        test_negatives(graph, demand);
        write_region(work / "original.si", emit_run(graph, original_plan(graph)));
        write_region(work / "demand.si", emit_run(graph, demand));
        std::cout << "PASS emitted original and demand plans for the same graph\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL " << error.what() << '\n';
        return 1;
    }
}
