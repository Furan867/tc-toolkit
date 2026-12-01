#include "run_templates.hh"

#include <algorithm>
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
    nor_bit = 9, xor_bit = 10, switch_bit = 12,
    maker_bit_8 = 16, splitter_bit_8 = 17, neg_word = 29, div_word = 32, mux = 42, delay_line_word = 55,
    level_input_1_pin = 60, level_input_word = 61, level_output_word = 69, mod_word = 108,
};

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
};

struct Pins {
    std::map<std::uint32_t, std::uint32_t> in;
    std::map<std::uint32_t, std::uint32_t> out;
};

struct BoundDelay {
    const DelayBinding& binding;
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
        bind_delays();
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
        for (const auto& port : graph_.request.ports) {
            require(pins_.contains(port.record_index), "port references unknown record");
            require(port.direction == PortDirection::input || port.direction == PortDirection::output,
                    "unsupported port direction");
            auto& pins = pins_.at(port.record_index);
            auto& net = nets_[port.net];
            require(port.bits == 1 || port.bits == 8 || port.bits == 32, "unsupported net width");
            if (net.bits == 0) net.bits = port.bits;
            require(net.bits == port.bits, "inconsistent net width");
            const bool output = port.direction == PortDirection::output;
            auto& endpoints = output ? net.drivers : net.readers;
            auto& pin_map = output ? pins.out : pins.in;
            require(pin_map.emplace(port.pin, port.net).second, "duplicate port binding");
            endpoints.push_back(port.record_index);
        }
        for (const auto& [id, net] : nets_) {
            require(!net.drivers.empty() && !net.readers.empty(), "net missing driver or reader");
            if (net.drivers.size() > 1) {
                require(net.bits == 1 && std::ranges::all_of(net.drivers, [&](auto record) {
                    return kind(record) == Kind::switch_bit;
                }), "unverified shared net drivers");
            }
        }
    }

    SemanticGraph build() {
        std::set<std::uint32_t> observed;
        for (const Action& action : graph_.request.actions) {
            require(observed.insert(action.record_index).second, "unexpected repeated action");
            const auto delay = delays_.find(action.record_index);
            const bool late = delay != delays_.end() && action.record_index == delay->second.binding.late_record;
            require(action.phase == (late ? Phase::late : Phase::early), "unsupported action phase");
            if (late) {
                require(observed.contains(delay->second.binding.early_record), "delay late action precedes its early action");
            }
            action_ = action;
            emit_action();
        }
        require(observed.size() == records_.size(), "actions do not cover records");
        for (const auto& [id, net] : nets_) {
            require(net.emitted_drivers == net.drivers.size(), "unemitted net driver");
        }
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

    void bind_delays() {
        std::map<StateSlotId, Width> unbound_slots;
        for (const auto& slot : graph_.request.state_slots) {
            require(unbound_slots.emplace(slot.id, slot.width).second, "duplicate state slot id");
        }
        for (const auto& delay : bindings_.delays) {
            const auto early_id = record(delay.early_record).permanent_id;
            require(kind(delay.early_record) == Kind::delay_line_word &&
                    kind(delay.late_record) == Kind::delay_line_word &&
                    early_id > 0 && record(delay.late_record).permanent_id == -early_id,
                    "unpaired delay records");
            const auto state = unbound_slots.extract(delay.state);
            const auto cache = unbound_slots.extract(delay.cache);
            require(state && cache, "unknown or reused delay slot");
            const Width width = state.mapped();
            require((width == Width::u8 || width == Width::u32) && cache.mapped() == width,
                    "unsupported or mismatched delay slot widths");
            require(delays_.emplace(delay.early_record, BoundDelay{delay, width}).second &&
                    delays_.emplace(delay.late_record, BoundDelay{delay, width}).second,
                    "reused delay record");
        }
        require(unbound_slots.empty(), "unbound state slots");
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

    void effect(EffectOp op, std::optional<ValueId> guard = {}) {
        const EffectId id{static_cast<std::uint32_t>(graph_.effects.size())};
        graph_.effects.push_back({id, action_, guard, std::move(op)});
        graph_.original_order.push_back(id);
    }

    ValueId read_pin(std::uint32_t pin, Width width) const {
        const auto& inputs = pins_.at(action_.record_index).in;
        require(inputs.contains(pin), "missing template input pin");
        const auto& net = nets_.at(inputs.at(pin));
        require(net.value.has_value() && net.emitted_drivers == net.drivers.size(),
                "net read before final driver");
        require(net.bits == static_cast<std::uint32_t>(width), "template input width mismatch");
        return *net.value;
    }

    std::uint32_t output_net(std::uint32_t pin) const {
        const auto& outputs = pins_.at(action_.record_index).out;
        require(outputs.contains(pin), "missing template output pin");
        return outputs.at(pin);
    }

    void bind_output_boundary(std::uint32_t pin, ValueId value) {
        const auto node = output_boundaries_.extract({action_.record_index, pin});
        if (node) graph_.definitions.at(value.index).boundary = node.mapped();
    }

    void publish(std::uint32_t pin, ValueId value) {
        auto& net = nets_.at(output_net(pin));
        require(net.drivers.size() == 1 && net.emitted_drivers == 0, "unexpected shared output net");
        require(net.bits == static_cast<std::uint32_t>(graph_.definitions.at(value.index).width),
                "template output width mismatch");
        net.value = value;
        ++net.emitted_drivers;
        bind_output_boundary(pin, value);
    }

    void emit_switch() {
        arity(2, 1);
        const auto enable = read_pin(0, Width::u1);
        const auto data = read_pin(1, Width::u1);
        auto& net = nets_.at(output_net(0));
        require(net.drivers.size() > 1 && net.emitted_drivers < net.drivers.size(),
                "unverified switch topology");
        if (net.emitted_drivers == 0) {
            net.value = define(Width::u1, Constant{0});
            net.and_value = define(Width::u1, Constant{1});
        }
        const auto update_or = define(Width::u1, Binary{BitOp::bit_or, *net.value, data});
        net.value = define(Width::u1, Select{enable, update_or, *net.value});
        const auto update_and = define(Width::u1, Binary{BitOp::bit_and, *net.and_value, data});
        net.and_value = define(Width::u1, Select{enable, update_and, *net.and_value});
        if (++net.emitted_drivers == net.drivers.size()) {
            const auto conflict = define(Width::u1, UnsignedCompare{
                UnsignedRelation::greater, *net.value, *net.and_value});
            effect(Halt{}, conflict);
            define(Width::u1, UnsignedCompare{UnsignedRelation::greater_equal, *net.value, *net.and_value});
            bind_output_boundary(0, *net.value);
        }
    }

    ValueId define_bit_pair(BitOp op) {
        return define(Width::u1, Binary{op, read_pin(0, Width::u1), read_pin(1, Width::u1)});
    }

    void emit_action() {
        const auto record = action_.record_index;
        switch (kind(record)) {
        case Kind::none:
            arity(0, 0);
            require(this->record(record).permanent_id == 0, "unsupported empty record");
            return;
        case Kind::off:
            arity(0, 1);
            publish(0, define(Width::u1, Constant{0}));
            return;
        case Kind::on:
            arity(0, 1);
            publish(0, define(Width::u1, Constant{1}));
            return;
        case Kind::not_bit:
            arity(1, 1);
            publish(0, define(Width::u1, BitNot{read_pin(0, Width::u1)}));
            return;
        case Kind::and_bit:
            arity(2, 1);
            publish(0, define_bit_pair(BitOp::bit_and));
            return;
        case Kind::or_bit:
            arity(2, 1);
            publish(0, define_bit_pair(BitOp::bit_or));
            return;
        case Kind::or_3_bit: {
            arity(3, 1);
            const auto first_pair = define_bit_pair(BitOp::bit_or);
            publish(0, define(Width::u1, Binary{BitOp::bit_or, first_pair, read_pin(2, Width::u1)}));
            return;
        }
        case Kind::nor_bit: {
            arity(2, 1);
            const auto either = define_bit_pair(BitOp::bit_or);
            publish(0, define(Width::u1, BitNot{either}));
            return;
        }
        case Kind::xor_bit:
            arity(2, 1);
            publish(0, define(Width::u1, Binary{
                BitOp::bit_xor, read_pin(0, Width::u1), read_pin(1, Width::u1)}));
            return;
        case Kind::switch_bit:
            emit_switch();
            return;
        case Kind::maker_bit_8: {
            arity(8, 1);
            PackByte pack{};
            for (std::uint32_t pin = 0; pin < pack.bits.size(); ++pin) {
                pack.bits[pin] = read_pin(pin, Width::u1);
            }
            publish(0, define(Width::u8, pack));
            return;
        }
        case Kind::splitter_bit_8: {
            arity(1, 8);
            const auto byte = read_pin(0, Width::u8);
            for (std::uint8_t bit = 0; bit < 8; ++bit) {
                publish(bit, define(Width::u1, ExtractBit{byte, bit}));
            }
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
        case Kind::mux: {
            arity(3, 1);
            const auto bits = nets_.at(output_net(0)).bits;
            require(bits == 8 || bits == 32, "unsupported mux output width");
            const auto width = static_cast<Width>(bits);
            publish(0, define(width, Select{read_pin(0, Width::u1), read_pin(2, width), read_pin(1, width)}));
            return;
        }
        case Kind::delay_line_word: {
            const auto bound = delays_.find(record);
            require(bound != delays_.end(), "unbound delay record");
            const auto& [delay, width] = bound->second;
            if (action_.phase == Phase::early) {
                arity(0, 1);
                const auto old = define(width, StateRead{{delay.state, {0}}});
                effect(CacheWrite{{delay.cache, {1}}, old});
                publish(0, old);
            } else {
                arity(1, 0);
                effect(StateWrite{{delay.state, {1}}, read_pin(0, width)});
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
        }
        throw RunPlanError("unsupported record kind at record " + std::to_string(record));
    }

    const RunTemplateBindings& bindings_;
    std::map<std::uint32_t, BoundDelay> delays_;
    std::map<std::uint32_t, LevelInputBinding> level_inputs_;
    std::map<std::pair<std::uint32_t, std::uint32_t>, BoundaryReaders> output_boundaries_;
    SemanticGraph graph_;
    std::map<std::uint32_t, ComponentRecord> records_;
    std::map<std::uint32_t, Pins> pins_;
    std::map<std::uint32_t, Net> nets_;
    Action action_{};
};

}  // namespace

SemanticGraph build_run_graph(PreparedRequest request, const RunTemplateBindings& bindings) {
    return RunTemplates(std::move(request), bindings).build();
}

}  // namespace tc::si
