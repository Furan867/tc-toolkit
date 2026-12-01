#include "demand_plan.hh"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <utility>

namespace tc::si {
namespace {

template <typename... Fs>
struct Visit : Fs... { using Fs::operator()...; };

struct SelectArmRead {
    ValueId result;
    Select select;
    bool when_true;
};

struct ProducerReads {
    std::vector<SelectArmRead> arms;
    bool strict = false;
};

std::map<ValueId, ProducerReads> collect_reads(const SemanticGraph& graph) {
    std::map<ValueId, ProducerReads> readers;
    const auto strict = [&](ValueId id) { readers[id].strict = true; };
    for (const Definition& definition : graph.definitions) {
        std::visit(Visit{
            [](const Constant&) {},
            [](const Input&) {},
            [](const ExternalInput&) {},
            [](const LevelInput&) {},
            [&](const Convert& op) { strict(op.operand); },
            [&](const ExtractBits& op) { strict(op.operand); },
            [&](const ConstantShift& op) { strict(op.operand); },
            [&](const BitNot& op) { strict(op.operand); },
            [&](const UnsignedCompare& op) { strict(op.lhs); strict(op.rhs); },
            [&](const SignedLess32& op) { strict(op.lhs); strict(op.rhs); },
            [&](const WordShift& op) { strict(op.word); strict(op.count); },
            [&](const Concatenate& op) { for (ValueId part : op.low_to_high) strict(part); },
            [&](const Binary& op) { strict(op.lhs); strict(op.rhs); },
            [&](const UnsignedDivMod& op) { strict(op.dividend); strict(op.divisor); },
            [&](const UnsignedNegate& op) { strict(op.operand); },
            [](const StateRead&) {},
            [&](const RamOffset& op) { strict(op.address); },
            [&](const RamLoad& op) { strict(op.offset); },
            [](const DeviceResult&) {},
            [&](const Select& op) {
                strict(op.condition);
                readers[op.when_true].arms.push_back({definition.id, op, true});
                readers[op.when_false].arms.push_back({definition.id, op, false});
            }
        }, definition.op);
    }
    for (const Effect& effect : graph.effects) {
        if (effect.guard) strict(*effect.guard);
        std::visit(Visit{
            [&](const CacheWrite& op) { strict(op.value); },
            [&](const StateWrite& op) { strict(op.value); },
            [&](const Output& op) { strict(op.value); },
            [&](const ReplayWrite& op) { strict(op.value); },
            [&](const RamOffsetReplay& op) { strict(op.offset); },
            [&](const RamCommit& op) { strict(op.offset); strict(op.value); },
            [&](const LevelOutput& op) { strict(op.value); strict(op.high_z); },
            [](const Halt&) {},
            [](const DiagnosticHalt&) {},
            [](const TimeAdvance&) {},
            [&](const KeyboardRead& op) { strict(op.enable); },
            [&](const ScreenWrite& op) { strict(op.row); strict(op.pixels); }
        }, effect.op);
    }
    return readers;
}

ExecutionPlan move_to_arm(const SemanticGraph& graph, ValueId producer, const SelectArmRead& arm) {
    constexpr BlockId entry{0}, on_true{1}, on_false{2}, join{3};
    const auto split = std::ranges::find(graph.original_order, Step{arm.result});
    ExecutionPlan plan{graph.request.identity, entry, {
        {entry, {}, {graph.original_order.begin(), split},
         Branch{arm.select.condition, on_true, on_false, join}},
        {on_true, {}, {}, {}},
        {on_false, {}, {}, {}},
        {join, {{arm.result, arm.select.when_true, arm.select.when_false}},
         {split + 1, graph.original_order.end()}, {}}
    }};
    std::erase(plan.blocks[0].steps, Step{producer});
    plan.blocks[arm.when_true ? 1 : 2].steps.push_back(producer);
    return plan;
}

ExecutionPlan move_to_shared_region(const SemanticGraph& graph, ValueId producer,
                                    const std::vector<SelectArmRead>& readers) {
    constexpr BlockId entry{0}, on_true{1}, on_false{2}, join{3};
    const SelectArmRead* first = &readers[0];
    const SelectArmRead* second = &readers[1];
    auto split = std::ranges::find(graph.original_order, Step{first->result});
    auto last = std::ranges::find(graph.original_order, Step{second->result});
    if (last < split) {
        std::swap(first, second);
        std::swap(split, last);
    }
    const SharedDemandGuard guard{{DemandTerm{first->select.condition, first->when_true},
                                   DemandTerm{second->select.condition, second->when_true}}};
    const auto merge = [](const SelectArmRead& arm) -> Merge {
        return {arm.result, arm.select, arm.when_true ? arm.select.when_false : arm.select.when_true};
    };
    ExecutionPlan plan{graph.request.identity, entry, {
        {entry, {}, {graph.original_order.begin(), split}, Branch{guard, on_true, on_false, join}},
        {on_true, {}, {producer}, {}},
        {on_false, {}, {}, {}},
        {join, {merge(*first), merge(*second)}, {last + 1, graph.original_order.end()}, {}}
    }};
    std::erase(plan.blocks.front().steps, Step{producer});
    return plan;
}

template <typename Accept>
void visit_demand_candidates(const SemanticGraph& graph, std::size_t nomination_budget, Accept accept) {
    if (nomination_budget == 0) return;
    auto readers = collect_reads(graph);
    for (const Definition& definition : graph.definitions) {
        if (!definition.boundary.closed() || std::holds_alternative<StateRead>(definition.op) ||
            std::holds_alternative<Input>(definition.op) ||
            std::holds_alternative<LevelInput>(definition.op)) {
            readers.erase(definition.id);
        }
    }
    for (const Step& step : graph.original_order) {
        if (nomination_budget == 0) break;
        const auto* producer = std::get_if<ValueId>(&step);
        if (!producer) continue;
        const auto it = readers.find(*producer);
        if (it == readers.end() || it->second.strict) continue;
        const auto& arms = it->second.arms;
        if (arms.empty() || arms.size() > 2) continue;
        --nomination_budget;
        auto candidate = arms.size() == 1 ? move_to_arm(graph, *producer, arms.front())
                                         : move_to_shared_region(graph, *producer, arms);
        try {
            validate_plan(graph, candidate);
        } catch (const RunPlanError&) {
            // Supported producer operations are defined by the shared validator.
            continue;
        }
        if (accept(std::move(candidate))) break;
    }
}

bool valid_cost(const std::optional<DemandPlanCost>& cost) {
    return cost && 0 <= cost->lower && cost->lower <= cost->upper && std::isfinite(cost->upper);
}

}  // namespace

ExecutionPlan plan_single_demand(const SemanticGraph& graph) {
    auto plan = original_plan(graph);
    visit_demand_candidates(graph, std::numeric_limits<std::size_t>::max(), [&](ExecutionPlan candidate) {
        plan = std::move(candidate);
        return true;
    });
    return plan;
}

ExecutionPlan search_demand_plan(const SemanticGraph& graph, std::size_t nomination_budget,
                                 const DemandPlanCostModel& cost) {
    auto original = original_plan(graph);
    if (!cost) return original;
    const auto baseline = cost(graph, original);
    if (!valid_cost(baseline)) return original;

    ExecutionPlan best;
    double best_upper = baseline->lower;
    bool unique_best = false;
    visit_demand_candidates(graph, nomination_budget, [&](ExecutionPlan candidate) {
        const auto estimate = cost(graph, candidate);
        if (valid_cost(estimate) && estimate->upper < baseline->lower) {
            if (estimate->upper < best_upper) {
                best_upper = estimate->upper;
                best = std::move(candidate);
                unique_best = true;
            } else if (estimate->upper == best_upper) {
                unique_best = false;
            }
        }
        return false;
    });
    if (unique_best) return best;
    return original;
}

}  // namespace tc::si
