#include "demand_plan.hh"
#include "run_plan.hh"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>

namespace {

using namespace tc::si;

constexpr Action action{0, Phase::early};
constexpr StateSlotId state{0}, cache{1};
constexpr ValueId condition{0}, first_fallback{1}, second_fallback{2}, old{3}, one{4},
                  increment{5}, first_result{6}, second_result{7}, other_condition{8};
constexpr EffectId cache_write{0}, commit{1}, first_output{2}, second_output{3};

Select selector(ValueId guard, bool needs_when_true, ValueId fallback) {
    return needs_when_true ? Select{guard, increment, fallback} : Select{guard, fallback, increment};
}

SemanticGraph fixture(bool needs_when_true) {
    return {
        {{"fixture-build", "fixture-board", "fixture-session", 1, 1, "fixture-source"},
         {{0, 0, 0}}, {}, {{state, Width::u8, 0}, {cache, Width::u8, 1}}, {action},
         ActionOrderEvidence::observed_region},
        {{condition, action, Width::u1, Input{0}, {}},
         {first_fallback, action, Width::u8, Input{1}, {}},
         {second_fallback, action, Width::u8, Input{3}, {}},
         {old, action, Width::u8, StateRead{{state, {0}}}, {}},
         {one, action, Width::u8, Constant{1}, {}},
         {increment, action, Width::u8, Binary{BitOp::add, old, one}, {true, {}}},
         {first_result, action, Width::u8, selector(condition, needs_when_true, first_fallback), {}},
         {second_result, action, Width::u8, selector(condition, needs_when_true, second_fallback), {}}},
        {{cache_write, action, {}, CacheWrite{{cache, {1}}, old}},
         {commit, action, {}, StateWrite{{state, {1}}, first_result}},
         {first_output, action, {}, Output{0, first_result}},
         {second_output, action, {}, Output{1, second_result}}},
        {condition, first_fallback, second_fallback, old, cache_write, one, increment,
         first_result, second_result, commit, first_output, second_output}
    };
}

void require(bool ok, const std::string& diagnostic) {
    if (!ok) throw std::runtime_error(diagnostic);
}

void write_region(const std::filesystem::path& path, const std::string& region) {
    std::ofstream out(path, std::ios::binary);
    out << region;
    out.close();
    require(static_cast<bool>(out), "cannot write " + path.string());
}

ExecutionPlan direct_merges(ExecutionPlan plan) {
    for (Merge& merge : plan.blocks.back().merges) merge.from_true = increment;
    return plan;
}

void test_specialized_sources(const std::filesystem::path& work, bool needs_when_true) {
    const auto graph = fixture(needs_when_true);
    const auto original = original_plan(graph);
    const auto demand = plan_single_demand(graph);
    require(demand.blocks.size() == 4 && demand.blocks.back().merges.size() == 2,
            "expected a shared demand diamond");
    const auto manual = direct_merges(demand);
    validate_plan(graph, demand);
    validate_plan(graph, manual);
    const auto specialized = specialize_shared_demand(graph, demand);
    const auto demand_si = emit_run(graph, demand);
    const auto specialized_si = emit_run(graph, specialized);
    require(demand_si.find(" ? ") != std::string::npos && specialized_si.find(" ? ") == std::string::npos,
            "expected both selects only in the baseline demand plan");
    require(specialized_si == emit_run(graph, manual), "specialization differs from validated direct sources");
    require(specialized_si == emit_run(graph, specialize_shared_demand(graph, specialized)),
            "specialization is not idempotent");
    const auto original_si = emit_run(graph, original);
    require(original_si == emit_run(graph, specialize_shared_demand(graph, original)),
            "specialization changed a branchless plan");
    const std::string prefix = needs_when_true ? "true-" : "false-";
    write_region(work / (prefix + "original.si"), original_si);
    write_region(work / (prefix + "demand.si"), demand_si);
    write_region(work / (prefix + "specialized.si"), specialized_si);
    std::cout << "PASS direct merge sources for demand polarity " << needs_when_true << '\n';
}

void reject(const SemanticGraph& graph, const ExecutionPlan& plan, std::string_view diagnostic) {
    const auto check = [&](const auto& run) {
        try {
            run();
        } catch (const RunPlanError& error) {
            require(std::string_view(error.what()).find(diagnostic) != std::string_view::npos,
                    std::string("unexpected rejection: ") + error.what());
            return;
        }
        throw std::runtime_error("expected rejection: " + std::string(diagnostic));
    };
    check([&] { validate_plan(graph, plan); });
    check([&] { (void)emit_run(graph, plan); });
    check([&] { (void)specialize_shared_demand(graph, plan); });
}

void test_no_demand_fact(const SemanticGraph& graph) {
    const auto demand = plan_single_demand(graph);
    require(demand.blocks.size() == 4 && demand.blocks.back().merges.size() == 2,
            "expected the baseline demand diamond to remain legal");
    require(emit_run(graph, demand) == emit_run(graph, specialize_shared_demand(graph, demand)),
            "specialization used an ambiguous OR guard");
    reject(graph, direct_merges(demand), "merges must match");

    auto forged_guard = direct_merges(demand);
    auto& terms = std::get<SharedDemandGuard>(forged_guard.blocks.front().branch->condition).terms;
    terms[1] = terms[0];
    reject(graph, forged_guard, "guard must match");
}

void test_ambiguous_guards() {
    auto graph = fixture(true);
    graph.definitions.back().op = selector(condition, false, second_fallback);
    test_no_demand_fact(graph);

    graph.definitions.back().op = selector(other_condition, true, second_fallback);
    graph.definitions.push_back({other_condition, action, Width::u1, Input{2}, {}});
    graph.original_order.insert(graph.original_order.begin() + 1, other_condition);
    test_no_demand_fact(graph);

    // Both reads now refer to one slot, but a write can make the two condition values differ.
    constexpr StateSlotId flag{2};
    constexpr EffectId update_flag{4};
    constexpr ValueId next_flag{9};
    graph.request.state_slots.push_back({flag, Width::u1, 2});
    graph.definitions.front().op = StateRead{{flag, {0}}};
    graph.definitions.back().op = StateRead{{flag, {1}}};
    graph.definitions.push_back({next_flag, action, Width::u1, Input{2}, {}});
    graph.effects.push_back({update_flag, action, {}, StateWrite{{flag, {1}}, next_flag}});
    graph.original_order.insert(graph.original_order.begin() + 1, {next_flag, update_flag});
    test_no_demand_fact(graph);
    std::cout << "PASS opposite polarities, different guards, and different versions of one slot\n";
}

void test_illegal_specializations() {
    auto graph = fixture(true);
    const auto base = plan_single_demand(graph);
    const auto specialized = direct_merges(base);

    auto wrong_arm = specialized;
    wrong_arm.blocks.back().merges[0].from_false = increment;
    reject(graph, wrong_arm, "merges must match");
    auto wrong_value = specialized;
    wrong_value.blocks.back().merges[0].from_true = first_fallback;
    reject(graph, wrong_value, "merges must match");
    auto incomplete_pair = specialized;
    incomplete_pair.blocks.back().merges[0].from_true = base.blocks.back().merges[0].from_true;
    reject(graph, incomplete_pair, "merges must match");
    auto missing_input = specialized;
    std::erase(missing_input.blocks.front().steps, Step{second_fallback});
    reject(graph, missing_input, "changes original steps");

    auto& producer = *std::ranges::find(graph.definitions, increment, &Definition::id);
    producer.boundary.complete = false;
    reject(graph, specialized, "unknown boundary readers");
    producer.boundary = {true, {action}};
    reject(graph, specialized, "external boundary reader");
    producer.boundary.readers.clear();

    constexpr EffectId strict_reader{4};
    graph.effects.push_back({strict_reader, action, {}, Output{2, increment}});
    graph.original_order.push_back(strict_reader);
    reject(graph, specialized, "exactly two graph reads");
    std::cout << "PASS wrong arm and source, incomplete pair, missing input, and unclosed readers\n";
}

}  // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 2, "usage: run_plan_specialize_test OUTPUT_DIRECTORY");
        const std::filesystem::path work = argv[1];
        test_specialized_sources(work, false);
        test_specialized_sources(work, true);
        test_ambiguous_guards();
        test_illegal_specializations();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL " << error.what() << '\n';
        return 1;
    }
}
