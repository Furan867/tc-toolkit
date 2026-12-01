#include "run_templates.hh"

#include <algorithm>
#include <array>
#include <iterator>
#include <limits>
#include <map>
#include <set>
#include <string_view>
#include <utility>

namespace tc::si {
namespace {

constexpr std::string_view reviewed_build =
    "8875da0e88cc878cb0fce30cfb63d20c5500cae341608af4d786649b88c8eb21";

enum class Kind : std::uint32_t {
    none = 0, off = 1, on = 2, not_bit = 3, and_bit = 4, or_bit = 7, or_3_bit = 8,
    nor_bit = 9, xor_bit = 10, switch_bit = 12, delay_line_bit = 13,
    maker_bit_8 = 16, splitter_bit_8 = 17, not_word = 18, or_word = 19, and_word = 20, xor_word = 23,
    switch_word = 25, equal_word = 26, less_unsigned_word = 27, less_signed_word = 28,
    neg_word = 29, add_word = 30, mul_word = 31, div_word = 32, lsl_word = 33, lsr_word = 34, asr_word = 37,
    register_word = 39, mux = 42, decoder_2 = 44, decoder_3 = 45,
    constant = 46, splitter_word_2 = 47, probe_wire_asm = 51, load_port = 54, delay_line_word = 55, store_port = 56,
    level_input_1_pin = 60, level_input_word = 61, level_output_word = 69, custom = 78,
    cc_input_buffer = 80, probe_wire_bit = 84, probe_wire_word = 85, halt = 87, static_value = 90,
    screen = 91, time = 92, keyboard = 93, static_eval = 94,
    maker_word_4 = 97, maker_word_8 = 98, splitter_word_4 = 99,
    static_indexer = 101, mod_word = 108, splitter_bit_2 = 109, splitter_bit_4 = 110,
    maker_bit_2 = 111, concatenator_2 = 114, concatenator_4 = 115, concatenator_8 = 116,
    static_indexer_config = 117, ram = 118,
};

enum class PureOp {
    zero, one, invert, bit_and, bit_or, bit_nor, bit_xor, equal, less_unsigned, less_signed, mux,
};

struct PureRule {
    Kind kind;
    PureOp op;
    std::uint32_t arity;
    std::array<std::uint32_t, 3> data_widths;
};

constexpr PureRule pure_rules[] = {
    {Kind::off, PureOp::zero, 0, {1}},
    {Kind::on, PureOp::one, 0, {1}},
    {Kind::not_bit, PureOp::invert, 1, {1}},
    {Kind::and_bit, PureOp::bit_and, 2, {1}},
    {Kind::or_bit, PureOp::bit_or, 2, {1}},
    {Kind::or_3_bit, PureOp::bit_or, 3, {1}},
    {Kind::nor_bit, PureOp::bit_nor, 2, {1}},
    {Kind::xor_bit, PureOp::bit_xor, 2, {1}},
    {Kind::not_word, PureOp::invert, 1, {32}},
    {Kind::or_word, PureOp::bit_or, 2, {32}},
    {Kind::and_word, PureOp::bit_and, 2, {7, 32}},
    {Kind::xor_word, PureOp::bit_xor, 2, {32}},
    {Kind::equal_word, PureOp::equal, 2, {4, 7, 32}},
    {Kind::less_unsigned_word, PureOp::less_unsigned, 2, {32}},
    {Kind::less_signed_word, PureOp::less_signed, 2, {32}},
    {Kind::mux, PureOp::mux, 3, {8, 32}},
};

const PureRule* pure_rule(Kind kind) {
    const auto found = std::ranges::find(pure_rules, kind, &PureRule::kind);
    return found == std::end(pure_rules) ? nullptr : found;
}

bool comparison(PureOp op) {
    return op == PureOp::equal || op == PureOp::less_unsigned || op == PureOp::less_signed;
}

bool zero_default_pin(PureOp op, std::uint32_t pin) {
    return op == PureOp::equal || (op == PureOp::mux && pin == 1);
}

void require(bool condition, std::string_view message) {
    if (!condition) throw RunPlanError(std::string(message));
}

struct Net {
    std::uint32_t bits = 0;
    std::vector<std::uint32_t> drivers;
    std::vector<std::uint32_t> readers;
    std::size_t emitted_drivers = 0;
    std::optional<ValueId> value;
    std::optional<ValueId> and_value;
    const SharedBusBinding* shared_bus = nullptr;
    bool settled = false;
};

constexpr std::uint32_t unconnected_net = 1;

bool is_probe(Kind kind) {
    return kind == Kind::probe_wire_bit || kind == Kind::probe_wire_word || kind == Kind::probe_wire_asm;
}

bool is_static_shape_source(Kind kind) {
    return kind == Kind::static_value || kind == Kind::static_eval;
}

bool supports_unread_u2_u1_output(Kind kind, std::uint32_t pin) {
    return (kind == Kind::equal_word && pin == 0) || (kind == Kind::add_word && pin == 1) ||
           (kind == Kind::decoder_2 && pin < 4) || (kind == Kind::decoder_3 && pin < 8);
}

bool is_constant_source(Kind kind) {
    return kind == Kind::off || kind == Kind::on || kind == Kind::constant || kind == Kind::static_value;
}

struct PackingShape {
    std::uint32_t lanes;
    std::uint32_t lane_bits;
    bool split;
};

std::optional<PackingShape> packing_shape(Kind kind) {
    switch (kind) {
    case Kind::maker_bit_2: return PackingShape{2, 1, false};
    case Kind::maker_bit_8: return PackingShape{8, 1, false};
    case Kind::maker_word_4: return PackingShape{4, 8, false};
    case Kind::maker_word_8: return PackingShape{8, 8, false};
    case Kind::splitter_bit_2: return PackingShape{2, 1, true};
    case Kind::splitter_bit_4: return PackingShape{4, 1, true};
    case Kind::splitter_bit_8: return PackingShape{8, 1, true};
    case Kind::splitter_word_2: return PackingShape{2, 32, true};
    case Kind::splitter_word_4: return PackingShape{4, 8, true};
    case Kind::concatenator_2: return PackingShape{2, 0, false};
    case Kind::concatenator_4: return PackingShape{4, 0, false};
    case Kind::concatenator_8: return PackingShape{8, 0, false};
    default: return std::nullopt;
    }
}

bool has_disconnected_packing_input(Kind kind) {
    return kind == Kind::maker_word_4 || kind == Kind::splitter_word_4 ||
           kind == Kind::concatenator_4 || kind == Kind::concatenator_8;
}

bool disconnected_add_carry(Kind kind, const Port& port) {
    return kind == Kind::add_word && port.direction == PortDirection::input &&
           port.pin == 2 && port.net == unconnected_net && port.bits == 0;
}

bool is_static_indexer(Kind kind) {
    return kind == Kind::static_indexer || kind == Kind::static_indexer_config;
}

std::optional<Width> static_indexer_truncation_width(std::int64_t bits) {
    switch (bits) {
    case 12: return Width::u12;
    case 16: return Width::u16;
    case 20: return Width::u20;
    case 24: return Width::u24;
    case 27: return Width::u27;
    default: return std::nullopt;
    }
}

struct Pins {
    std::map<std::uint32_t, const Port*> in;
    std::map<std::uint32_t, const Port*> out;
};

struct BoundStatePair {
    const StatePairBinding& binding;
    Width width;
};

class RunTemplates {
public:
    RunTemplates(PreparedRequest request, const RunTemplateBindings& bindings)
        : bindings_(bindings) {
        require(request.identity == bindings.request, "template binding request identity mismatch");
        require(request.identity.build == reviewed_build, "unsupported run template build");
        graph_.request = std::move(request);
        for (const auto& record : graph_.request.records) {
            require(records_.emplace(record.index, record).second, "duplicate record");
            pins_.try_emplace(record.index);
        }
        bind_state_pairs();
        bool has_time = false;
        bool has_keyboard = false;
        for (const auto& binding : bindings_.devices) {
            const Kind device_kind = kind(binding.record_index);
            require(record(binding.record_index).permanent_id == binding.permanent_id &&
                    binding.permanent_id > 0, "device binding identity mismatch");
            if (std::holds_alternative<TimeBinding>(binding.device)) {
                require(device_kind == Kind::time && !std::exchange(has_time, true),
                        "unsupported time device binding");
            } else if (std::holds_alternative<CoordinateKeyboardBinding>(binding.device)) {
                require(device_kind == Kind::keyboard && !std::exchange(has_keyboard, true),
                        "unsupported coordinate keyboard binding");
            } else {
                require(device_kind == (std::holds_alternative<HaltMessageBinding>(binding.device)
                                        ? Kind::halt : Kind::screen), "device binding kind mismatch");
            }
            require(devices_.emplace(binding.record_index, &binding).second, "duplicate device binding");
        }
        for (const auto& binding : bindings_.parent_actions) {
            require(kind(binding.record_index) == Kind::custom &&
                    record(binding.record_index).permanent_id == binding.permanent_id,
                    "parent action binding identity mismatch");
            require(parents_.emplace(binding.record_index, &binding).second,
                    "duplicate parent action binding");
        }
        for (const auto& binding : bindings_.saved_static_indexers) {
            const auto& component = record(binding.record_index);
            require(kind(binding.record_index) == Kind::static_indexer &&
                    component.permanent_id == binding.permanent_id,
                    "saved static indexer binding identity mismatch");
            require(saved_static_indexers_.emplace(binding.record_index, binding.lsb_offset).second,
                    "duplicate saved static indexer binding");
        }
        for (const auto& binding : bindings_.saved_constants) {
            const auto& component = record(binding.record_index);
            const auto gate = kind(binding.record_index);
            require((gate == Kind::constant || gate == Kind::static_value) &&
                    component.permanent_id == binding.permanent_id,
                    "saved constant binding identity mismatch");
            require(saved_constants_.emplace(binding.record_index, binding.setting).second,
                    "duplicate saved constant binding");
        }
        std::set<LevelInputField> fields;
        std::set<std::uint32_t> replay_indices;
        for (const auto& binding : bindings_.level_inputs) {
            require((binding.field == LevelInputField::set &&
                     kind(binding.record_index) == Kind::level_input_1_pin) ||
                    (binding.field == LevelInputField::value &&
                     kind(binding.record_index) == Kind::level_input_word),
                    "unsupported level input binding");
            require(level_inputs_.emplace(binding.record_index, binding).second &&
                    fields.insert(binding.field).second && replay_indices.insert(binding.replay_index).second,
                    "aliased level input binding");
        }
        require(!bindings_.level_output || kind(bindings_.level_output->record_index) == Kind::level_output_word,
                "unsupported level output binding");
        for (const auto& binding : bindings_.output_boundaries) {
            require(output_boundaries_.emplace(std::pair{binding.record_index, binding.pin}, binding.readers).second,
                    "duplicate boundary binding");
        }
        for (const auto net : bindings_.static_indexer_external_nets) {
            require(external_inputs_.insert(net).second, "duplicate static indexer external net");
        }
        for (const auto net : bindings_.external_input_nets) {
            require(net > unconnected_net && external_inputs_.insert(net).second,
                    "invalid or duplicate external input net " + std::to_string(net));
        }
        for (const auto& port : graph_.request.ports) {
            require(pins_.contains(port.record_index), "port references unknown record");
            require(port.direction == PortDirection::input || port.direction == PortDirection::output,
                    "unsupported port direction");
            auto& pins = pins_.at(port.record_index);
            const bool output = port.direction == PortDirection::output;
            auto& pin_map = output ? pins.out : pins.in;
            require(pin_map.emplace(port.pin, &port).second, "duplicate port binding");
            const auto port_kind = kind(port.record_index);
            if (port_kind == Kind::custom || is_probe(port_kind)) continue;
            // Shape-only pins do not read or publish a run-time value.
            if ((!output && (port.pin == 1 || port.pin == 2) && port_kind == Kind::static_indexer_config) ||
                (output && port.pin == 1 && is_static_shape_source(port_kind)) ||
                (!output && port_kind == Kind::static_eval)) continue;
            if (!output && port_kind == Kind::halt && port.net == unconnected_net && port.bits == 0) continue;

            if ((port_kind == Kind::load_port && ram_caches_.contains(port.record_index)) ||
                port_kind == Kind::store_port) {
                if (ram_metadata_port(port, port_kind)) continue;
                if (!output && port.net == unconnected_net && port.bits == 0 &&
                    port.pin <= (port_kind == Kind::load_port ? 1u : 2u)) continue;
            }
            if (port_kind == Kind::cc_input_buffer && (port.net <= unconnected_net || port.bits == 0)) {
                require(!output && port.pin == 0 && port.net == unconnected_net && port.bits == 0,
                        "invalid input buffer disconnected port at record " + std::to_string(port.record_index));
                continue;
            }
            if (packing_shape(port_kind) && (port.net <= unconnected_net || port.bits == 0)) {
                require(!output && has_disconnected_packing_input(port_kind) &&
                        port.net == unconnected_net && port.bits == 0,
                        "invalid disconnected packing input at record " + std::to_string(port.record_index));
                continue;
            }
            if (const auto* rule = pure_rule(port_kind); rule && port.net == unconnected_net) {
                require(!output && port.bits == 0, "invalid disconnected pure operation port");
                require(zero_default_pin(rule->op, port.pin), "unsupported disconnected pure input");
                continue;
            }
            if (port_kind == Kind::add_word && (port.net <= unconnected_net || port.bits == 0)) {
                require(disconnected_add_carry(port_kind, port), "invalid disconnected add port");
                continue;
            }
            require(is_unsigned_value_width(port.bits), "unsupported net width");
            auto& net = nets_[port.net];
            if (net.bits == 0) net.bits = port.bits;
            require(net.bits == port.bits, "inconsistent net width");
            auto& endpoints = output ? net.drivers : net.readers;
            endpoints.push_back(port.record_index);
        }
        bind_shared_buses();
        for (const auto& binding : bindings_.parent_actions) {
            for (const auto& alias : binding.aliases) {
                const auto net = nets_.find(alias.net);
                if (alias.owns_bus_tail) {
                    require(net != nets_.end() && net->second.shared_bus,
                            "missing parent bus tail binding for net " + std::to_string(alias.net));
                }
            }
        }
        for (const auto& [net, ram] : ram_links_) {
            require(!nets_.contains(net) && !(ram_store_outputs_.contains(net) && ram_load_links_.contains(net)),
                    "RAM metadata link overlaps an emitted port or store output");
        }
        for (const auto id : bindings_.static_indexer_external_nets) {
            const auto found = nets_.find(id);
            require(found != nets_.end(), "unknown static indexer external net");
            const auto& net = found->second;
            require(net.drivers.empty() && !net.readers.empty() &&
                    std::ranges::all_of(net.readers, [&](auto reader) {
                        return is_static_indexer(kind(reader));
                    }), "invalid static indexer external net");
        }
        for (const auto& [id, net] : nets_) {
            if (external_inputs_.contains(id)) {
                require(net.drivers.empty() && !net.readers.empty(),
                        "external input net overlaps a local driver or lacks a reader: " + std::to_string(id));
                continue;
            }
            bool external_output = false;
            if (net.drivers.size() == 1) {
                const auto driver = net.drivers.front();
                const auto& pins = pins_.at(driver);
                const auto port = std::ranges::find_if(pins.out, [id](const auto& entry) {
                    return entry.second->net == id;
                });
                require(port != pins.out.end(), "single-driver net has no output pin");
                const auto bound = output_boundaries_.find({driver, port->first});
                external_output = bound != output_boundaries_.end() && bound->second.complete;
                const auto driver_kind = kind(driver);
                if (driver_kind == Kind::cc_input_buffer) {
                    require(external_output,
                            "unknown input buffer boundary readers at record " + std::to_string(driver));
                } else if (is_constant_source(driver_kind) && external_output) {
                    external_output = driver_kind == Kind::static_value || bound->second.has_out_of_region_readers;
                } else if (driver_kind == Kind::static_indexer_config) {
                    external_output = bound != output_boundaries_.end() && !bound->second.closed();
                } else if (state_pairs_.contains(driver)) {
                    external_output = bound != output_boundaries_.end() && bound->second.complete;
                } else if (driver_kind == Kind::time || driver_kind == Kind::keyboard) {
                    external_output = external_output && bound->second.has_out_of_region_readers;
                }
                // The legacy slice rewrite retains the original consumers and does not move definitions.
                if (driver_kind == Kind::static_indexer && bound != output_boundaries_.end()) {
                    const auto data = pins.in.find(0);
                    external_output |= data != pins.in.end() &&
                        std::ranges::find(bindings_.static_indexer_external_nets, data->second->net) !=
                            bindings_.static_indexer_external_nets.end();
                }
                require(!net.readers.empty() || bound == output_boundaries_.end() || external_output,
                        "unknown output boundary readers");
            }
            if (net.shared_bus) continue;
            require(std::ranges::none_of(net.drivers, [&](auto driver) { return ram_caches_.contains(driver); }),
                    "unbound RAM load bus");
            require(!net.drivers.empty() && (!net.readers.empty() || external_output),
                    "net missing driver or reader");
            if (net.drivers.size() > 1) {
                require(net.bits == 1 && std::ranges::all_of(net.drivers, [&](auto driver) {
                    return kind(driver) == Kind::switch_bit;
                }), "unverified shared net drivers");
            }
        }
        for (auto net : bindings_.external_input_nets) {
            require(nets_.contains(net), "unknown external input net " + std::to_string(net));
        }
    }

    SemanticGraph build() {
        std::set<std::uint32_t> observed;
        for (const Action& action : graph_.request.actions) {
            require(observed.insert(action.record_index).second, "unexpected repeated action");
            const auto pair = state_pairs_.find(action.record_index);
            const bool late = pair != state_pairs_.end() && action.record_index == pair->second.binding.late_record;
            require(action.phase == (late ? Phase::late : Phase::early), "unsupported action phase");
            if (late) {
                require(observed.contains(pair->second.binding.early_record), "late action precedes its early action");
            }
            action_ = action;
            emit_action();
        }
        require(observed.size() == records_.size(), "actions do not cover records");
        for (const auto& [id, net] : nets_) {
            require(net.emitted_drivers == net.drivers.size(), "unemitted net driver");
            require(!net.shared_bus || net.settled, "unemitted shared bus tail for net " + std::to_string(id));
        }
        require(early_bus_reads_.empty(), "unused early bus value read binding");
        require(output_boundaries_.empty(), "boundary binding did not resolve to a settled output");
        validate_graph(graph_);
        return std::move(graph_);
    }

private:
    const ComponentRecord& record(std::uint32_t index) const {
        const auto found = records_.find(index);
        require(found != records_.end(), "unknown template record " + std::to_string(index));
        return found->second;
    }

    Kind kind(std::uint32_t index) const { return static_cast<Kind>(record(index).kind); }

    const ComponentRecord& ram_region(std::uint32_t index) const {
        const auto& fields = record(index).ram_port;
        require(fields && fields->region_record <= std::numeric_limits<std::uint32_t>::max(),
                "missing RAM port record fields");
        const auto& region = record(static_cast<std::uint32_t>(fields->region_record));
        require(kind(region.index) == Kind::ram && region.ram_region && region.permanent_id > 0 &&
                fields->region_bytes == region.ram_region->bytes, "RAM link disagrees with RAM record");
        return region;
    }

    bool ram_metadata_port(const Port& port, Kind kind) {
        const bool output = port.direction == PortDirection::output;
        const bool optional_zero = !output && port.pin == (kind == Kind::load_port ? 2 : 3);
        if (optional_zero) {
            require(port.net == unconnected_net && port.bits == 0, "unverified RAM option pin");
            return true;
        }
        const bool load_link = kind == Kind::load_port && output && port.pin == 1;
        const bool store_link = kind == Kind::store_port && !output && port.pin == 4;
        const bool store_link_output = kind == Kind::store_port && output && port.pin == 0;
        if (!load_link && !store_link && !store_link_output) return false;
        if (store_link && port.net == unconnected_net && port.bits == 0) return true;
        require(port.net > unconnected_net && port.bits == 8, "unverified RAM metadata port");
        const RamId ram{ram_region(port.record_index).permanent_id};
        const auto [link, inserted] = ram_links_.emplace(port.net, ram);
        require(inserted || link->second == ram, "RAM metadata link crosses RAM regions");
        if (store_link_output) {
            require(ram_store_outputs_.insert(port.net).second, "reused store metadata output");
        } else {
            ram_load_links_.insert(port.net);
        }
        return true;
    }

    static bool is_switch(Kind kind) {
        return kind == Kind::switch_bit || kind == Kind::switch_word;
    }

    void bind_state_pairs() {
        std::map<StateSlotId, Width> unbound_slots;
        for (const auto& slot : graph_.request.state_slots) {
            require(unbound_slots.emplace(slot.id, slot.width).second, "duplicate state slot id");
        }
        for (const auto& [index, component] : records_) {
            if (kind(index) != Kind::load_port || !component.ram_port) continue;
            (void)ram_region(index);
            const auto& fields = *component.ram_port;
            require((fields.value_bits == 32 && fields.cache_bytes == 4) ||
                    (fields.value_bits == 64 && fields.cache_bytes == 8), "unverified RAM load cache layout");
            const auto width = static_cast<Width>(fields.value_bits);
            const auto slot = std::ranges::find(graph_.request.state_slots, fields.cache_offset, &StateSlot::byte_offset);
            require(slot != graph_.request.state_slots.end() && slot->width == width &&
                    unbound_slots.erase(slot->id) == 1, "missing or reused RAM load cache slot");
            ram_caches_.emplace(index, slot->id);
        }
        for (const auto& pair : bindings_.state_pairs) {
            const auto early_id = record(pair.early_record).permanent_id;
            const auto type = kind(pair.early_record);
            require((type == Kind::delay_line_bit || type == Kind::delay_line_word ||
                     type == Kind::register_word) && kind(pair.late_record) == type &&
                    early_id > 0 && record(pair.late_record).permanent_id == -early_id,
                    "unpaired state records");
            require(type == Kind::delay_line_word || bindings_.enable_extended_state_pairs,
                    "extended state pairs are disabled");
            const auto state = unbound_slots.extract(pair.state);
            const auto cache = unbound_slots.extract(pair.cache);
            require(state && cache, "unknown or reused state pair slot");
            const Width width = state.mapped();
            const bool supported = type == Kind::delay_line_bit ? width == Width::u1 :
                                   width == Width::u32 || (type == Kind::delay_line_word && width == Width::u8);
            require(supported && cache.mapped() == width, "unsupported or mismatched state pair slot widths");
            require(state_pairs_.emplace(pair.early_record, BoundStatePair{pair, width}).second &&
                    state_pairs_.emplace(pair.late_record, BoundStatePair{pair, width}).second,
                    "reused state pair record");
        }
        for (const auto& drive : bindings_.projected_guarded_drives) {
            const auto& component = record(drive.record_index);
            require(kind(drive.record_index) == Kind::load_port &&
                    component.permanent_id == drive.permanent_id && !component.ram_port,
                    "projected guarded drive record identity mismatch");
            const auto cache = unbound_slots.extract(drive.cache);
            require(cache && cache.mapped() == Width::u32, "invalid projected guarded drive cache slot");
            require(projected_drives_.emplace(drive.record_index, &drive).second,
                    "duplicate projected guarded drive binding");
        }
        for (const auto& [index, component] : records_) {
            if (kind(index) == Kind::load_port) {
                require(ram_caches_.contains(index) || projected_drives_.contains(index),
                        "missing RAM port record fields or projected binding");
            }
        }
        for (const auto& binding : bindings_.devices) {
            if (const auto* keyboard = std::get_if<CoordinateKeyboardBinding>(&binding.device)) {
                const auto cache = unbound_slots.extract(keyboard->cache);
                require(cache && cache.mapped() == Width::u32, "unknown or reused keyboard cache slot");
            }
        }
        require(unbound_slots.empty(), "unbound state slots");
    }

    void bind_shared_buses() {
        for (const auto& bus : bindings_.shared_buses) {
            const auto found = nets_.find(bus.net);
            require(found != nets_.end() && !external_inputs_.contains(bus.net),
                    "shared bus has no local contributors for net " + std::to_string(bus.net));
            auto& net = found->second;
            require(!net.shared_bus, "duplicate shared bus binding");
            auto contributors = bus.contributors;
            auto local_drivers = net.drivers;
            std::ranges::sort(contributors);
            std::ranges::sort(local_drivers);
            require(contributors == local_drivers && !contributors.empty() &&
                    std::ranges::adjacent_find(contributors) == contributors.end(),
                    "shared bus contributor set mismatch for net " + std::to_string(bus.net));
            const bool real_ram = std::ranges::any_of(contributors, [&](auto driver) {
                return ram_caches_.contains(driver);
            });
            require(std::ranges::all_of(contributors, [&](auto driver) {
                        if (!real_ram) return is_switch(kind(driver)) || projected_drives_.contains(driver);
                        if (ram_caches_.contains(driver)) return record(driver).ram_port->value_bits == net.bits;
                        return net.bits == 32 && kind(driver) == Kind::switch_word;
                    }), "unsupported shared bus contributor shape for net " + std::to_string(bus.net));
            if (real_ram) {
                require(bus.tail_record == bus.contributors.back() && bus.tail_pin == 0 &&
                        bus.early_value_readers.empty(), "unverified RAM bus settlement");
                if (net.readers.empty()) {
                    const auto boundary = output_boundaries_.find({bus.tail_record, bus.tail_pin});
                    require(boundary != output_boundaries_.end() && boundary->second.complete,
                            "RAM bus lacks a local reader or complete output boundary");
                }
            }
            const auto& tail_outputs = pins_.at(record(bus.tail_record).index).out;
            require(tail_outputs.contains(bus.tail_pin) && tail_outputs.at(bus.tail_pin)->net == bus.net &&
                    tail_outputs.at(bus.tail_pin)->bits == net.bits,
                    "shared bus owner pin mismatch for net " + std::to_string(bus.net));
            require(kind(bus.tail_record) == Kind::custom ||
                    (bus.tail_record == bus.contributors.back() && bus.tail_pin == 0),
                    "shared bus owner is not its last contributor or parent alias");
            for (const auto& reader : bus.early_value_readers) {
                const auto& inputs = pins_.at(record(reader.record_index).index).in;
                require(inputs.contains(reader.pin) && inputs.at(reader.pin)->net == bus.net &&
                        early_bus_reads_.emplace(reader.record_index, reader.pin).second,
                        "invalid early bus value read binding");
            }
            net.shared_bus = &bus;
        }
    }

    void emit_parent() {
        const auto index = action_.record_index;
        const auto binding = parents_.find(index);
        require(binding != parents_.end(), "unknown parent action at record " + std::to_string(index));
        const auto& pins = pins_.at(index);
        for (const auto& [pin, port] : pins.in) {
            const bool disconnected = port->net == unconnected_net && port->bits == 0;
            require(disconnected || (port->net > unconnected_net && port->bits >= 1 && port->bits <= 64),
                    "unknown parent input at record " + std::to_string(index) + " pin " + std::to_string(pin));
        }
        const auto& outputs = pins.out;
        std::map<std::uint32_t, const ParentOutputAliasBinding*> aliases;
        for (const auto& alias : binding->second->aliases) {
            require(alias.net > unconnected_net && outputs.contains(alias.pin) &&
                    outputs.at(alias.pin)->net == alias.net && aliases.emplace(alias.pin, &alias).second,
                    "invalid parent alias at record " + std::to_string(index));
        }
        for (const auto& [pin, port] : outputs) {
            if (port->net == unconnected_net && port->bits == 0) continue;
            require(port->bits >= 1 && port->bits <= 64 && aliases.contains(pin),
                    "unknown parent output at record " + std::to_string(index) + " pin " + std::to_string(pin));
            const auto& alias = *aliases.at(pin);
            const auto net = nets_.find(alias.net);
            const bool local = net != nets_.end() && !external_inputs_.contains(alias.net);
            const auto* bus = local ? net->second.shared_bus : nullptr;
            require(!local || net->second.bits == port->bits, "parent alias width mismatch");
            require(!local || alias.tagged == (bus != nullptr), "unknown tagged parent alias bus");
            const bool owns_tail = bus && bus->tail_record == index && bus->tail_pin == pin;
            require(alias.owns_bus_tail == owns_tail && (!owns_tail || alias.tagged),
                    "parent tail ownership mismatch for net " + std::to_string(alias.net));
            if (owns_tail) settle_bus(pin, net->second);
        }
    }

    void arity(std::size_t inputs, std::size_t outputs) const {
        const auto& pins = pins_.at(action_.record_index);
        require(pins.in.size() == inputs && pins.out.size() == outputs,
                "unsupported port arity at record " + std::to_string(action_.record_index));
    }

    ValueId define(Width width, ValueOp op) {
        const ValueId id{static_cast<std::uint32_t>(graph_.definitions.size())};
        graph_.definitions.push_back({id, action_, width, std::move(op), {}});
        graph_.original_order.push_back(id);
        return id;
    }

    EffectId effect(EffectOp op, std::optional<ValueId> guard = {}) {
        const EffectId id{static_cast<std::uint32_t>(graph_.effects.size())};
        graph_.effects.push_back({id, action_, guard, std::move(op)});
        graph_.original_order.push_back(id);
        return id;
    }

    template<class Device>
    const Device& device_binding() const {
        const auto found = devices_.find(action_.record_index);
        require(found != devices_.end(), "missing device binding at record " + std::to_string(action_.record_index));
        return std::get<Device>(found->second->device);
    }

    const Port& input_port(std::uint32_t pin) const {
        const auto& inputs = pins_.at(action_.record_index).in;
        require(inputs.contains(pin), "missing template input pin");
        return *inputs.at(pin);
    }

    ValueId read_pin(std::uint32_t pin, Width width) {
        const auto input_net = input_port(pin).net;
        auto& net = nets_.at(input_net);
        require(net.bits == static_cast<std::uint32_t>(width), "template input width mismatch");
        if (external_inputs_.contains(input_net) && !net.value) {
            net.value = define(width, ExternalInput{input_net});
        }
        require(net.value.has_value() && net.emitted_drivers == net.drivers.size(),
                "net read before final driver");
        if (net.shared_bus && !net.settled) {
            require(early_bus_reads_.erase({action_.record_index, pin}) == 1,
                    "unbound net value read before shared bus settlement");
        }
        return *net.value;
    }

    ValueId read_device_pin(std::uint32_t pin, Width width) {
        require(input_port(pin).net > unconnected_net, "unsupported disconnected device input");
        return read_pin(pin, width);
    }

    std::uint32_t output_net(std::uint32_t pin) const {
        const auto& outputs = pins_.at(action_.record_index).out;
        require(outputs.contains(pin), "missing template output pin");
        return outputs.at(pin)->net;
    }

    void bind_output_boundary(std::uint32_t pin, ValueId value) {
        const auto node = output_boundaries_.extract({action_.record_index, pin});
        auto& definition = graph_.definitions.at(value.index);
        // A parent tail settles the child value without publishing a new pin value.
        if (definition.origin == action_) graph_.published_outputs.push_back({action_, pin, value});
        if (node) definition.boundary = node.mapped();
    }

    void publish(std::uint32_t pin, ValueId value) {
        const auto id = output_net(pin);
        auto& net = nets_.at(id);
        require(net.drivers.size() == 1 && net.emitted_drivers == 0, "unexpected shared output net");
        const auto width = graph_.definitions.at(value.index).width;
        if (net.bits == 2 && width == Width::u1 &&
            supports_unread_u2_u1_output(kind(action_.record_index), pin)) {
            const auto boundary = output_boundaries_.find({action_.record_index, pin});
            require(boundary != output_boundaries_.end() && boundary->second.closed() &&
                    net.readers.empty() && std::ranges::count(graph_.request.ports, id, &Port::net) == 1,
                    "U2 output carrying U1 requires a proven empty reader boundary");
            // A value published on the physical port must fit its declared width.
            value = define(Width::u2, Convert{value});
        } else {
            require(net.bits == static_cast<std::uint32_t>(width), "template output width mismatch");
        }
        net.value = value;
        ++net.emitted_drivers;
        bind_output_boundary(pin, value);
    }

    void settle_bus(std::uint32_t pin, Net& net) {
        require(!net.settled && net.value && net.and_value && net.emitted_drivers == net.drivers.size(),
                "shared bus tail before all contributions for net " + std::to_string(output_net(pin)));
        const auto conflict = define(Width::u1, UnsignedCompare{
            UnsignedRelation::greater, *net.value, *net.and_value});
        effect(Halt{}, conflict);
        define(Width::u1, UnsignedCompare{UnsignedRelation::greater_equal, *net.value, *net.and_value});
        bind_output_boundary(pin, *net.value);
        net.settled = true;
    }

    void contribute_guarded_drive(std::uint32_t pin, ValueId enable, ValueId data) {
        auto& net = nets_.at(output_net(pin));
        const auto width = static_cast<Width>(net.bits);
        require(graph_.definitions.at(data.index).width == width &&
                (net.shared_bus || (width == Width::u1 && net.drivers.size() > 1)) &&
                net.emitted_drivers < net.drivers.size(), "unverified guarded drive topology or width");
        if (net.shared_bus) {
            require(net.shared_bus->contributors.at(net.emitted_drivers) == action_.record_index,
                    "shared bus contributor order mismatch");
        }
        if (net.emitted_drivers == 0) {
            net.value = define(width, Constant{0});
            if (width == Width::u1) {
                net.and_value = define(width, Constant{1});
            } else {
                net.and_value = define(width, BitNot{*net.value});
            }
        }
        const auto update_or = define(width, Binary{BitOp::bit_or, *net.value, data});
        net.value = define(width, Select{enable, update_or, *net.value});
        const auto update_and = define(width, Binary{BitOp::bit_and, *net.and_value, data});
        net.and_value = define(width, Select{enable, update_and, *net.and_value});
        ++net.emitted_drivers;
    }

    void finish_guarded_drive(std::uint32_t pin) {
        auto& net = nets_.at(output_net(pin));
        if (net.shared_bus ? (net.shared_bus->tail_record == action_.record_index &&
                              net.shared_bus->tail_pin == pin)
                           : (net.emitted_drivers == net.drivers.size())) {
            settle_bus(pin, net);
        }
    }

    ValueId read_pure_pin(PureOp op, std::uint32_t pin, Width width) {
        const auto& input = input_port(pin);
        if (input.net == unconnected_net) {
            require(width == Width::u32, "unsupported disconnected pure input width");
            return define(width, Constant{0});
        }
        if (op == PureOp::mux && width == Width::u32 &&
            ((pin == 1 && input.bits == 64) || (pin == 2 && input.bits == 5))) {
            return define(width, Convert{read_pin(pin, static_cast<Width>(input.bits))});
        }
        return read_pin(pin, width);
    }

    void emit_pure(const PureRule& rule) {
        arity(rule.arity, 1);
        const auto op = rule.op;
        const auto output_bits = nets_.at(output_net(0)).bits;
        auto data_bits = output_bits;
        if (comparison(op)) {
            data_bits = std::max(input_port(0).bits, input_port(1).bits);
        }
        require(data_bits > 0 && std::ranges::find(rule.data_widths, data_bits) != rule.data_widths.end(),
                op == PureOp::mux ? "unsupported mux output width" :
                comparison(op) ? "template input width mismatch" : "template output width mismatch");
        const auto width = static_cast<Width>(data_bits);
        const auto read = [&](std::uint32_t pin) { return read_pure_pin(op, pin, width); };
        ValueId result{};
        switch (op) {
        case PureOp::zero:
        case PureOp::one:
            require(output_net(0) > unconnected_net, "unconnected bit constant output");
            result = define(width, Constant{static_cast<std::uint8_t>(op == PureOp::one)});
            break;
        case PureOp::invert:
            result = define(width, BitNot{read(0)});
            break;
        case PureOp::bit_and:
        case PureOp::bit_or:
        case PureOp::bit_nor:
        case PureOp::bit_xor: {
            const auto bit_op = op == PureOp::bit_and ? BitOp::bit_and :
                                op == PureOp::bit_xor ? BitOp::bit_xor : BitOp::bit_or;
            result = define(width, Binary{bit_op, read(0), read(1)});
            if (rule.arity == 3) result = define(width, Binary{bit_op, result, read(2)});
            if (op == PureOp::bit_nor) result = define(width, BitNot{result});
            break;
        }
        case PureOp::equal:
        case PureOp::less_unsigned:
            result = define(Width::u1, UnsignedCompare{
                op == PureOp::equal ? UnsignedRelation::equal : UnsignedRelation::less, read(0), read(1)});
            break;
        case PureOp::less_signed:
            result = define(Width::u1, SignedLess32{read(0), read(1)});
            break;
        case PureOp::mux:
            result = define(width, Select{read_pin(0, Width::u1), read(2), read(1)});
            break;
        }
        publish(0, result);
    }

    ValueId read_ram_pin(std::uint32_t pin, Width width) {
        const auto& port = input_port(pin);
        if (port.net == unconnected_net && port.bits == 0) return define(width, Constant{0});
        require(port.net > unconnected_net, "invalid RAM data input net");
        return read_pin(pin, width);
    }

    ValueId ram_offset(RamId ram) {
        const auto bits = input_port(1).bits;
        require(bits == 0 || bits == 8 || bits == 32, "unverified RAM address pin width");
        auto address = read_ram_pin(1, bits == 8 ? Width::u8 : Width::u32);
        if (bits == 8) address = define(Width::u32, Convert{address});
        return define(Width::u32, RamOffset{ram, address});
    }

    void emit_ram_load() {
        arity(3, 2);
        const auto index = action_.record_index;
        const RamId ram{ram_region(index).permanent_id};
        const auto width = static_cast<Width>(record(index).ram_port->value_bits);
        const auto offset = ram_offset(ram);
        effect(RamOffsetReplay{offset});
        const auto value = define(width, RamLoad{{ram, ram_versions_[ram]}, offset});
        const auto enable = read_ram_pin(0, Width::u1);
        contribute_guarded_drive(0, enable, value);
        effect(CacheWrite{{ram_caches_.at(index), {1}}, value});
        finish_guarded_drive(0);
    }

    void emit_ram_store() {
        arity(5, 1);
        const auto index = action_.record_index;
        const RamId ram{ram_region(index).permanent_id};
        require(record(index).ram_port->value_bits == 32, "unverified RAM store width");
        const auto enable = read_ram_pin(0, Width::u1);
        const auto offset = ram_offset(ram);
        const auto data = read_ram_pin(2, Width::u32);
        effect(RamCommit{{ram, ++ram_versions_[ram]}, offset, data}, enable);
    }

    void emit_switch(Kind kind) {
        arity(2, 1);
        const auto width = static_cast<Width>(nets_.at(output_net(0)).bits);
        const auto data_width = static_cast<Width>(input_port(1).bits);
        require(kind == Kind::switch_bit ? width == Width::u1 && data_width == Width::u1
                                        : width != Width::u1,
                "switch width disagrees with kind");
        const auto enable = read_pin(0, Width::u1);
        auto data = read_pin(1, data_width);
        if (data_width != width) data = define(width, Convert{data});
        contribute_guarded_drive(0, enable, data);
        finish_guarded_drive(0);
    }

    void emit_projected_guarded_drive() {
        arity(1, 1);
        const auto bound = projected_drives_.find(action_.record_index);
        require(bound != projected_drives_.end() && nets_.at(output_net(0)).shared_bus,
                "unbound projected guarded drive");
        const auto enable = read_pin(0, Width::u1);
        const auto data = define(Width::u32, Input{bound->second->data_input_offset});
        contribute_guarded_drive(0, enable, data);
        // Cache the evaluated data even if this contribution is disabled.
        effect(CacheWrite{{bound->second->cache, {1}}, data});
        finish_guarded_drive(0);
    }

    void emit_cc_input_buffer() {
        arity(1, 1);
        const auto& input = input_port(0);
        const auto output_bits = nets_.at(output_net(0)).bits;
        const auto width = static_cast<Width>(output_bits);
        const auto diagnostic = "unsupported input buffer widths at record " + std::to_string(action_.record_index);
        if (input.net == unconnected_net) {
            require(output_bits == 1 || output_bits == 32, diagnostic);
            publish(0, define(width, Constant{0}));
            return;
        }
        const bool same_width = input.bits == output_bits &&
            (input.bits == 1 || input.bits == 3 || input.bits == 8 || input.bits == 32);
        const bool widen = output_bits == 32 && (input.bits == 1 || input.bits == 3);
        require(same_width || widen, diagnostic);
        publish(0, define(width, Convert{read_pin(0, static_cast<Width>(input.bits))}));
    }

    void emit_saved_static_indexer(const ComponentRecord& component) {
        arity(1, 1);
        const auto& fields = component.static_indexer;
        require(fields && fields->config_length == 1, "unsupported saved static indexer record fields");
        const auto offset = saved_static_indexers_.find(component.index);
        require(offset != saved_static_indexers_.end(), "unbound saved static indexer offset");
        const auto& data = input_port(0);
        const auto out_net = output_net(0);
        require(data.net > unconnected_net && out_net > unconnected_net && data.net != out_net &&
                nets_.at(data.net).drivers.size() <= 1 &&
                nets_.at(out_net).bits == fields->output_bits, "unsupported saved static indexer shape");
        const auto input_width = static_cast<Width>(data.bits);
        const auto output_width = static_cast<Width>(nets_.at(out_net).bits);
        // The reviewed generator clamps the signed saved offset before selecting the shift direction.
        constexpr std::int64_t limit = 64;
        const auto lsb = std::clamp(offset->second, -limit, limit);
        auto value = read_pin(0, input_width);
        if (lsb > 0) {
            value = define(input_width, ConstantShift{ShiftDirection::right, value, static_cast<std::uint8_t>(lsb)});
        }
        value = define(output_width, Convert{value});
        if (lsb < 0) {
            value = define(output_width, ConstantShift{ShiftDirection::left, value, static_cast<std::uint8_t>(-lsb)});
        }
        publish(0, value);
    }

    void emit_config_pin_static_indexer(const ComponentRecord& component) {
        arity(3, 1);
        const auto& fields = component.static_indexer;
        require(fields && fields->config_length == 0 && fields->config_payload == 0,
                "unsupported static indexer record fields");
        const auto& data = input_port(0);
        const auto& width_pin = input_port(1);
        const auto& offset = input_port(2);
        const auto out_net = output_net(0);
        require(data.net > unconnected_net && out_net > unconnected_net && width_pin.net > unconnected_net &&
                data.net != out_net && data.net != width_pin.net && out_net != width_pin.net &&
                nets_.at(out_net).bits == fields->output_bits && width_pin.bits == fields->output_bits,
                "unsupported static indexer port roles or output width");
        const auto truncation = static_indexer_truncation_width(fields->output_bits);
        const bool extract = data.bits == 32 && fields->output_bits == 1 &&
                             offset.net > unconnected_net && offset.net != data.net && offset.net != out_net &&
                             offset.net != width_pin.net && offset.bits >= 2 && offset.bits <= 4;
        require(extract || (data.bits == 64 && truncation && offset.net == unconnected_net && offset.bits == 0),
                "unsupported static indexer shape");
        const auto input = read_pin(0, extract ? Width::u32 : Width::u64);
        if (extract) {
            publish(0, define(Width::u1, ExtractBits{input, static_cast<std::uint8_t>(offset.bits)}));
        } else {
            publish(0, define(*truncation, Convert{input}));
        }
    }

    std::int64_t saved_constant_setting(std::uint32_t index) const {
        const auto setting = saved_constants_.find(index);
        require(setting != saved_constants_.end(), "unbound saved constant setting");
        return setting->second;
    }

    void emit_constant(const ComponentRecord& component) {
        arity(0, 1);
        const auto net = output_net(0);
        const auto& fields = component.constant;
        require(fields && fields->config_length == 1 && net > unconnected_net &&
                fields->word_size == nets_.at(net).bits, "unsupported saved constant fields or output width");
        const auto bits = nets_.at(net).bits;
        auto value = static_cast<std::uint64_t>(saved_constant_setting(component.index));
        if (bits < 64) value &= (std::uint64_t{1} << bits) - 1;
        publish(0, define(static_cast<Width>(bits), Constant{value}));
    }

    void emit_static_value(const ComponentRecord& component) {
        arity(0, 2);
        const auto net = output_net(0);
        const auto out = pins_.at(component.index).out.find(1);
        require(out != pins_.at(component.index).out.end(), "missing static value shape pin");
        const auto& shape = *out->second;
        const auto setting = saved_constant_setting(component.index);
        require(component.constant && component.constant->config_length == 1 &&
                net > unconnected_net && nets_.at(net).bits == 64 &&
                shape.net > unconnected_net && !nets_.contains(shape.net) &&
                is_unsigned_value_width(shape.bits) && setting == shape.bits,
                "unsupported static value publication or shape pin");
        publish(0, define(Width::u64, Constant{static_cast<std::uint64_t>(setting)}));
    }

    ValueId read_packing_lane(std::uint32_t pin, std::uint32_t lane_bits) {
        const auto& port = input_port(pin);
        const auto width = static_cast<Width>(lane_bits);
        if (port.net == unconnected_net) return define(width, Constant{0});
        const auto value = read_pin(pin, static_cast<Width>(port.bits));
        return port.bits == lane_bits ? value : define(width, Convert{value});
    }

    void emit_packing(Kind kind, PackingShape shape) {
        const auto diagnostic = "unsupported packing widths at record " + std::to_string(action_.record_index);
        if (shape.split) {
            arity(1, shape.lanes);
            const auto bits = input_port(0).bits;
            const auto word_bits = shape.lanes * shape.lane_bits;
            const bool reviewed_conversion = (kind == Kind::splitter_bit_2 && bits == 3) ||
                (kind == Kind::splitter_bit_4 && (bits == 3 || bits == 32)) ||
                (kind == Kind::splitter_word_4 && bits == 0);
            require(bits == word_bits || reviewed_conversion, diagnostic);
            for (std::uint32_t pin = 0; pin < shape.lanes; ++pin) {
                const auto& net = nets_.at(output_net(pin));
                if (kind == Kind::splitter_bit_4 && pin == 3 && net.bits == 2) {
                    const auto boundary = output_boundaries_.find({action_.record_index, pin});
                    require(!net.shared_bus && boundary != output_boundaries_.end() &&
                            boundary->second.closed() && net.readers.empty(),
                            "U2 splitter output requires a direct net with a proven empty reader boundary");
                } else {
                    require(net.bits == shape.lane_bits, diagnostic);
                }
            }
            const auto word = read_packing_lane(0, word_bits);
            for (std::uint32_t pin = 0; pin < shape.lanes; ++pin) {
                auto lane = define(static_cast<Width>(shape.lane_bits),
                                   ExtractBits{word, static_cast<std::uint8_t>(pin * shape.lane_bits)});
                const auto published_bits = nets_.at(output_net(pin)).bits;
                // The unused U2 allocation still publishes only one bit in run and refresh.
                if (published_bits != shape.lane_bits) {
                    lane = define(static_cast<Width>(published_bits), Convert{lane});
                }
                publish(pin, lane);
            }
            return;
        }
        arity(shape.lanes, 1);
        std::uint32_t bits = 0;
        Concatenate concatenate;
        for (std::uint32_t pin = 0; pin < shape.lanes; ++pin) {
            const auto& port = input_port(pin);
            const auto lane_bits = shape.lane_bits != 0 ? shape.lane_bits : port.bits;
            // A disconnected concatenator pin contributes zero bits. A maker reserves its fixed lane.
            if (lane_bits == 0) continue;
            require(port.bits == lane_bits ||
                    (kind == Kind::maker_word_4 && (port.bits == 1 || port.bits == 0)), diagnostic);
            bits += lane_bits;
            concatenate.low_to_high.push_back(read_packing_lane(pin, lane_bits));
        }
        require(bits == nets_.at(output_net(0)).bits && concatenate.low_to_high.size() >= 2, diagnostic);
        publish(0, define(static_cast<Width>(bits), std::move(concatenate)));
    }

    void emit_probe(Kind kind) {
        const bool assembly = kind == Kind::probe_wire_asm;
        arity(assembly ? 2 : 1, 0);
        const auto& data = input_port(0);
        const bool width = kind == Kind::probe_wire_bit ? data.bits == 1 :
            assembly ? data.bits == 32 : (data.bits == 4 || data.bits == 32);
        require(data.net > unconnected_net && width, "unsupported probe data input");
        if (assembly) {
            const auto& config = input_port(1);
            require(config.net == unconnected_net && config.bits == 0,
                    "unsupported assembly probe configuration input");
        }
    }

    void emit_static_eval(const ComponentRecord& component) {
        arity(2, 2);
        for (const auto pin : {0u, 1u}) {
            const auto& input = input_port(pin);
            require(input.net == unconnected_net && input.bits == 0,
                    "unsupported static eval connected input");
        }
        const auto net = output_net(0);
        require(pins_.at(component.index).out.contains(1), "missing static eval shape pin");
        const auto& shape = *pins_.at(component.index).out.at(1);
        const auto& fields = component.constant;
        // The reviewed generator formats record +0xe0 as the U64 value.
        require(fields && fields->config_length == 1 && fields->word_size == 1 &&
                net > unconnected_net && nets_.at(net).bits == 64 &&
                shape.net > unconnected_net && !nets_.contains(shape.net) && shape.bits == fields->word_size,
                "unsupported static eval publication or shape pin");
        publish(0, define(Width::u64, Constant{static_cast<std::uint64_t>(fields->word_size)}));
    }

    void emit_add_word() {
        arity(3, 2);
        const auto lhs = define(Width::u33, Convert{read_pin(0, Width::u32)});
        const auto rhs = define(Width::u33, Convert{read_pin(1, Width::u32)});
        const auto carry = disconnected_add_carry(Kind::add_word, input_port(2))
            ? define(Width::u33, Constant{0})
            : define(Width::u33, Convert{read_pin(2, Width::u1)});
        const auto pair = define(Width::u33, Binary{BitOp::add, lhs, rhs});
        const auto sum = define(Width::u33, Binary{BitOp::add, pair, carry});
        publish(0, define(Width::u32, Convert{sum}));
        publish(1, define(Width::u1, ExtractBits{sum, 32}));
    }

    void emit_decoder(Kind component_kind) {
        const bool has_inhibit = component_kind == Kind::decoder_3;
        const auto outputs = has_inhibit ? 8u : 4u;
        arity(has_inhibit ? 2 : 1, outputs);
        auto address = read_pin(0, has_inhibit ? Width::u3 : Width::u2);
        if (has_inhibit) {
            const auto inhibit = read_pin(1, Width::u1);
            const auto disabled = define(Width::u8, Constant{8});
            const auto data = define(Width::u8, Convert{address});
            address = define(Width::u8, Select{inhibit, disabled, data});
        }
        const auto width = has_inhibit ? Width::u8 : Width::u2;
        for (std::uint8_t pin = 0; pin < outputs; ++pin) {
            const auto match = define(width, Constant{pin});
            publish(pin, define(Width::u1, UnsignedCompare{UnsignedRelation::equal, address, match}));
        }
    }

    void emit_action() {
        const auto record = action_.record_index;
        const auto component_kind = kind(record);
        if (const auto shape = packing_shape(component_kind)) {
            emit_packing(component_kind, *shape);
            return;
        }
        if (const auto* rule = pure_rule(component_kind)) {
            emit_pure(*rule);
            return;
        }
        switch (component_kind) {
        case Kind::add_word:
            emit_add_word();
            return;
        case Kind::mul_word:
            arity(2, 1);
            publish(0, define(Width::u64, Binary{BitOp::multiply,
                                               read_pin(0, Width::u64), read_pin(1, Width::u64)}));
            return;
        case Kind::decoder_2:
        case Kind::decoder_3:
            emit_decoder(component_kind);
            return;
        case Kind::halt: {
            arity(1, 0);
            const auto& pin = input_port(0);
            const auto guard = pin.net == unconnected_net && pin.bits == 0
                             ? define(Width::u1, Constant{0}) : read_device_pin(0, Width::u1);
            const auto message_index = graph_.halt_messages.size();
            graph_.halt_messages.push_back(device_binding<HaltMessageBinding>().message);
            effect(DiagnosticHalt{message_index}, guard);
            return;
        }
        case Kind::time: {
            arity(0, 1);
            (void)device_binding<TimeBinding>();
            const auto update = effect(TimeAdvance{});
            publish(0, define(Width::u64, DeviceResult{update, DeviceField::time}));
            return;
        }
        case Kind::keyboard: {
            arity(1, 3);
            const auto cache = device_binding<CoordinateKeyboardBinding>().cache;
            const auto read = effect(KeyboardRead{read_device_pin(0, Width::u1), {cache, {1}}});
            publish(0, define(Width::u1, DeviceResult{read, DeviceField::keyboard_pending}));
            publish(1, define(Width::u1, DeviceResult{read, DeviceField::keyboard_down}));
            publish(2, define(Width::u8, DeviceResult{read, DeviceField::keyboard_key}));
            return;
        }
        case Kind::screen: {
            arity(3, 0);
            const auto base = device_binding<ScreenBankBinding>().byte_offset;
            const auto enable = read_device_pin(0, Width::u1);
            const auto row = read_device_pin(1, Width::u8);
            const auto pixels = read_device_pin(2, Width::u24);
            effect(ScreenWrite{base, row, pixels}, enable);
            return;
        }
        case Kind::none:
            arity(0, 0);
            require(this->record(record).permanent_id == 0, "unsupported empty record");
            return;
        case Kind::constant:
            emit_constant(this->record(record));
            return;
        case Kind::static_value:
            emit_static_value(this->record(record));
            return;
        case Kind::switch_bit:
        case Kind::switch_word:
            emit_switch(kind(record));
            return;
        case Kind::load_port:
            if (projected_drives_.contains(record)) emit_projected_guarded_drive();
            else emit_ram_load();
            return;
        case Kind::store_port:
            emit_ram_store();
            return;
        case Kind::ram:
            arity(0, 0);
            require(this->record(record).ram_region.has_value(), "unbound RAM region");
            return;
        case Kind::probe_wire_bit:
        case Kind::probe_wire_word:
        case Kind::probe_wire_asm:
            emit_probe(component_kind);
            return;
        case Kind::static_eval:
            emit_static_eval(this->record(record));
            return;
        case Kind::custom:
            emit_parent();
            return;
        case Kind::cc_input_buffer:
            emit_cc_input_buffer();
            return;
        case Kind::static_indexer:
            emit_saved_static_indexer(this->record(record));
            return;
        case Kind::static_indexer_config:
            emit_config_pin_static_indexer(this->record(record));
            return;
        case Kind::lsl_word:
        case Kind::lsr_word:
        case Kind::asr_word: {
            arity(2, 1);
            const auto gate = kind(record);
            const auto op = gate == Kind::lsl_word ? ShiftOp::logical_left :
                            gate == Kind::lsr_word ? ShiftOp::logical_right : ShiftOp::arithmetic_right;
            publish(0, define(Width::u32, WordShift{op, read_pin(0, Width::u32), read_pin(1, Width::u32)}));
            return;
        }
        case Kind::neg_word:
            arity(1, 1);
            publish(0, define(Width::u32, UnsignedNegate{read_pin(0, Width::u32)}));
            return;
        case Kind::div_word:
        case Kind::mod_word: {
            arity(2, 1);
            const auto op = kind(record) == Kind::div_word ? DivModOp::quotient : DivModOp::remainder;
            publish(0, define(Width::u32, UnsignedDivMod{op, read_pin(0, Width::u32), read_pin(1, Width::u32)}));
            return;
        }
        case Kind::delay_line_bit:
        case Kind::delay_line_word:
        case Kind::register_word: {
            const auto bound = state_pairs_.find(record);
            require(bound != state_pairs_.end(), "unbound state record");
            const auto& [pair, width] = bound->second;
            if (action_.phase == Phase::early) {
                arity(0, 1);
                const auto old = define(width, StateRead{{pair.state, {0}}});
                effect(CacheWrite{{pair.cache, {1}}, old});
                publish(0, old);
            } else if (kind(record) == Kind::register_word) {
                arity(2, 0);
                const auto enable = read_pin(0, Width::u1);
                effect(StateWrite{{pair.state, {1}}, read_pin(1, width)}, enable);
            } else {
                arity(1, 0);
                effect(StateWrite{{pair.state, {1}}, read_pin(0, width)});
            }
            return;
        }
        case Kind::level_input_1_pin:
        case Kind::level_input_word: {
            arity(0, 1);
            const auto binding = level_inputs_.find(record);
            require(binding != level_inputs_.end(), "unbound level input record");
            const auto width = kind(record) == Kind::level_input_1_pin ? Width::u1 : Width::u8;
            const auto value = define(width, LevelInput{binding->second.field});
            publish(0, value);
            effect(ReplayWrite{binding->second.replay_index, value});
            return;
        }
        case Kind::level_output_word:
            require(bindings_.level_output && record == bindings_.level_output->record_index,
                    "unbound level output record");
            arity(1, 0);
            effect(LevelOutput{read_pin(0, Width::u8), define(Width::u1, Constant{0})});
            return;
        default:
            throw RunPlanError("unsupported record kind at record " + std::to_string(record));
        }
    }

    const RunTemplateBindings& bindings_;
    std::map<std::uint32_t, BoundStatePair> state_pairs_;

    std::map<std::uint32_t, StateSlotId> ram_caches_;
    std::map<RamId, std::uint32_t> ram_versions_;
    std::map<std::uint32_t, RamId> ram_links_;
    std::set<std::uint32_t> ram_store_outputs_;
    std::set<std::uint32_t> ram_load_links_;
    std::map<std::uint32_t, LevelInputBinding> level_inputs_;
    std::map<std::uint32_t, std::int64_t> saved_static_indexers_;
    std::map<std::uint32_t, const ParentActionBinding*> parents_;
    std::map<std::uint32_t, std::int64_t> saved_constants_;
    std::map<std::uint32_t, const ProjectedGuardedDriveBinding*> projected_drives_;
    std::set<std::pair<std::uint32_t, std::uint32_t>> early_bus_reads_;
    std::map<std::uint32_t, const RunDeviceBinding*> devices_;
    std::map<std::pair<std::uint32_t, std::uint32_t>, BoundaryReaders> output_boundaries_;
    SemanticGraph graph_;
    std::map<std::uint32_t, ComponentRecord> records_;
    std::map<std::uint32_t, Pins> pins_;
    std::map<std::uint32_t, Net> nets_;
    std::set<std::uint32_t> external_inputs_;
    Action action_{};
};

}  // namespace

SemanticGraph build_run_graph(PreparedRequest request, const RunTemplateBindings& bindings) {
    return RunTemplates(std::move(request), bindings).build();
}

}  // namespace tc::si
