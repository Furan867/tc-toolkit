#include "run_plan.hh"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <ranges>
#include <set>
#include <string_view>
#include <utility>

namespace tc::si {
namespace {

// These record kind codes are bound to the archive adapter's reviewed build.
enum class Kind : std::uint32_t {
    none = 0, on = 2, not_bit = 3, xor_bit = 10, switch_bit = 12,
    maker_bit_8 = 16, splitter_bit_8 = 17, mux = 42, delay_line_word = 55,
    level_input_1_pin = 60, level_input_word = 61, level_output_word = 69,
};

struct InputMapping {
    std::uint32_t record;
    LevelInputField field;
    std::uint32_t replay;
};

struct DelayMapping {
    std::uint32_t early_record;
    std::uint32_t late_record;
    StateSlotId state;
    StateSlotId cache;
};

struct RunInput {
    PreparedRequest request;
    std::array<InputMapping, 2> inputs;
    std::uint32_t level_output_record;
    DelayMapping delay;
    std::uint32_t pack_record;
    bool pack_readers_known;
};

void require(bool condition, std::string_view message) {
    if (!condition) throw RunPlanError(std::string(message));
}

template<class... Fields>
void read(std::istream& in, Fields&... fields) {
    require(static_cast<bool>((in >> ... >> fields)), "incomplete PreparedRequest field");
}

void expect(std::istream& in, std::string_view label) {
    std::string token;
    read(in, token);
    require(token == label, "unexpected PreparedRequest field: " + token);
}

std::uint32_t count(std::istream& in, std::string_view label, std::uint32_t limit) {
    expect(in, label);
    std::uint32_t entries;
    read(in, entries);
    require(entries <= limit, "PreparedRequest count exceeds format limit");
    return entries;
}

RunInput read_request(std::istream& in) {
    expect(in, "prepared_run");
    std::string version;
    read(in, version);
    require(version == "1", "unsupported PreparedRequest format version");
    RunInput input{};
    auto& request = input.request;
    auto& id = request.identity;
    expect(in, "identity");
    read(in, id.build, id.board, id.session, id.pid, id.request_index, id.source_sha256);
    expect(in, "observed_region");
    request.action_order_evidence = ActionOrderEvidence::observed_region;
    request.records.resize(count(in, "records", 256));
    for (auto& record : request.records) read(in, record.index, record.kind, record.permanent_id);
    request.ports.resize(count(in, "ports", 2048));
    for (auto& port : request.ports) {
        std::string direction;
        read(in, port.record_index, direction, port.pin, port.net, port.bits);
        require(direction == "in" || direction == "out", "unsupported port direction");
        port.direction = direction == "in" ? PortDirection::input : PortDirection::output;
    }
    request.state_slots.resize(count(in, "slots", 2));
    for (auto& slot : request.state_slots) {
        read(in, slot.id.index, slot.byte_offset);
        slot.width = Width::u8;
    }
    request.actions.resize(count(in, "actions", 256));
    for (auto& action : request.actions) {
        std::string phase;
        read(in, action.record_index, phase);
        require(phase == "early" || phase == "late", "unsupported phase");
        action.phase = phase == "early" ? Phase::early : Phase::late;
    }
    expect(in, "level_set");
    input.inputs[0].field = LevelInputField::set;
    read(in, input.inputs[0].record, input.inputs[0].replay);
    expect(in, "level_value");
    input.inputs[1].field = LevelInputField::value;
    read(in, input.inputs[1].record, input.inputs[1].replay);
    expect(in, "level_output");
    read(in, input.level_output_record);
    expect(in, "delay");
    read(in, input.delay.early_record, input.delay.late_record,
         input.delay.state.index, input.delay.cache.index);
    expect(in, "demand_pack");
    read(in, input.pack_record, input.pack_readers_known);
    expect(in, "end");
    std::string extra;
    require(!(in >> extra) && in.eof(), "trailing PreparedRequest data");
    return input;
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

class RunTemplates {
public:
    explicit RunTemplates(RunInput input) : input_(std::move(input)) {
        graph_.request = std::move(input_.request);
        for (const auto& record : graph_.request.records) {
            require(records_.emplace(record.index, record).second, "duplicate record");
            pins_.try_emplace(record.index);
        }
        const auto& delay = input_.delay;
        const auto& early = records_.at(delay.early_record);
        const auto& late = records_.at(delay.late_record);
        require(early.kind == late.kind && early.kind == static_cast<std::uint32_t>(Kind::delay_line_word) &&
                early.permanent_id > 0 && late.permanent_id == -early.permanent_id &&
                delay.state != delay.cache && graph_.request.state_slots.size() == 2,
                "unpaired delay records or aliased slots");
        require(input_.inputs[0].record != input_.inputs[1].record &&
                input_.inputs[0].replay != input_.inputs[1].replay, "aliased level input binding");
        for (const auto& port : graph_.request.ports) {
            auto& pins = pins_.at(port.record_index);
            auto& net = nets_[port.net];
            require(port.bits == 1 || port.bits == 8, "unsupported net width");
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
            require(observed.insert(action.record_index).second, "unexpected repeated observed action");
            require(action.phase == (action.record_index == input_.delay.late_record ? Phase::late : Phase::early),
                    "unsupported action phase");
            action_ = action;
            const auto start = graph_.original_order.size();
            emit_action();
            if (start == graph_.original_order.size()) std::cout << "EMPTY " << action.record_index << '\n';
        }
        require(observed.size() == records_.size(), "observed actions do not cover records");
        for (const auto& [id, net] : nets_) {
            require(net.emitted_drivers == net.drivers.size(), "unemitted net driver");
        }
        require(pack_.has_value(), "demand pack binding did not resolve");
        return std::move(graph_);
    }

    ValueId pack() const { return pack_.value(); }

private:
    Kind kind(std::uint32_t record) const { return static_cast<Kind>(records_.at(record).kind); }

    void arity(std::size_t inputs, std::size_t outputs) const {
        const auto& pins = pins_.at(action_.record_index);
        require(pins.in.size() == inputs && pins.out.size() == outputs,
                "unsupported port arity at record " + std::to_string(action_.record_index));
    }

    ValueId define(Width width, ValueOp op, BoundaryReaders boundary = {}) {
        const ValueId id{static_cast<std::uint32_t>(graph_.definitions.size())};
        graph_.definitions.push_back({id, action_, width, std::move(op), std::move(boundary)});
        graph_.original_order.push_back(id);
        return id;
    }

    void effect(EffectOp op, std::optional<ValueId> guard = {}) {
        const EffectId id{static_cast<std::uint32_t>(graph_.effects.size())};
        graph_.effects.push_back({id, action_, guard, std::move(op)});
        graph_.original_order.push_back(id);
    }

    ValueId read_pin(std::uint32_t pin, Width width) const {
        const auto& net = nets_.at(pins_.at(action_.record_index).in.at(pin));
        require(net.value.has_value() && net.emitted_drivers == net.drivers.size(),
                "net read before final driver");
        require(net.bits == (width == Width::u1 ? 1u : 8u), "template input width mismatch");
        return *net.value;
    }

    std::uint32_t output_net(std::uint32_t pin) const {
        return pins_.at(action_.record_index).out.at(pin);
    }

    void publish(std::uint32_t pin, ValueId value) {
        auto& net = nets_.at(output_net(pin));
        require(net.drivers.size() == 1 && net.emitted_drivers == 0, "unexpected shared output net");
        require(net.bits == (graph_.definitions.at(value.index).width == Width::u1 ? 1u : 8u),
                "template output width mismatch");
        net.value = value;
        ++net.emitted_drivers;
    }

    void emit_switch() {
        arity(2, 1);
        const auto enable = read_pin(0, Width::u1);
        const auto data = read_pin(1, Width::u1);
        const auto id = output_net(0);
        auto& net = nets_.at(id);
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
            std::cout << "BUS " << action_.record_index << ' ' << id << '\n';
        }
    }

    void emit_action() {
        const auto record = action_.record_index;
        const auto& delay = input_.delay;
        switch (kind(record)) {
        case Kind::none:
            arity(0, 0);
            require(records_.at(record).permanent_id == 0, "unsupported empty record");
            return;
        case Kind::on:
            arity(0, 1);
            publish(0, define(Width::u1, Constant{1}));
            return;
        case Kind::not_bit:
            arity(1, 1);
            publish(0, define(Width::u1, BitNot{read_pin(0, Width::u1)}));
            return;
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
            const bool demand = record == input_.pack_record;
            const auto value = define(Width::u8, pack, {demand && input_.pack_readers_known, {}});
            publish(0, value);
            if (demand) {
                pack_ = value;
                std::cout << "PACK " << record << ' ' << output_net(0) << ' ' << value.index << '\n';
            }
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
        case Kind::mux:
            arity(3, 1);
            publish(0, define(Width::u8, Select{read_pin(0, Width::u1), read_pin(2, Width::u8),
                                               read_pin(1, Width::u8)}));
            return;
        case Kind::delay_line_word:
            if (record == delay.early_record) {
                arity(0, 1);
                const auto old = define(Width::u8, StateRead{{delay.state, {0}}});
                effect(CacheWrite{{delay.cache, {1}}, old});
                publish(0, old);
                std::cout << "DELAY " << record << " read cache\n";
            } else {
                require(record == delay.late_record, "unbound delay record");
                arity(1, 0);
                effect(StateWrite{{delay.state, {1}}, read_pin(0, Width::u8)});
                std::cout << "DELAY " << record << " commit\n";
            }
            return;
        case Kind::level_input_1_pin:
        case Kind::level_input_word: {
            arity(0, 1);
            const bool is_set = kind(record) == Kind::level_input_1_pin;
            const auto binding = input_.inputs[is_set ? 0 : 1];
            require(binding.record == record, "unbound level input record");
            const auto value = define(is_set ? Width::u1 : Width::u8, LevelInput{binding.field});
            publish(0, value);
            effect(ReplayWrite{binding.replay, value});
            std::cout << "REPLAY " << record << ' ' << binding.replay << '\n';
            return;
        }
        case Kind::level_output_word:
            require(record == input_.level_output_record, "unbound level output record");
            arity(1, 0);
            effect(LevelOutput{read_pin(0, Width::u8), define(Width::u1, Constant{0})});
            std::cout << "OUTPUT " << record << '\n';
            return;
        }
        throw RunPlanError("unsupported record kind at record " + std::to_string(record));
    }

    RunInput input_;
    SemanticGraph graph_;
    std::map<std::uint32_t, ComponentRecord> records_;
    std::map<std::uint32_t, Pins> pins_;
    std::map<std::uint32_t, Net> nets_;
    Action action_{};
    std::optional<ValueId> pack_;
};

ExecutionPlan demand_plan(const SemanticGraph& graph, ValueId pack) {
    const auto split = std::ranges::find_if(graph.original_order, [&](const Step& step) {
        const auto* id = std::get_if<ValueId>(&step);
        const auto* select = id ? std::get_if<Select>(&graph.definitions.at(id->index).op) : nullptr;
        return select && select->when_false == pack;
    });
    require(split != graph.original_order.end(), "no Set=0 selector for demand pack");
    const auto selected = std::get<ValueId>(*split);
    const auto select = std::get<Select>(graph.definitions.at(selected.index).op);
    const auto* input = std::get_if<LevelInput>(&graph.definitions.at(select.condition.index).op);
    require(input && input->field == LevelInputField::set, "demand pack selector does not read Set");
    std::vector<Step> prefix;
    std::copy_if(graph.original_order.begin(), split, std::back_inserter(prefix),
                 [&](const Step& step) { return step != Step{pack}; });
    return {graph.request.identity, {0}, {
        {{0}, {}, std::move(prefix), Branch{select.condition, {1}, {2}, {3}}},
        {{1}, {}, {}, {}},
        {{2}, {}, {pack}, {}},
        {{3}, {{selected, select.when_true, pack}}, {split + 1, graph.original_order.end()}, {}},
    }};
}

void expect_rejected(const SemanticGraph& graph, const ExecutionPlan& plan, std::string_view error) {
    try {
        (void)emit_run(graph, plan);
    } catch (const RunPlanError& rejected) {
        require(std::string_view(rejected.what()).find(error) != std::string_view::npos, rejected.what());
        std::cout << "PASS rejected: " << rejected.what() << '\n';
        return;
    }
    throw RunPlanError("accepted invalid Counter graph/plan: " + std::string(error));
}

void check_rejections(const SemanticGraph& graph, const ExecutionPlan& demand, ValueId pack) {
    auto wrong_request = demand;
    ++wrong_request.request.request_index;
    expect_rejected(graph, wrong_request, "request identity");

    auto missing_readers = graph;
    missing_readers.definitions.at(pack.index).boundary.complete = false;
    expect_rejected(missing_readers, demand, "unknown boundary readers");

    auto extra_reader = graph;
    std::get<LevelOutput>(extra_reader.effects.back().op).value = pack;
    expect_rejected(extra_reader, demand, "additional graph reader");

    auto wrong_version = graph;
    auto old = std::ranges::find_if(wrong_version.definitions, [](const Definition& definition) {
        return std::holds_alternative<StateRead>(definition.op);
    });
    require(old != wrong_version.definitions.end(), "delay old-value observation missing");
    std::get<StateRead>(old->op).source.version = {1};
    expect_rejected(wrong_version, demand, "state read version");
}

void write_region(const std::filesystem::path& path, const std::string& region) {
    std::ofstream out(path, std::ios::binary);
    out << region;
    out.close();
    require(static_cast<bool>(out), "cannot write run region: " + path.string());
}

}  // namespace
}  // namespace tc::si

int main(int argc, char** argv) {
    using namespace tc::si;
    try {
        require(argc == 4, "usage: counter_run_bridge PREPARED ORIGINAL_REGION DEMAND_REGION");
        std::ifstream input(argv[1]);
        RunTemplates templates(read_request(input));
        const auto graph = templates.build();
        const auto pack = templates.pack();
        const auto original = original_plan(graph);
        const auto demand = demand_plan(graph, pack);
        const auto original_region = emit_run(graph, original);
        const auto demand_region = emit_run(graph, demand);
        check_rejections(graph, demand, pack);
        write_region(argv[2], original_region);
        write_region(argv[3], demand_region);
        std::cout << "PASS emitted " << graph.request.actions.size() << " observed_region actions, "
                  << graph.definitions.size() << " definitions, " << graph.effects.size() << " effects\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL Counter bridge: " << error.what() << '\n';
        return 1;
    }
}
