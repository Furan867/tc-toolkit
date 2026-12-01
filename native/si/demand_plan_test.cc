#include "demand_plan.hh"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string_view>

namespace {

using namespace tc::si;

constexpr Action action{4, Phase::early};
constexpr StateSlotId state{7}, cache{3};
constexpr EffectId save{30}, commit{8}, output{23};
constexpr ValueId other_producer{19}, other_selector{64};
constexpr ValueId second_guard{302}, second_fallback{303}, second_selected{304};
constexpr EffectId second_output{31};

struct FixtureIds {
    ValueId set, input, old, one, producer, inverted, selected;
};

constexpr FixtureIds dense{{0}, {1}, {2}, {3}, {4}, {5}, {6}};
constexpr FixtureIds sparse{{74}, {2}, {18}, {204}, {53}, {126}, {9}};

SemanticGraph fixture(FixtureIds ids, bool when_true, bool reordered) {
    const auto [set, input, old, one, producer, inverted, selected] = ids;
    SemanticGraph graph{
        {{"offline", "demand-test", "manual", 0, 9, std::string(64, 'b')},
         {{4, 81, 200}}, {}, {{state, Width::u8, 0}, {cache, Width::u8, 1}},
         {action}, ActionOrderEvidence::observed_region},
        {{set, action, Width::u1, Input{0}, {}},
         {input, action, Width::u8, Input{1}, {}},
         {old, action, Width::u8, StateRead{{state, {0}}}, {}},
         {one, action, Width::u8, Constant{1}, {}},
         {producer, action, Width::u8, Binary{BitOp::add, old, one}, {true, {}}},
         {selected, action, Width::u8, Select{set, input, producer}, {}}},
        {{save, action, {}, CacheWrite{{cache, {1}}, old}},
         {commit, action, {}, StateWrite{{state, {1}}, selected}},
         {output, action, {}, Output{0, old}}},
        {set, input, old, save, one, producer, selected, commit, output}
    };
    if (when_true) {
        graph.definitions.back().op = Select{inverted, producer, input};
        graph.definitions.push_back({inverted, action, Width::u1, BitNot{set}, {}});
        graph.original_order.insert(graph.original_order.end() - 3, inverted);
    }
    if (reordered) {
        std::ranges::reverse(graph.definitions);
        std::ranges::reverse(graph.effects);
        std::rotate(graph.original_order.begin(), graph.original_order.begin() + 4,
                    graph.original_order.begin() + 5);
    }
    return graph;
}

void require(bool ok, std::string_view message) {
    if (!ok) throw std::runtime_error(std::string(message));
}

Definition& definition(SemanticGraph& graph, ValueId id) {
    const auto it = std::ranges::find(graph.definitions, id, &Definition::id);
    require(it != graph.definitions.end(), "missing fixture definition");
    return *it;
}

ExecutionPlan check_demand(const SemanticGraph& graph, ValueId producer, ValueId selector,
                           bool when_true, std::string_view name) {
    auto plan = plan_single_demand(graph);
    validate_plan(graph, plan);
    require(plan.blocks.size() == 4 && plan.blocks.front().branch.has_value(),
            std::string(name) + ": expected one diamond");
    require(plan.blocks[when_true ? 1 : 2].steps == std::vector<Step>{producer} &&
            plan.blocks[when_true ? 2 : 1].steps.empty(), std::string(name) + ": wrong producer or arm");
    require(plan.blocks.back().merges.size() == 1 && plan.blocks.back().merges.front().result == selector,
            std::string(name) + ": wrong selector");
    std::cout << "PASS " << name << " producer=" << producer.index << " selector=" << selector.index
              << " arm=" << (when_true ? "true" : "false") << '\n';
    return plan;
}

void check_original(const SemanticGraph& graph, std::string_view name) {
    for (int run = 0; run < 2; ++run) {
        const auto plan = plan_single_demand(graph);
        validate_plan(graph, plan);
        require(plan.blocks.size() == 1 && !plan.blocks.front().branch &&
                plan.blocks.front().merges.empty() && plan.blocks.front().steps == graph.original_order,
                std::string(name) + ": expected original order");
    }
    std::cout << "PASS original order for " << name << '\n';
}

void test_readers() {
    const auto graph = fixture(sparse, false, true);

    auto strict = graph;
    strict.definitions.push_back({{301}, action, Width::u8, BitNot{sparse.producer}, {}});
    strict.original_order.push_back(ValueId{301});
    check_original(strict, "additional unconditional definition reader");

    auto effect = graph;
    std::get<Output>(effect.effects.front().op).value = sparse.producer;
    check_original(effect, "effect argument reader");

    auto guard = graph;
    definition(guard, sparse.producer) = {sparse.producer, action, Width::u1, Convert{sparse.old}, {true, {}}};
    definition(guard, sparse.input).width = Width::u1;
    definition(guard, sparse.selected).width = Width::u1;
    guard.effects = {{save, action, {}, CacheWrite{{cache, {1}}, sparse.old}},
                     {commit, action, {}, Output{0, sparse.selected}},
                     {output, action, sparse.producer, Halt{}}};
    check_original(guard, "effect guard reader");

    auto select_guard = guard;
    select_guard.effects.back().guard = sparse.set;
    select_guard.definitions.push_back({{301}, action, Width::u1,
                                       Select{sparse.producer, sparse.set, sparse.selected}, {}});
    select_guard.original_order.push_back(ValueId{301});
    check_original(select_guard, "selector condition reader");

    auto both_arms = graph;
    std::get<Select>(definition(both_arms, sparse.selected).op).when_true = sparse.producer;
    check_original(both_arms, "same producer read by both selector arms");

    auto unknown = graph;
    definition(unknown, sparse.producer).boundary.complete = false;
    check_original(unknown, "unknown boundary readers");

    auto external = graph;
    definition(external, sparse.producer).boundary.readers = {action};
    check_original(external, "known external boundary reader");

    auto outside = graph;
    definition(outside, sparse.producer).boundary.has_out_of_region_readers = true;
    check_original(outside, "known reader outside the region");

    auto read = graph;
    definition(read, sparse.producer).op = StateRead{{state, {0}}};
    check_original(read, "state read with exactly one selection-arm reader");

    auto no_selector = graph;
    definition(no_selector, sparse.selected).op = Convert{sparse.input};
    check_original(no_selector, "graph without a selector");
}

void test_candidate_order() {
    auto graph = fixture(sparse, false, true);
    graph.definitions.insert(graph.definitions.begin(), {
        {other_producer, action, Width::u8, Convert{sparse.old}, {true, {}}},
        {other_selector, action, Width::u8, Select{sparse.set, other_producer, sparse.input}, {}}
    });
    graph.original_order.insert(graph.original_order.end() - 3, {other_producer, other_selector});
    check_demand(graph, sparse.producer, sparse.selected, false, "earliest original producer");
    std::ranges::reverse(graph.definitions);
    check_demand(graph, sparse.producer, sparse.selected, false, "earliest after storage permutation");

    auto reordered = graph;
    std::iter_swap(std::ranges::find(reordered.original_order, Step{sparse.producer}),
                   std::ranges::find(reordered.original_order, Step{other_producer}));
    check_demand(reordered, other_producer, other_selector, true, "earliest after original-order change");

    definition(graph, sparse.producer).op = BitNot{sparse.old};
    check_demand(graph, other_producer, other_selector, true, "skip producer outside validator support");
    definition(graph, other_producer).boundary.complete = false;
    check_original(graph, "all candidates ruled out");
}

void write_region(const std::filesystem::path& path, const std::string& region) {
    std::ofstream out(path, std::ios::binary);
    out << region;
    require(static_cast<bool>(out), "cannot write " + path.string());
}

SemanticGraph shared_fixture(bool first_when_true, bool second_when_true) {
    auto graph = fixture(dense, false, false);
    definition(graph, dense.selected).op = first_when_true
        ? Select{dense.set, dense.producer, dense.input}
        : Select{dense.set, dense.input, dense.producer};
    graph.definitions.insert(graph.definitions.end(), {
        {second_guard, action, Width::u1, Input{2}, {}},
        {second_fallback, action, Width::u8, Input{3}, {}},
        {second_selected, action, Width::u8, second_when_true
            ? Select{second_guard, dense.producer, second_fallback}
            : Select{second_guard, second_fallback, dense.producer}, {}}
    });
    graph.original_order.insert(graph.original_order.begin() + 5, {second_guard, second_fallback});
    graph.original_order.insert(graph.original_order.end() - 2, second_selected);
    std::get<Output>(graph.effects.back().op).value = dense.selected;
    graph.effects.push_back({second_output, action, {}, Output{1, second_selected}});
    graph.original_order.push_back(second_output);
    return graph;
}

void reject_shared(const SemanticGraph& graph, const ExecutionPlan& plan, std::string_view name,
                   std::string_view diagnostic) {
    const auto reject = [&](const auto& run) {
        try {
            run();
        } catch (const RunPlanError& error) {
            require(std::string_view(error.what()).find(diagnostic) != std::string_view::npos,
                    std::string(name) + " wrong diagnostic: " + error.what());
            return;
        }
        throw std::runtime_error("accepted " + std::string(name));
    };
    reject([&] { validate_plan(graph, plan); });
    reject([&] { (void)emit_run(graph, plan); });
    std::cout << "PASS rejected " << name << '\n';
}

void test_shared_negatives() {
    const auto graph = shared_fixture(false, true);
    const auto plan = plan_single_demand(graph);

    auto wrong_guard = plan;
    std::get<SharedDemandGuard>(wrong_guard.blocks.front().branch->condition).terms[0].when_true = true;
    reject_shared(graph, wrong_guard, "wrong demand polarity", "guard must match");
    std::get<SharedDemandGuard>(wrong_guard.blocks.front().branch->condition).terms[0] = {second_guard, false};
    reject_shared(graph, wrong_guard, "wrong demand value", "guard must match");

    auto reordered = plan;
    std::ranges::reverse(reordered.blocks.back().merges);
    reject_shared(graph, reordered, "reordered selector results", "merges must match");
    auto wrong_select = plan;
    std::get<Select>(wrong_select.blocks.back().merges[0].from_true).when_true = second_fallback;
    reject_shared(graph, wrong_select, "changed true select", "merges must match");
    auto wrong_fallback = plan;
    wrong_fallback.blocks.back().merges[1].from_false = dense.producer;
    reject_shared(graph, wrong_fallback, "unavailable false merge source", "merges must match");

    auto eager = plan;
    eager.blocks.front().steps.push_back(dense.producer);
    reject_shared(graph, eager, "producer also evaluated before the branch", "changes original steps");
    auto on_both = plan;
    on_both.blocks[2].steps.push_back(dense.producer);
    reject_shared(graph, on_both, "producer evaluated on both paths", "shared demand path only");
    auto moved_effect = plan;
    std::swap(moved_effect.blocks.back().steps[0], moved_effect.blocks.back().steps[1]);
    reject_shared(graph, moved_effect, "reordered shared join effects", "changes original steps");

    auto strict = graph;
    strict.effects.push_back({{32}, action, {}, Output{2, dense.producer}});
    strict.original_order.push_back(EffectId{32});
    reject_shared(strict, plan, "additional unconditional shared reader", "exactly two graph reads");
    check_original(strict, "additional unconditional shared reader");

    auto third = graph;
    third.definitions.push_back({{305}, action, Width::u8, Select{dense.set, dense.producer, dense.input}, {}});
    third.original_order.push_back(ValueId{305});
    reject_shared(third, plan, "third conditional reader", "exactly two graph reads");
    check_original(third, "third conditional reader");

    auto dependent = graph;
    std::get<Select>(definition(dependent, second_selected).op).when_false = dense.selected;
    reject_shared(dependent, plan, "dependent selectors", "must be independent");
    check_original(dependent, "dependent selectors");

    auto separated = graph;
    std::iter_swap(separated.original_order.end() - 4, separated.original_order.end() - 3);
    reject_shared(separated, plan, "effect between selectors", "must be adjacent");
    check_original(separated, "effect between selectors");

    auto unknown = graph;
    definition(unknown, dense.producer).boundary.complete = false;
    reject_shared(unknown, plan, "unknown shared boundary", "unknown boundary");
    check_original(unknown, "unknown shared boundary");

    auto external = graph;
    definition(external, dense.producer).boundary.readers = {action};
    reject_shared(external, plan, "external shared reader", "external boundary reader");
    check_original(external, "external shared reader");

    auto outside = graph;
    definition(outside, dense.producer).boundary.has_out_of_region_readers = true;
    reject_shared(outside, plan, "shared reader outside the region", "external boundary reader");
    check_original(outside, "shared reader outside the region");

    auto read = graph;
    definition(read, dense.producer).op = StateRead{{state, {0}}};
    reject_shared(read, plan, "shared state read", "supported pure operation");
    check_original(read, "shared state read");
}

void test_shared_demand(const std::filesystem::path& work) {
    for (bool first_when_true : {false, true}) {
        for (bool second_when_true : {false, true}) {
            auto graph = shared_fixture(first_when_true, second_when_true);
            if (first_when_true != second_when_true) std::ranges::reverse(graph.definitions);
            const std::string name = std::string("shared-") + (first_when_true ? 't' : 'f') +
                                     (second_when_true ? 't' : 'f');
            const auto plan = plan_single_demand(graph);
            validate_plan(graph, plan);
            require(plan.blocks.size() == 4 && plan.blocks.back().merges.size() == 2,
                    name + ": expected one diamond with two merges");
            write_region(work / (name + "-original.si"), emit_run(graph, original_plan(graph)));
            write_region(work / (name + "-demand.si"), emit_run(graph, plan));
            std::cout << "PASS " << name << " diamond and two merges\n";
        }
    }
}

}  // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 2, "usage: demand_plan_test OUTPUT_DIRECTORY");
        const std::filesystem::path work = argv[1];
        for (const bool when_true : {false, true}) {
            for (const bool reordered : {false, true}) {
                const FixtureIds ids = reordered ? sparse : dense;
                const auto graph = fixture(ids, when_true, reordered);
                const std::string name = (when_true ? "true-" : "false-") +
                                         std::string(reordered ? "sparse" : "dense");
                const auto plan = check_demand(graph, ids.producer, ids.selected, when_true, name);
                write_region(work / (name + "-original.si"), emit_run(graph, original_plan(graph)));
                write_region(work / (name + "-demand.si"), emit_run(graph, plan));
            }
        }
        test_readers();
        test_candidate_order();
        test_shared_demand(work);
        test_shared_negatives();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL " << error.what() << '\n';
        return 1;
    }
}
