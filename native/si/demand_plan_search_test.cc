#include "demand_plan.hh"

#include <algorithm>
#include <iostream>
#include <limits>
#include <map>

namespace {
using namespace tc::si;

constexpr Action action{0, Phase::early};
constexpr ValueId p{0}, q{1}, x{2}, y{3}, single{90}, shared{10};
constexpr ValueId a{5}, b{6}, c{7};
constexpr EffectId out_a{0}, out_b{1}, out_c{2};

SemanticGraph fixture() {
    constexpr BoundaryReaders closed{true, {}};
    return {
        {{"offline", "demand-search", "fixture", 0, 0, "fixture-source"},
         {{0, 0, 1}}, {}, {}, {action}, ActionOrderEvidence::observed_region},
        {{p, action, Width::u1, Input{0}, {}},
         {q, action, Width::u1, Input{1}, {}},
         {x, action, Width::u8, Input{2}, {}},
         {y, action, Width::u8, Input{3}, {}},
         {single, action, Width::u8, Binary{BitOp::add, x, y}, closed},
         {shared, action, Width::u8, Binary{BitOp::bit_xor, x, y}, closed},
         {a, action, Width::u8, Select{p, x, single}, {}},
         {b, action, Width::u8, Select{p, shared, x}, {}},
         {c, action, Width::u8, Select{q, y, shared}, {}}},
        {{out_a, action, {}, Output{0, a}},
         {out_b, action, {}, Output{1, b}},
         {out_c, action, {}, Output{2, c}}},
        {p, q, x, y, single, shared, a, b, c, out_a, out_b, out_c}};
}

void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

Definition& definition(SemanticGraph& graph, ValueId id) {
    const auto it = std::ranges::find(graph.definitions, id, &Definition::id);
    require(it != graph.definitions.end(), "missing fixture definition");
    return *it;
}

using Choice = std::optional<ValueId>;

Choice choice(const ExecutionPlan& plan) {
    if (plan.blocks.size() == 1) return {};
    require(plan.blocks.size() == 4, "expected the supported diamond");
    const auto& true_steps = plan.blocks[1].steps;
    const auto& false_steps = plan.blocks[2].steps;
    require(true_steps.size() + false_steps.size() == 1, "expected exactly one moved value");
    return std::get<ValueId>((true_steps.empty() ? false_steps : true_steps).front());
}

// Synthetic per-tick cost bounds, independent of the emitter and the search implementation.
struct Profile {
    std::map<Choice, DemandPlanCost> bounds{{{}, {10, 11}}, {single, {8, 9}}, {shared, {5, 6}}};
    std::vector<Choice> scored;

    std::optional<DemandPlanCost> operator()(const SemanticGraph& graph, const ExecutionPlan& plan) {
        validate_plan(graph, plan);
        const auto key = choice(plan);
        scored.push_back(key);
        const auto it = bounds.find(key);
        if (it == bounds.end()) return {};
        return it->second;
    }
};

ExecutionPlan check(const SemanticGraph& graph, std::size_t budget, Profile& profile,
                    Choice expected, const std::vector<Choice>& scored, const char* name) {
    profile.scored.clear();
    auto plan = search_demand_plan(graph, budget, std::ref(profile));
    validate_plan(graph, plan);
    require(choice(plan) == expected, name);
    require(profile.scored == scored, "unexpected sequence of validated cost evaluations");
    if (!expected) require(plan.blocks.front().steps == graph.original_order, "changed original order");
    std::cout << "PASS " << name << '\n';
    return plan;
}

void test_cost_and_budget() {
    auto graph = fixture();
    Profile profile;
    check(graph, 0, profile, {}, {Choice{}}, "zero budget scores only the original");
    check(graph, 1, profile, single, {{}, single}, "one nomination chooses the single-reader plan");
    const auto best = check(graph, 2, profile, shared, {{}, single, shared}, "second legal plan wins");
    require(best.blocks.back().merges.size() == 2, "shared reader was not merged");
    require(choice(plan_single_demand(graph)) == single, "legacy choice changed");
    std::ranges::reverse(graph.definitions);
    std::ranges::reverse(graph.effects);
    const auto repeated = check(graph, 2, profile, shared, {{}, single, shared}, "storage permutation");
    require(emit_run(graph, best) == emit_run(graph, repeated), "search emission is nondeterministic");

    profile.bounds[single] = {3, 4};
    check(graph, 2, profile, single, {{}, single, shared}, "lower first cost survives the later evaluation");
    profile.bounds[single] = {11, 11};
    profile.bounds[shared] = {12, 12};
    check(graph, 2, profile, {}, {{}, single, shared}, "original wins on lower cost");
    profile.bounds[single] = {10, 10};
    profile.bounds[shared] = {9, 10.5};
    check(graph, 2, profile, {}, {{}, single, shared}, "baseline tie and overlapping bounds");
    profile.bounds[single] = {5, 6};
    profile.bounds[shared] = {5, 6};
    check(graph, 2, profile, {}, {{}, single, shared}, "best alternative costs tied");

    profile.bounds.erase(single);
    check(graph, 2, profile, shared, {{}, single, shared}, "missing first candidate cost");
    profile.bounds.erase(shared);
    check(graph, 2, profile, {}, {{}, single, shared}, "all candidate costs missing");
    profile.bounds.erase(Choice{});
    profile.bounds[shared] = {5, 6};
    check(graph, 2, profile, {}, {Choice{}}, "missing original cost");
    profile.bounds = {{Choice{}, {10, 10}}, {single, {8, 7}},
                      {shared, {0, std::numeric_limits<double>::infinity()}}};
    check(graph, 2, profile, {}, {{}, single, shared}, "invalid bounds are not evidence");
}

void test_rejections() {
    const auto graph = fixture();
    Profile profile;
    auto effect_reader = graph;
    std::get<Output>(effect_reader.effects.front().op).value = single;
    check(effect_reader, 2, profile, shared, {{}, shared}, "reject producer read by effect");
    auto unclosed = effect_reader;
    definition(unclosed, shared).boundary.complete = false;
    check(unclosed, 2, profile, {}, {Choice{}}, "reject incomplete readers");
    definition(unclosed, shared).boundary = {true, {action}};
    check(unclosed, 2, profile, {}, {Choice{}}, "reject external reader");

    auto effect_between = graph;
    std::iter_swap(std::ranges::find(effect_between.original_order, Step{c}),
                   std::ranges::find(effect_between.original_order, Step{out_a}));
    check(effect_between, 2, profile, single, {{}, single}, "validator rejects effect between shared selectors");

    auto invalid_first = graph;
    definition(invalid_first, single).op = BitNot{x};
    check(invalid_first, 1, profile, {}, {Choice{}}, "invalid nomination consumes its budget slot");
    check(invalid_first, 2, profile, shared, {{}, shared}, "validator rejection does not stop search");
}
}  // namespace

int main() {
    try {
        test_cost_and_budget();
        test_rejections();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL " << error.what() << '\n';
        return 1;
    }
}
