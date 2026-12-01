#include "run_plan.hh"

#include <algorithm>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <tuple>
#include <utility>

namespace tc::si {
namespace {

template <typename... Fs>
struct Visit : Fs... { using Fs::operator()...; };

void check(bool condition, const char* diagnostic) {
    if (!condition) throw RunPlanError(diagnostic);
}

const char* si_type(Width width) {
    switch (width) {
    case Width::u1: return "U1";
    case Width::u8: return "U8";
    }
    throw RunPlanError("unsupported value width");
}

const char* si_binary(BitOp op) {
    switch (op) {
    case BitOp::add: return "+";
    case BitOp::bit_and: return "&";
    case BitOp::bit_or: return "|";
    case BitOp::bit_xor: return "^";
    }
    throw RunPlanError("unsupported bit operation");
}

const char* si_relation(UnsignedRelation relation) {
    switch (relation) {
    case UnsignedRelation::greater: return ">";
    case UnsignedRelation::greater_equal: return ">=";
    }
    throw RunPlanError("unsupported unsigned relation");
}

struct InputBinding { Width width; const char* field; };

InputBinding level_input_binding(LevelInputField field) {
    switch (field) {
    case LevelInputField::set: return {Width::u1, "level_input.set"};
    case LevelInputField::value: return {Width::u8, "level_input.value"};
    }
    throw RunPlanError("unsupported level input field");
}

bool valid_phase(Phase phase) {
    return phase == Phase::early || phase == Phase::late;
}

enum class ReadKind { strict, when_true, when_false };

struct Reader {
    Step consumer;
    ReadKind kind;
};

struct CheckedGraph {
    std::map<ValueId, const Definition*> values;
    std::map<EffectId, const Effect*> effects;
    std::map<StateSlotId, const StateSlot*> slots;
    std::map<ValueId, std::vector<Reader>> readers;

    explicit CheckedGraph(const SemanticGraph& graph) {
        const auto& request = graph.request;
        const auto& identity = request.identity;
        check(!identity.build.empty() && !identity.board.empty() && !identity.session.empty() &&
              !identity.source_sha256.empty(), "incomplete request identity");
        check(request.action_order_evidence == ActionOrderEvidence::observed_region ||
              request.action_order_evidence == ActionOrderEvidence::captured_index_array,
              "unsupported action order evidence");

        std::set<std::uint32_t> records;
        for (const auto& record : request.records) {
            check(records.insert(record.index).second, "duplicate request record");
        }
        std::set<std::tuple<std::uint32_t, PortDirection, std::uint32_t>> pins;
        for (const auto& port : request.ports) {
            check(records.contains(port.record_index), "port references unknown record");
            check(port.direction == PortDirection::input || port.direction == PortDirection::output,
                  "unsupported port direction");
            check(pins.emplace(port.record_index, port.direction, port.pin).second,
                  "duplicate request port");
        }
        std::map<Action, std::size_t> actions;
        for (const Action& action : request.actions) {
            check(records.contains(action.record_index) && valid_phase(action.phase),
                  "unknown ordered action origin");
            check(actions.emplace(action, actions.size()).second, "duplicate ordered action");
        }

        std::set<std::uint64_t> offsets;
        std::map<StateSlotId, StateVersion> versions;
        for (const auto& slot : request.state_slots) {
            (void)si_type(slot.width);
            check(slots.emplace(slot.id, &slot).second, "duplicate state slot id");
            check(offsets.insert(slot.byte_offset).second, "aliasing state slot offsets");
            versions.emplace(slot.id, StateVersion{0});
        }
        for (const auto& def : graph.definitions) {
            (void)si_type(def.width);
            check(values.emplace(def.id, &def).second, "duplicate value id");
            for (const Action& reader : def.boundary.readers) {
                check(records.contains(reader.record_index) && valid_phase(reader.phase),
                      "unknown external reader origin");
            }
        }
        for (const auto& effect : graph.effects) {
            check(effects.emplace(effect.id, &effect).second, "duplicate effect id");
        }

        std::set<Step> seen;
        std::size_t last_action = 0;
        for (const Step& step : graph.original_order) {
            check(!seen.contains(step), "duplicate graph step");
            const auto read = [&](ValueId id, std::optional<Width> expected = {},
                                  ReadKind kind = ReadKind::strict) {
                check(seen.contains(Step{id}), "graph operand is not defined before its read");
                check(!expected || values.at(id)->width == *expected, "graph operand width mismatch");
                readers[id].push_back({step, kind});
            };
            const auto enter = [&](const Action& origin) {
                const auto it = actions.find(origin);
                check(it != actions.end() && it->second >= last_action, "step action origin out of order");
                last_action = it->second;
            };
            std::visit(Visit{
                [&](ValueId id) {
                    const auto def = values.find(id);
                    check(def != values.end(), "graph references unknown value");
                    const Definition& definition = *def->second;
                    enter(definition.origin);
                    const Width width = definition.width;
                    std::visit(Visit{
                        [&](const Constant& constant) {
                            check(width != Width::u1 || constant.value <= 1, "U1 constant out of range");
                        },
                        [](const Input&) {},
                        [&](const LevelInput& input) {
                            check(width == level_input_binding(input.field).width, "level input width mismatch");
                        },
                        [&](const Convert& convert) { read(convert.operand); },
                        [&](const ExtractBit& extract) {
                            check(width == Width::u1 && extract.bit < 8, "invalid bit extraction");
                            read(extract.operand, Width::u8);
                        },
                        [&](const BitNot& invert) { read(invert.operand, width); },
                        [&](const UnsignedCompare& compare) {
                            check(width == Width::u1, "comparison result must be U1");
                            (void)si_relation(compare.relation);
                            read(compare.lhs);
                            read(compare.rhs, values.at(compare.lhs)->width);
                        },
                        [&](const PackByte& pack) {
                            check(width == Width::u8, "byte pack result must be U8");
                            for (ValueId bit : pack.bits) read(bit, Width::u1);
                        },
                        [&](const Binary& binary) {
                            (void)si_binary(binary.op);
                            read(binary.lhs, width);
                            read(binary.rhs, width);
                        },
                        [&](const StateRead& load) {
                            const auto slot = slots.find(load.source.slot);
                            check(slot != slots.end() && slot->second->width == width,
                                  "state read slot or width mismatch");
                            check(versions.at(load.source.slot) == load.source.version,
                                  "state read version does not match the current slot version");
                        },
                        [&](const Select& select) {
                            read(select.condition, Width::u1);
                            read(select.when_true, width, ReadKind::when_true);
                            read(select.when_false, width, ReadKind::when_false);
                        }
                    }, definition.op);
                },
                [&](EffectId id) {
                    const auto effect = effects.find(id);
                    check(effect != effects.end(), "graph references unknown effect");
                    enter(effect->second->origin);
                    if (effect->second->guard) read(*effect->second->guard, Width::u1);
                    const auto write = [&](const SlotVersion& result, ValueId value) {
                        auto current = versions.find(result.slot);
                        check(current != versions.end(), "write to unknown state slot");
                        check(current->second.index < std::numeric_limits<std::uint32_t>::max() &&
                              current->second.index + 1 == result.version.index,
                              "state write must produce the next slot version");
                        read(value, slots.at(result.slot)->width);
                        current->second = result.version;
                    };
                    std::visit(Visit{
                        [&](const CacheWrite& cache) { write(cache.result, cache.value); },
                        [&](const StateWrite& state) { write(state.result, state.value); },
                        [&](const Output& output) { read(output.value); },
                        [&](const ReplayWrite& replay) { read(replay.value); },
                        [&](const LevelOutput& output) {
                            read(output.value, Width::u8);
                            read(output.high_z, Width::u1);
                        },
                        [&](const Halt&) {
                            check(effect->second->guard.has_value(), "halt requires a diagnostic guard");
                        }
                    }, effect->second->op);
                }
            }, step);
            seen.insert(step);
        }
        check(seen.size() == values.size() + effects.size(), "graph does not order every definition and effect");
    }
};

bool is_movable(const ValueOp& op) {
    return std::holds_alternative<Constant>(op) || std::holds_alternative<Convert>(op) ||
           std::holds_alternative<Binary>(op) || std::holds_alternative<PackByte>(op);
}

struct PlanBlocks {
    const Block* entry;
    const Block* when_true = nullptr;
    const Block* when_false = nullptr;
    const Block* join = nullptr;
};

PlanBlocks check_plan(const SemanticGraph& graph, const CheckedGraph& checked,
                      const ExecutionPlan& plan) {
    check(plan.request == graph.request.identity, "plan request identity does not match the graph");
    check(plan.blocks.size() == 1 || plan.blocks.size() == 4, "unsupported plan block count");
    std::map<BlockId, const Block*> blocks;
    for (const Block& block : plan.blocks) {
        check(blocks.emplace(block.id, &block).second, "duplicate plan block id");
    }
    const auto get_block = [&](BlockId id) {
        const auto it = blocks.find(id);
        check(it != blocks.end(), "plan references unknown block");
        return it->second;
    };
    const Block& entry = *get_block(plan.entry);
    check(entry.merges.empty(), "plan entry cannot have merges");
    if (!entry.branch) {
        check(blocks.size() == 1 && entry.steps == graph.original_order,
              "plan changes original steps or contains unreachable blocks");
        return {&entry};
    }

    const Branch& branch = *entry.branch;
    check(blocks.size() == 4 &&
          std::set<BlockId>{entry.id, branch.when_true, branch.when_false, branch.join}.size() == 4,
          "unsupported plan shape: expected one diamond");
    const Block& on_true = *get_block(branch.when_true);
    const Block& on_false = *get_block(branch.when_false);
    const Block& join = *get_block(branch.join);
    check(!on_true.branch && !on_false.branch && !join.branch &&
          on_true.merges.empty() && on_false.merges.empty() && join.merges.size() == 1,
          "unsupported plan shape: expected one join merge");
    const Merge& merge = join.merges.front();
    const auto result = checked.values.find(merge.result);
    check(result != checked.values.end(), "merge names an unknown result");
    const auto* select = std::get_if<Select>(&result->second->op);
    check(select != nullptr, "merge result must replace a graph selector");
    check(branch.condition == select->condition, "branch condition must match the graph selector");
    check(merge.from_true == select->when_true && merge.from_false == select->when_false,
          "merge sources must match their graph selector arms");

    const bool moves_true = !on_true.steps.empty();
    const Block& moved_arm = moves_true ? on_true : on_false;
    const Block& unchanged_arm = moves_true ? on_false : on_true;
    const ValueId producer = moves_true ? merge.from_true : merge.from_false;
    check(unchanged_arm.steps.empty() && moved_arm.steps == std::vector<Step>{producer},
          "expected exactly one branch-local producer on its original selector arm");
    const Definition& moved = *checked.values.at(producer);
    check(is_movable(moved.op), "branch-local producer is not a supported pure operation");
    check(moved.boundary.complete, "branch-local producer has unknown boundary readers");
    check(moved.boundary.readers.empty(), "branch-local producer has an external boundary reader");
    const auto& readers = checked.readers.at(producer);
    const auto arm = moves_true ? ReadKind::when_true : ReadKind::when_false;
    check(readers.size() == 1 && readers.front().consumer == Step{merge.result} &&
          readers.front().kind == arm, "branch-local producer has an additional graph reader");

    // Keep every other step in place. At the selector, all of its original inputs except
    // the moved value still dominate the branch, including the moved operation's operands.
    auto split = std::ranges::find(graph.original_order, Step{merge.result});
    std::vector<Step> prefix;
    for (auto it = graph.original_order.begin(); it != split; ++it) {
        if (*it != Step{producer}) prefix.push_back(*it);
    }
    check(entry.steps == prefix &&
          std::equal(join.steps.begin(), join.steps.end(), split + 1, graph.original_order.end()),
          "plan changes original steps outside the producer and selector");
    return {&entry, &on_true, &on_false, &join};
}

std::string local(ValueId id) {
    return "runv" + std::to_string(id.index);
}

std::string address(const char* base, std::uint64_t offset) {
    return std::string(base) + " + " + std::to_string(offset);
}

std::string typed(Width width, const std::string& expression) {
    return std::string(si_type(width)) + " (" + expression + ')';
}

std::string load(Width width, const std::string& location) {
    return "load(<" + std::string(si_type(width)) + ">, " + location + ')';
}

std::string truth(ValueId id) {
    return local(id) + " != 0";
}

class Emitter {
public:
    explicit Emitter(const CheckedGraph& graph) : graph_(graph) {}

    std::string run(const PlanBlocks& blocks) {
        steps(blocks.entry->steps, "");
        if (blocks.join) {
            const auto& merge = blocks.join->merges.front();
            // SI requires an initializer. Both incoming paths overwrite it before the join can read it.
            out_ << "var " << local(merge.result) << " = "
                 << si_type(graph_.values.at(merge.result)->width) << " 0\n";
            out_ << "if " << truth(blocks.entry->branch->condition) << " {\n";
            steps(blocks.when_true->steps, "    ");
            out_ << "    " << local(merge.result) << " = " << local(merge.from_true) << "\n} else {\n";
            steps(blocks.when_false->steps, "    ");
            out_ << "    " << local(merge.result) << " = " << local(merge.from_false) << "\n}\n";
            steps(blocks.join->steps, "");
        }
        return std::move(out_).str();
    }

private:
    std::string state_address(StateSlotId id) const {
        return address("#SIMULATION_STATE", graph_.slots.at(id)->byte_offset);
    }

    std::string expression(const Definition& def) const {
        return std::visit(Visit{
            [&](const Constant& op) { return typed(def.width, std::to_string(op.value)); },
            [&](const Input& op) { return load(def.width, address("#RUN_INPUT", op.index)); },
            [&](const LevelInput& op) { return typed(def.width, level_input_binding(op.field).field); },
            [&](const Convert& op) { return typed(def.width, local(op.operand)); },
            [&](const ExtractBit& op) {
                return typed(def.width, "(" + local(op.operand) + " >> " + std::to_string(op.bit) + ") & 1");
            },
            [&](const BitNot& op) { return typed(def.width, "~" + local(op.operand)); },
            [&](const UnsignedCompare& op) {
                return typed(def.width, local(op.lhs) + ' ' + si_relation(op.relation) + ' ' + local(op.rhs));
            },
            [&](const PackByte& op) {
                std::string terms;
                for (std::size_t i = 0; i < op.bits.size(); ++i) {
                    if (i != 0) terms += " | ";
                    terms += '(' + typed(Width::u8, local(op.bits[i])) + " << " + std::to_string(i) + ')';
                }
                return typed(def.width, terms);
            },
            [&](const Binary& op) {
                return typed(def.width, local(op.lhs) + ' ' + si_binary(op.op) + ' ' + local(op.rhs));
            },
            [&](const StateRead& op) { return load(def.width, state_address(op.source.slot)); },
            [&](const Select& op) {
                return typed(def.width, truth(op.condition) + " ? " + local(op.when_true) + " : " +
                             local(op.when_false));
            }
        }, def.op);
    }

    void steps(const std::vector<Step>& sequence, const std::string& indent) {
        for (const Step& step : sequence) {
            std::visit(Visit{
                [&](ValueId id) {
                    out_ << indent << "let " << local(id) << " = " << expression(*graph_.values.at(id)) << '\n';
                },
                [&](EffectId id) {
                    const Effect& effect = *graph_.effects.at(id);
                    std::string effect_indent = indent;
                    if (effect.guard) {
                        out_ << indent << "if " << truth(*effect.guard) << " {\n";
                        effect_indent += "    ";
                    }
                    const auto store = [&](const std::string& addr, ValueId value) {
                        out_ << effect_indent << "store(" << addr << ", " << local(value) << ")\n";
                    };
                    std::visit(Visit{
                        [&](const CacheWrite& op) { store(state_address(op.result.slot), op.value); },
                        [&](const StateWrite& op) { store(state_address(op.result.slot), op.value); },
                        [&](const Output& op) { store(address("#RUN_OUTPUT", op.index), op.value); },
                        [&](const ReplayWrite& op) {
                            out_ << effect_indent << "input_replay[" << op.index << "] = U64 "
                                 << local(op.value) << '\n';
                        },
                        [&](const LevelOutput& op) {
                            out_ << effect_indent << "level_output.output = " << local(op.value) << '\n';
                            out_ << effect_indent << "level_output.output_is_z = " << truth(op.high_z) << '\n';
                        },
                        [&](const Halt&) { out_ << effect_indent << "halt()\n"; }
                    }, effect.op);
                    if (effect.guard) out_ << indent << "}\n";
                }
            }, step);
        }
    }

    const CheckedGraph& graph_;
    std::ostringstream out_;
};

}  // namespace

void validate_graph(const SemanticGraph& graph) {
    (void)CheckedGraph(graph);
}

ExecutionPlan original_plan(const SemanticGraph& graph) {
    validate_graph(graph);
    return {graph.request.identity, {0}, {{{0}, {}, graph.original_order, {}}}};
}

void validate_plan(const SemanticGraph& graph, const ExecutionPlan& plan) {
    (void)check_plan(graph, CheckedGraph(graph), plan);
}

std::string emit_run(const SemanticGraph& graph, const ExecutionPlan& plan) {
    const CheckedGraph checked(graph);
    return Emitter(checked).run(check_plan(graph, checked, plan));
}

}  // namespace tc::si
