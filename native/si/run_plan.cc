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

std::string si_type(Width width) {
    return "U" + std::to_string(static_cast<std::uint32_t>(width));
}

std::uint32_t storage_bytes(Width width) {
    switch (width) {
    case Width::u1:
    case Width::u8: return 1;
    case Width::u32: return 4;
    case Width::u64: return 8;
    default: throw RunPlanError("unsupported run storage width");
    }
}

struct CheckedIoRanges {
    void add(std::uint32_t offset, Width width) {
        const auto size = storage_bytes(width);
        check(offset <= std::numeric_limits<std::uint32_t>::max() - (size - 1),
              "run IO range exceeds byte index space");
        const auto range = std::pair{offset, size};
        for (std::uint32_t byte = 0; byte < size; ++byte) {
            const auto [existing, inserted] = bytes.emplace(offset + byte, range);
            check(inserted || existing->second == range, "partially overlapping run IO ranges");
        }
    }

    std::map<std::uint32_t, std::pair<std::uint32_t, std::uint32_t>> bytes;
};

const char* si_divmod(DivModOp op) {
    switch (op) {
    case DivModOp::quotient: return "/";
    case DivModOp::remainder: return "%";
    }
    throw RunPlanError("unsupported unsigned div/mod operation");
}

const char* si_shift(ShiftDirection direction) {
    switch (direction) {
    case ShiftDirection::left: return "<<";
    case ShiftDirection::right: return ">>";
    }
    throw RunPlanError("unsupported shift direction");
}

const char* si_binary(BitOp op) {
    switch (op) {
    case BitOp::add: return "+";
    case BitOp::multiply: return "*";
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
    case UnsignedRelation::equal: return "==";
    case UnsignedRelation::less: return "<";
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

struct DeviceFieldBinding { Width width; bool keyboard; const char* suffix; };

DeviceFieldBinding device_field_binding(DeviceField field) {
    switch (field) {
    case DeviceField::time: return {Width::u64, false, "time"};
    case DeviceField::keyboard_pending: return {Width::u1, true, "pending"};
    case DeviceField::keyboard_down: return {Width::u1, true, "down"};
    case DeviceField::keyboard_key: return {Width::u8, true, "key"};
    }
    throw RunPlanError("unsupported device result field");
}

std::string device_local(EffectId id, const char* field) {
    return "rundev" + std::to_string(id.index) + field;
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
    std::map<RamId, RamRegionFields> ram_regions;
    std::map<ValueId, std::vector<Reader>> readers;
    const std::vector<std::string>& halt_messages;

    explicit CheckedGraph(const SemanticGraph& graph) : halt_messages(graph.halt_messages) {
        const auto& request = graph.request;
        const auto& identity = request.identity;
        check(!identity.build.empty() && !identity.board.empty() && !identity.session.empty() &&
              !identity.source_sha256.empty(), "incomplete request identity");
        check(request.action_order_evidence == ActionOrderEvidence::observed_region ||
              request.action_order_evidence == ActionOrderEvidence::captured_index_array,
              "unsupported action order evidence");

        std::map<std::uint32_t, const ComponentRecord*> records;
        std::map<RamId, std::uint32_t> ram_versions;
        for (const auto& record : request.records) {
            check(records.emplace(record.index, &record).second, "duplicate request record");
            if (!record.ram_region) continue;
            const auto region = *record.ram_region;
            check(record.permanent_id > 0 && region.bytes >= 8 && region.bytes <= (1ull << 32) &&
                  (region.bytes & (region.bytes - 1)) == 0 && region.forward <= 1,
                  "invalid RAM region fields");
            const RamId ram{record.permanent_id};
            check(ram_regions.emplace(ram, region).second, "duplicate RAM ID");
            ram_versions.emplace(ram, 0);
        }
        std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint32_t> output_widths;
        const auto origin_ram = [&](const Action& origin, RamId ram) -> const RamPortFields& {
            const auto& port = records.at(origin.record_index)->ram_port;
            check(port.has_value() && port->region_record <= std::numeric_limits<std::uint32_t>::max(),
                  "RAM action lacks region binding");
            const auto region = records.find(static_cast<std::uint32_t>(port->region_record));
            check(region != records.end() && region->second->ram_region &&
                  region->second->permanent_id == ram.permanent_id &&
                  port->region_bytes == region->second->ram_region->bytes, "RAM action region mismatch");
            return *port;
        };
        std::set<std::tuple<std::uint32_t, PortDirection, std::uint32_t>> pins;
        for (const auto& port : request.ports) {
            check(records.contains(port.record_index), "port references unknown record");
            check(port.direction == PortDirection::input || port.direction == PortDirection::output,
                  "unsupported port direction");
            check(pins.emplace(port.record_index, port.direction, port.pin).second,
                  "duplicate request port");
            if (port.direction == PortDirection::output) {
                output_widths.emplace(std::pair{port.record_index, port.pin}, port.bits);
            }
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
            check(slots.emplace(slot.id, &slot).second, "duplicate state slot id");
            const auto size = storage_bytes(slot.width);
            check(slot.byte_offset <= std::numeric_limits<std::uint64_t>::max() - (size - 1),
                  "state slot range exceeds byte offset space");
            for (std::uint32_t byte = 0; byte < size; ++byte) {
                check(offsets.insert(slot.byte_offset + byte).second, "aliasing state slot ranges");
            }
            versions.emplace(slot.id, StateVersion{0});
        }
        for (const auto& def : graph.definitions) {
            check(is_unsigned_value_width(static_cast<std::uint32_t>(def.width)), "unsupported value width");
            check(values.emplace(def.id, &def).second, "duplicate value id");
            for (const Action& reader : def.boundary.readers) {
                check(records.contains(reader.record_index) && valid_phase(reader.phase),
                      "unknown external reader origin");
            }
        }
        std::set<std::pair<std::uint32_t, std::uint32_t>> publications;
        for (const auto& output : graph.published_outputs) {
            const auto key = std::pair{output.action.record_index, output.pin};
            const auto port = output_widths.find(key);
            const auto value = values.find(output.value);
            check(actions.contains(output.action) && port != output_widths.end() &&
                  publications.insert(key).second, "invalid published output pin");
            check(value != values.end() && value->second->origin == output.action &&
                  static_cast<std::uint32_t>(value->second->width) == port->second &&
                  !std::holds_alternative<ExternalInput>(value->second->op),
                  "invalid published output value");
        }
        for (const auto& effect : graph.effects) {
            check(effects.emplace(effect.id, &effect).second, "duplicate effect id");
        }

        CheckedIoRanges inputs, outputs;
        std::map<Action, ValueId> pending_ram_replays;
        std::map<Action, ValueId> pending_ram_caches;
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
            const auto read_ram_offset = [&](ValueId id, RamId ram, const Action& origin) {
                read(id, Width::u32);
                const auto& offset = *values.at(id);
                const auto* op = std::get_if<RamOffset>(&offset.op);
                check(op && op->ram == ram && offset.origin == origin,
                      "RAM access offset does not belong to its action and region");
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
                            const auto bits = static_cast<std::uint32_t>(width);
                            check(bits == 64 || (constant.value >> bits) == 0,
                                  "constant out of range for value width");
                        },
                        [&](const Input& input) { inputs.add(input.index, width); },
                        [](const ExternalInput&) {},
                        [&](const LevelInput& input) {
                            check(width == level_input_binding(input.field).width, "level input width mismatch");
                        },
                        [&](const Convert& convert) { read(convert.operand); },
                        [&](const ExtractBits& extract) {
                            read(extract.operand);
                            const auto input_bits = static_cast<std::uint32_t>(values.at(extract.operand)->width);
                            check(extract.lsb + static_cast<std::uint32_t>(width) <= input_bits,
                                  "invalid bit extraction");
                        },
                        [&](const ConstantShift& shift) {
                            read(shift.operand, width);
                            (void)si_shift(shift.direction);
                            check(shift.amount <= static_cast<std::uint32_t>(Width::u64),
                                  "unsupported constant shift amount");
                        },
                        [&](const BitNot& invert) { read(invert.operand, width); },
                        [&](const UnsignedCompare& compare) {
                            check(width == Width::u1, "comparison result must be U1");
                            (void)si_relation(compare.relation);
                            read(compare.lhs);
                            read(compare.rhs, values.at(compare.lhs)->width);
                        },
                        [&](const SignedLess32& compare) {
                            check(width == Width::u1, "comparison result must be U1");
                            read(compare.lhs, Width::u32);
                            read(compare.rhs, Width::u32);
                        },
                        [&](const WordShift& shift) {
                            check(width == Width::u32, "word shift result must be U32");
                            switch (shift.op) {
                            case ShiftOp::logical_left:
                            case ShiftOp::logical_right:
                            case ShiftOp::arithmetic_right: break;
                            default: throw RunPlanError("unsupported word shift operation");
                            }
                            read(shift.word, Width::u32);
                            read(shift.count, Width::u32);
                        },
                        [&](const Concatenate& concatenate) {
                            check(concatenate.low_to_high.size() >= 2 && concatenate.low_to_high.size() <= 64,
                                  "invalid concatenation arity");
                            std::uint32_t bits = 0;
                            for (ValueId part : concatenate.low_to_high) {
                                read(part);
                                bits += static_cast<std::uint32_t>(values.at(part)->width);
                            }
                            check(bits == static_cast<std::uint32_t>(width), "concatenation width mismatch");
                        },
                        [&](const Binary& binary) {
                            (void)si_binary(binary.op);
                            read(binary.lhs, width);
                            read(binary.rhs, width);
                        },
                        [&](const UnsignedDivMod& divmod) {
                            check(width == Width::u32, "unsigned div/mod result must be U32");
                            (void)si_divmod(divmod.op);
                            read(divmod.dividend, Width::u32);
                            read(divmod.divisor, Width::u32);
                        },
                        [&](const UnsignedNegate& negate) {
                            check(width == Width::u32, "unsigned negate result must be U32");
                            read(negate.operand, Width::u32);
                        },
                        [&](const StateRead& load) {
                            const auto slot = slots.find(load.source.slot);
                            check(slot != slots.end() && slot->second->width == width,
                                  "state read slot or width mismatch");
                            check(versions.at(load.source.slot) == load.source.version,
                                  "state read version does not match the current slot version");
                        },
                        [&](const RamOffset& offset) {
                            (void)origin_ram(definition.origin, offset.ram);
                            check(width == Width::u32, "RAM offset must be U32");
                            read(offset.address, Width::u32);
                        },
                        [&](const RamLoad& load) {
                            const auto& port = origin_ram(definition.origin, load.source.ram);
                            check((width == Width::u32 || width == Width::u64) &&
                                  port.value_bits == static_cast<std::uint32_t>(width), "RAM load width mismatch");
                            check(ram_versions.at(load.source.ram) == load.source.version,
                                  "RAM load version does not match current region version");
                            read_ram_offset(load.offset, load.source.ram, definition.origin);
                            const auto replay = pending_ram_replays.extract(definition.origin);
                            check(replay && replay.mapped() == load.offset, "RAM load requires its offset replay first");
                            check(pending_ram_caches.emplace(definition.origin, id).second,
                                  "RAM action has an uncached prior read");
                        },
                        [&](const DeviceResult& result) {
                            check(seen.contains(Step{result.effect}), "device result precedes its effect");
                            const auto& producer = *effects.at(result.effect);
                            const auto binding = device_field_binding(result.field);
                            check(width == binding.width && producer.origin == definition.origin &&
                                  (binding.keyboard ? std::holds_alternative<KeyboardRead>(producer.op)
                                                    : std::holds_alternative<TimeAdvance>(producer.op)),
                                  "device result field, width or origin mismatch");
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
                    const auto& guard = effect->second->guard;
                    if (guard) read(*guard, Width::u1);
                    const auto advance = [&](const SlotVersion& result) {
                        auto current = versions.find(result.slot);
                        check(current != versions.end(), "write to unknown state slot");
                        check(current->second.index < std::numeric_limits<std::uint32_t>::max() &&
                              current->second.index + 1 == result.version.index,
                              "state write must produce the next slot version");
                        current->second = result.version;
                        return slots.at(result.slot)->width;
                    };
                    const auto write = [&](const SlotVersion& result, ValueId value) {
                        read(value, advance(result));
                    };
                    std::visit(Visit{
                        [&](const CacheWrite& cache) {
                            const auto pending = pending_ram_caches.extract(effect->second->origin);
                            if (pending) {
                                const auto& fields = *records.at(effect->second->origin.record_index)->ram_port;
                                const auto slot = slots.find(cache.result.slot);
                                check(!effect->second->guard && cache.value == pending.mapped() &&
                                      slot != slots.end() && slot->second->byte_offset == fields.cache_offset,
                                      "RAM load requires an unconditional write to its replay cache");
                            }
                            write(cache.result, cache.value);
                        },
                        [&](const StateWrite& state) { write(state.result, state.value); },
                        [&](const Output& output) {
                            read(output.value);
                            outputs.add(output.index, values.at(output.value)->width);
                        },
                        [&](const ReplayWrite& replay) {
                            read(replay.value);
                            (void)storage_bytes(values.at(replay.value)->width);
                        },
                        [&](const RamOffsetReplay& replay) {
                            read(replay.offset, Width::u32);
                            const auto& offset = *values.at(replay.offset);
                            check(!effect->second->guard && offset.origin == effect->second->origin &&
                                  std::holds_alternative<RamOffset>(offset.op) &&
                                  pending_ram_replays.emplace(offset.origin, replay.offset).second,
                                  "invalid RAM offset replay");
                        },
                        [&](const RamCommit& commit) {
                            const auto& port = origin_ram(effect->second->origin, commit.result.ram);
                            check(effect->second->guard.has_value() && port.value_bits == 32,
                                  "RAM commit requires a guarded U32 store");
                            read_ram_offset(commit.offset, commit.result.ram, effect->second->origin);
                            read(commit.value, Width::u32);
                            auto& current = ram_versions.at(commit.result.ram);
                            check(current < std::numeric_limits<std::uint32_t>::max() &&
                                  current + 1 == commit.result.version, "RAM commit must produce the next region version");
                            current = commit.result.version;
                        },
                        [&](const LevelOutput& output) {
                            read(output.value, Width::u8);
                            read(output.high_z, Width::u1);
                        },
                        [&](const Halt&) {
                            check(guard.has_value(), "halt requires a guard");
                        },
                        [&](const DiagnosticHalt& halt) {
                            check(guard.has_value(), "halt requires a guard");
                            check(halt.message_index < graph.halt_messages.size(), "unknown halt diagnostic");
                            check(std::ranges::all_of(graph.halt_messages[halt.message_index], [](unsigned char byte) {
                                return byte >= 0x20 && byte != 0x7f && byte != '`' && byte != '\\';
                            }), "halt diagnostic cannot be represented as a literal");
                        },
                        [&](const TimeAdvance&) {
                            check(!guard, "time update must be unconditional");
                        },
                        [&](const KeyboardRead& keyboard) {
                            check(!guard, "keyboard read requires unconditional results");
                            read(keyboard.enable, Width::u1);
                            check(advance(keyboard.cache) == Width::u32, "keyboard cache must be U32");
                        },
                        [&](const ScreenWrite& screen) {
                            check(guard.has_value(), "screen write requires an enable guard");
                            read(screen.row, Width::u8);
                            read(screen.pixels, Width::u24);
                            check(screen.bank_offset <= std::numeric_limits<std::int64_t>::max() - 63,
                                  "screen bank exceeds offset space");
                            for (std::uint64_t byte = 0; byte < 64; ++byte) {
                                check(offsets.insert(screen.bank_offset + byte).second,
                                      "screen bank overlaps another state range");
                            }
                        }
                    }, effect->second->op);
                }
            }, step);
            seen.insert(step);
        }
        check(pending_ram_replays.empty(), "RAM offset replay has no matching load");
        check(pending_ram_caches.empty(), "RAM load has no replay cache write");
        check(seen.size() == values.size() + effects.size(), "graph does not order every definition and effect");
    }
};

bool is_movable(const ValueOp& op) {
    // SI defines both division results even at divisor zero, so moving either cannot hide a trap.
    return std::holds_alternative<Constant>(op) || std::holds_alternative<Convert>(op) ||
           std::holds_alternative<Binary>(op) || std::holds_alternative<Concatenate>(op) ||
           std::holds_alternative<UnsignedDivMod>(op);
}

void check_movable_producer(const Definition& producer) {
    check(is_movable(producer.op), "branch-local producer is not a supported pure operation");
    check(producer.boundary.complete, "branch-local producer has unknown boundary readers");
    check(producer.boundary.closed(), "branch-local producer has an external boundary reader");
}

struct PlanBlocks {
    const Block* entry;
    const Block* when_true = nullptr;
    const Block* when_false = nullptr;
    const Block* join = nullptr;
};

bool has_shared_demand_fact(const SharedDemandGuard& guard) {
    return guard.terms[0] == guard.terms[1];
}

void check_shared_demand(const SemanticGraph& graph, const CheckedGraph& checked,
                         const PlanBlocks& blocks, const SharedDemandGuard& guard) {
    const auto& moved_steps = blocks.when_true->steps;
    check(moved_steps.size() == 1 && std::holds_alternative<ValueId>(moved_steps.front()) &&
          blocks.when_false->steps.empty(), "expected one producer on the shared demand path only");
    const ValueId producer = std::get<ValueId>(moved_steps.front());
    const auto moved = checked.values.find(producer);
    check(moved != checked.values.end(), "shared demand names an unknown producer");
    check_movable_producer(*moved->second);
    const auto reads = checked.readers.find(producer);
    check(reads != checked.readers.end() && reads->second.size() == 2,
          "shared demand requires exactly two graph reads");

    SharedDemandGuard expected_guard{};
    std::vector<Merge> merges;
    // CheckedGraph records readers while walking original_order, which also orders the merges.
    for (std::size_t i = 0; i < expected_guard.terms.size(); ++i) {
        const Reader& reader = reads->second[i];
        const auto* result = std::get_if<ValueId>(&reader.consumer);
        check(result && reader.kind != ReadKind::strict, "shared demand requires two selector arm reads");
        const auto& select = std::get<Select>(checked.values.at(*result)->op);
        const bool when_true = reader.kind == ReadKind::when_true;
        const ValueId fallback = when_true ? select.when_false : select.when_true;
        check(fallback != producer, "shared demand producer appears on both selector arms");
        expected_guard.terms[i] = {select.condition, when_true};
        merges.push_back({*result, select, fallback});
    }
    const auto split = std::ranges::find(graph.original_order, Step{merges[0].result});
    check(split + 1 != graph.original_order.end() && split[1] == Step{merges[1].result},
          "shared demand selectors must be adjacent in original order");
    // Original order already dominates every input of the first selector. The second
    // selector can only introduce a new dependency on the first result at this split.
    check(expected_guard.terms[1].condition != merges[0].result &&
          std::get<ValueId>(merges[1].from_false) != merges[0].result,
          "shared demand selectors must be independent");
    check(guard == expected_guard, "shared demand guard must match both original selector arms");
    if (blocks.join->merges != merges && has_shared_demand_fact(expected_guard)) {
        // Duplicate OR terms give the demand path one exact selector fact, so both selectors read the producer.
        for (Merge& merge : merges) merge.from_true = producer;
    }
    check(blocks.join->merges == merges, "shared demand merges must match the original selectors in order");

    std::vector<Step> prefix{graph.original_order.begin(), split};
    std::erase(prefix, Step{producer});
    check(blocks.entry->steps == prefix &&
          std::equal(blocks.join->steps.begin(), blocks.join->steps.end(), split + 2, graph.original_order.end()),
          "plan changes original steps outside the producer and selectors");
}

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
    check(!on_true.branch && !on_false.branch && !join.branch && on_true.merges.empty() && on_false.merges.empty(),
          "unsupported plan shape: expected terminal branch arms and join");
    const PlanBlocks shape{&entry, &on_true, &on_false, &join};
    if (const auto* guard = std::get_if<SharedDemandGuard>(&branch.condition)) {
        check_shared_demand(graph, checked, shape, *guard);
        return shape;
    }
    check(join.merges.size() == 1, "unsupported plan shape: expected one join merge");
    const Merge& merge = join.merges.front();
    const auto result = checked.values.find(merge.result);
    check(result != checked.values.end(), "merge names an unknown result");
    const auto* select = std::get_if<Select>(&result->second->op);
    check(select != nullptr, "merge result must replace a graph selector");
    check(std::get<ValueId>(branch.condition) == select->condition,
          "branch condition must match the graph selector");
    check(merge.from_true == MergeSource{select->when_true} && merge.from_false == MergeSource{select->when_false},
          "merge sources must match their graph selector arms");

    const bool moves_true = !on_true.steps.empty();
    const Block& moved_arm = moves_true ? on_true : on_false;
    const Block& unchanged_arm = moves_true ? on_false : on_true;
    const ValueId producer = moves_true ? select->when_true : select->when_false;
    check(unchanged_arm.steps.empty() && moved_arm.steps == std::vector<Step>{producer},
          "expected exactly one branch-local producer on its original selector arm");
    check_movable_producer(*checked.values.at(producer));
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
    return shape;
}

std::string local(ValueId id) {
    return "runv" + std::to_string(id.index);
}

std::string address(const char* base, std::uint64_t offset) {
    return std::string(base) + " + " + std::to_string(offset);
}

std::string typed(Width width, const std::string& expression) {
    return si_type(width) + " (" + expression + ')';
}

std::string load(Width width, const std::string& location) {
    return "load(<" + si_type(width) + ">, " + location + ')';
}

std::string truth(ValueId id, bool when_true = true) {
    return local(id) + (when_true ? " != 0" : " == 0");
}

std::string select_expression(Width width, const Select& select) {
    return typed(width, truth(select.condition) + " ? " + local(select.when_true) + " : " +
                 local(select.when_false));
}

class Emitter {
public:
    explicit Emitter(const CheckedGraph& graph) : graph_(graph) {}

    std::string run(const PlanBlocks& blocks) {
        steps(blocks.entry->steps, "");
        if (blocks.join) {
            // SI requires initializers. Both incoming paths overwrite every result before the join reads it.
            for (const Merge& merge : blocks.join->merges) {
                out_ << "var " << local(merge.result) << " = "
                     << si_type(graph_.values.at(merge.result)->width) << " 0\n";
            }
            const auto condition = std::visit(Visit{
                [](ValueId value) { return truth(value); },
                [](const SharedDemandGuard& guard) {
                    const auto& [first, second] = guard.terms;
                    return '(' + truth(first.condition, first.when_true) + ") || (" +
                           truth(second.condition, second.when_true) + ')';
                }
            }, blocks.entry->branch->condition);
            out_ << "if " << condition << " {\n";
            steps(blocks.when_true->steps, "    ");
            assign_merges(blocks.join->merges, true);
            out_ << "} else {\n";
            steps(blocks.when_false->steps, "    ");
            assign_merges(blocks.join->merges, false);
            out_ << "}\n";
            steps(blocks.join->steps, "");
        }
        return std::move(out_).str();
    }

private:
    void assign_merges(const std::vector<Merge>& merges, bool when_true) {
        for (const Merge& merge : merges) {
            const auto source = std::visit(Visit{
                [](ValueId value) { return local(value); },
                [&](const Select& select) {
                    return select_expression(graph_.values.at(merge.result)->width, select);
                }
            }, when_true ? merge.from_true : merge.from_false);
            out_ << "    " << local(merge.result) << " = " << source << '\n';
        }
    }

    std::string state_address(StateSlotId id) const {
        return address("#SIMULATION_STATE", graph_.slots.at(id)->byte_offset);
    }

    std::string ram_base(RamId ram) const {
        return "#DATA_" + std::to_string(ram.permanent_id);
    }

    std::string ram_load_address(const RamLoad& op, Width width) const {
        const auto region = graph_.ram_regions.at(op.source.ram);
        const auto base = ram_base(op.source.ram);
        const auto offset = "Int (" + local(op.offset) + ')';
        if (region.forward) return base + " + " + offset;
        return base + " + " + std::to_string(region.bytes - storage_bytes(width)) + " - " + offset;
    }

    std::string expression(const Definition& def) const {
        return std::visit(Visit{
            [&](const Constant& op) { return typed(def.width, std::to_string(op.value)); },
            [&](const Input& op) { return load(def.width, address("#RUN_INPUT", op.index)); },
            [&](const ExternalInput& op) { return typed(def.width, "runin" + std::to_string(op.net)); },
            [&](const LevelInput& op) { return typed(def.width, level_input_binding(op.field).field); },
            [&](const Convert& op) { return typed(def.width, local(op.operand)); },
            [&](const ExtractBits& op) {
                const auto shifted = local(op.operand) + " >> " + std::to_string(op.lsb);
                return typed(def.width, def.width == Width::u1 ? '(' + shifted + ") & 1" : shifted);
            },
            [&](const ConstantShift& op) {
                return typed(def.width, local(op.operand) + ' ' + si_shift(op.direction) + ' ' +
                             std::to_string(op.amount));
            },
            [&](const BitNot& op) { return typed(def.width, "~" + local(op.operand)); },
            [&](const UnsignedCompare& op) {
                return typed(def.width, local(op.lhs) + ' ' + si_relation(op.relation) + ' ' + local(op.rhs));
            },
            [&](const SignedLess32& op) {
                return typed(def.width, "S32 (" + local(op.lhs) + ") < S32 (" + local(op.rhs) + ')');
            },
            [&](const WordShift& op) {
                const auto word = local(op.word);
                const auto count = local(op.count);
                switch (op.op) {
                case ShiftOp::logical_left: return typed(def.width, word + " << " + count);
                case ShiftOp::logical_right: return typed(def.width, word + " >> " + count);
                case ShiftOp::arithmetic_right:
                    // asr clamps a full-width count. Truncate before converting it to S32.
                    return typed(def.width, "asr(S32 (" + word + "), S32 (U5 (" + count + ")))");
                }
                throw RunPlanError("unsupported word shift operation");
            },
            [&](const Concatenate& op) {
                std::string terms;
                std::uint32_t offset = 0;
                for (ValueId part : op.low_to_high) {
                    if (offset != 0) terms += " | ";
                    terms += '(' + typed(def.width, local(part)) + " << " + std::to_string(offset) + ')';
                    offset += static_cast<std::uint32_t>(graph_.values.at(part)->width);
                }
                return typed(def.width, terms);
            },
            [&](const Binary& op) {
                return typed(def.width, local(op.lhs) + ' ' + si_binary(op.op) + ' ' + local(op.rhs));
            },
            [&](const UnsignedDivMod& op) {
                return typed(def.width, local(op.dividend) + ' ' + si_divmod(op.op) + ' ' + local(op.divisor));
            },
            [&](const UnsignedNegate& op) { return typed(def.width, "- " + local(op.operand)); },
            [&](const StateRead& op) { return load(def.width, state_address(op.source.slot)); },
            [&](const RamOffset& op) {
                return typed(def.width, local(op.address) + " & " +
                             std::to_string(graph_.ram_regions.at(op.ram).bytes - 1));
            },
            [&](const RamLoad& op) { return load(def.width, ram_load_address(op, def.width)); },
            [&](const DeviceResult& op) {
                return device_local(op.effect, device_field_binding(op.field).suffix);
            },
            [&](const Select& op) { return select_expression(def.width, op); }
        }, def.op);
    }

    void keyboard_read(EffectId id, const KeyboardRead& op, const std::string& indent) {
        const auto pending = device_local(id, "pending");
        const auto down = device_local(id, "down");
        const auto key = device_local(id, "key");
        const auto read_index = device_local(id, "read");
        const auto write_index = device_local(id, "write");
        const auto available = device_local(id, "available");
        const auto value = device_local(id, "entry");
        const auto cache = state_address(op.cache.slot);
        constexpr auto queue = "#SIMULATION_KEYBOARD_COORDINATE";
        out_ << indent << "var " << pending << " = U1 0\n"
             << indent << "var " << down << " = U1 0\n"
             << indent << "var " << key << " = U8 0\n"
             << indent << "let " << read_index << " = load(<U16>, " << queue << " + 4096) & 0xfff\n"
             << indent << "let " << write_index << " = load(<U16>, " << queue << " + 4098) & 0xfff\n"
             << indent << "let " << available << " = " << read_index << " != " << write_index << '\n'
             << indent << "if " << available << " && " << truth(op.enable) << " {\n"
             << indent << "    let " << value << " = load(<U16>, " << queue << " + Int " << read_index << ")\n"
             << indent << "    " << pending << " = U1 " << available << '\n'
             << indent << "    " << down << " = U1 " << value << '\n'
             << indent << "    " << key << " = U8 (" << value << " >> 8)\n"
             << indent << "    store(" << queue << " + 4096, U16 (" << read_index << " + 8))\n"
             << indent << "    store(" << cache << ", ((U32 " << available << ") << 16) | U32 " << value << ")\n"
             << indent << "} else {\n"
             // The run pin re-reads the unmasked producer index. The cache uses the first, masked read.
             << indent << "    " << pending << " = U1 (" << read_index << " != load(<U16>, " << queue
             << " + 4098))\n"
             << indent << "    store(" << cache << ", U32 " << available << " << 16)\n"
             << indent << "}\n";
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
                        [&](const RamOffsetReplay& op) {
                            out_ << effect_indent << "load_port_" << effect.origin.record_index
                                 << " = Int (" << local(op.offset) << ")\n";
                        },
                        [&](const RamCommit& op) {
                            const auto region = graph_.ram_regions.at(op.result.ram);
                            const auto base = ram_base(op.result.ram);
                            // Descending stores extend a wrapped U32 subtraction, while loads subtract from the pointer.
                            const auto offset = region.forward ? local(op.offset) : typed(Width::u32,
                                std::to_string(region.bytes - storage_bytes(Width::u32)) + " - " + local(op.offset));
                            store(base + " + Int (" + offset + ')', op.value);
                            out_ << effect_indent << "store(" << base
                                 << (region.forward ? " + " + std::to_string(region.bytes) : " - 4")
                                 << ", U32 0)\n";
                        },
                        [&](const LevelOutput& op) {
                            out_ << effect_indent << "level_output.output = " << local(op.value) << '\n';
                            out_ << effect_indent << "level_output.output_is_z = " << truth(op.high_z) << '\n';
                        },
                        [&](const Halt&) { out_ << effect_indent << "halt()\n"; },
                        [&](const DiagnosticHalt& op) {
                            out_ << effect_indent << "set_error(`" << graph_.halt_messages.at(op.message_index)
                                 << "`)\n" << effect_indent << "halt()\n";
                        },
                        [&](const TimeAdvance&) {
                            out_ << effect_indent << "time_component_last = max(time_component_last, U64 last_time + "
                                 << "U64 (cycle - cycles_at_start) * nanos_per_cycle)\n"
                                 << effect_indent << "let " << device_local(id, "time")
                                 << " = U64 time_component_last\n";
                        },
                        [&](const KeyboardRead& op) { keyboard_read(id, op, effect_indent); },
                        [&](const ScreenWrite& op) {
                            out_ << effect_indent << "store(" << address("#SIMULATION_STATE", op.bank_offset)
                                 << " + Int (min(7, U64 (" << local(op.row) << ")) * 8), U64 ("
                                 << local(op.pixels) << "))\n";
                        }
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

ExecutionPlan specialize_shared_demand(const SemanticGraph& graph, ExecutionPlan plan) {
    const auto blocks = check_plan(graph, CheckedGraph(graph), plan);
    if (!blocks.join) return plan;
    const auto* guard = std::get_if<SharedDemandGuard>(&blocks.entry->branch->condition);
    if (!guard || !has_shared_demand_fact(*guard)) return plan;

    const ValueId producer = std::get<ValueId>(blocks.when_true->steps.front());
    const auto join = std::ranges::find(plan.blocks, blocks.join->id, &Block::id);
    for (Merge& merge : join->merges) merge.from_true = producer;
    return plan;
}

std::string emit_run(const SemanticGraph& graph, const ExecutionPlan& plan) {
    const CheckedGraph checked(graph);
    return Emitter(checked).run(check_plan(graph, checked, plan));
}

}  // namespace tc::si
