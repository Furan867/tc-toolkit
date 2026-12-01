#include "demand_plan.hh"

#include <algorithm>
#include <map>

namespace tc::si {
namespace {

template <typename... Fs>
struct Visit : Fs... { using Fs::operator()...; };

struct SelectArmRead {
    ValueId result;
    Select select;
    bool when_true;
};

std::map<ValueId, std::optional<SelectArmRead>> collect_single_arm_readers(const SemanticGraph& graph) {
    std::map<ValueId, std::optional<SelectArmRead>> readers;
    const auto read = [&](ValueId id, std::optional<SelectArmRead> arm) {
        const auto [it, inserted] = readers.try_emplace(id, arm);
        // Repeated references are distinct reads, even when both arms of one selector name the same value.
        if (!inserted) it->second.reset();
    };
    const auto strict = [&](ValueId id) { read(id, std::nullopt); };
    for (const Definition& definition : graph.definitions) {
        std::visit(Visit{
            [](const Constant&) {},
            [](const Input&) {},
            [](const LevelInput&) {},
            [&](const Convert& op) { strict(op.operand); },
            [&](const ExtractBit& op) { strict(op.operand); },
            [&](const BitNot& op) { strict(op.operand); },
            [&](const UnsignedCompare& op) { strict(op.lhs); strict(op.rhs); },
            [&](const PackByte& op) { for (ValueId bit : op.bits) strict(bit); },
            [&](const Binary& op) { strict(op.lhs); strict(op.rhs); },
            [](const StateRead&) {},
            [&](const Select& op) {
                strict(op.condition);
                read(op.when_true, SelectArmRead{definition.id, op, true});
                read(op.when_false, SelectArmRead{definition.id, op, false});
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
            [&](const LevelOutput& op) { strict(op.value); strict(op.high_z); },
            [](const Halt&) {}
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

}  // namespace

ExecutionPlan plan_single_demand(const SemanticGraph& graph) {
    auto original = original_plan(graph);
    auto readers = collect_single_arm_readers(graph);
    for (const Definition& definition : graph.definitions) {
        if (!definition.boundary.complete || !definition.boundary.readers.empty() ||
            std::holds_alternative<StateRead>(definition.op) ||
            std::holds_alternative<Input>(definition.op) ||
            std::holds_alternative<LevelInput>(definition.op)) {
            readers.erase(definition.id);
        }
    }
    for (const Step& step : graph.original_order) {
        const auto* producer = std::get_if<ValueId>(&step);
        if (!producer) continue;
        const auto it = readers.find(*producer);
        if (it == readers.end() || !it->second) continue;
        auto candidate = move_to_arm(graph, *producer, *it->second);
        try {
            validate_plan(graph, candidate);
        } catch (const RunPlanError&) {
            // Supported producer operations are defined by the shared validator.
            continue;
        }
        return candidate;
    }
    return original;
}

}  // namespace tc::si
