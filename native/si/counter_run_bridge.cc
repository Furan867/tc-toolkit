#include "run_templates.hh"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <ranges>
#include <string_view>
#include <utility>

namespace tc::si {
namespace {

struct CounterInput {
    PreparedRequest request;
    RunTemplateBindings bindings;
    std::uint32_t pack_record;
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

CounterInput read_request(std::istream& in) {
    expect(in, "prepared_run");
    std::string version;
    read(in, version);
    require(version == "1", "unsupported PreparedRequest format version");
    CounterInput input{};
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
    auto& bindings = input.bindings;
    bindings.request = request.identity;
    expect(in, "level_set");
    LevelInputBinding set{};
    set.field = LevelInputField::set;
    read(in, set.record_index, set.replay_index);
    expect(in, "level_value");
    LevelInputBinding value{};
    value.field = LevelInputField::value;
    read(in, value.record_index, value.replay_index);
    bindings.level_inputs = {set, value};
    expect(in, "level_output");
    read(in, bindings.level_output.emplace().record_index);
    expect(in, "delay");
    auto& delay = bindings.delay.emplace();
    read(in, delay.early_record, delay.late_record, delay.state.index, delay.cache.index);
    expect(in, "demand_pack");
    bool pack_readers_known;
    read(in, input.pack_record, pack_readers_known);
    bindings.output_boundaries.push_back({input.pack_record, 0, {pack_readers_known, {}}});
    expect(in, "end");
    std::string extra;
    require(!(in >> extra) && in.eof(), "trailing PreparedRequest data");
    return input;
}

std::uint32_t counter_output_net(const PreparedRequest& request, Action origin) {
    const auto port = std::ranges::find_if(request.ports, [&](const Port& port) {
        return port.record_index == origin.record_index && port.direction == PortDirection::output && port.pin == 0;
    });
    require(port != request.ports.end(), "Counter audit missing output pin");
    return port->net;
}

ValueId audit_counter_graph(const SemanticGraph& graph, std::uint32_t pack_record) {
    std::optional<ValueId> pack;
    const auto& steps = graph.original_order;
    std::size_t index = 0;
    for (const Action& action : graph.request.actions) {
        const auto start = index;
        const auto record = action.record_index;
        for (; index < steps.size(); ++index) {
            const auto* id = std::get_if<ValueId>(&steps[index]);
            if (id) {
                const auto& def = graph.definitions.at(id->index);
                if (def.origin != action) break;
                if (record == pack_record && std::holds_alternative<PackByte>(def.op)) {
                    require(!pack, "ambiguous Counter pack nomination");
                    pack = *id;
                    std::cout << "PACK " << record << ' ' << counter_output_net(graph.request, action)
                              << ' ' << id->index << '\n';
                }
                continue;
            }
            const auto& effect = graph.effects.at(std::get<EffectId>(steps[index]).index);
            if (effect.origin != action) break;
            if (const auto* replay = std::get_if<ReplayWrite>(&effect.op)) {
                std::cout << "REPLAY " << record << ' ' << replay->index << '\n';
            } else if (const auto* cache = std::get_if<CacheWrite>(&effect.op)) {
                require(index > start && steps[index - 1] == Step{cache->value} &&
                        std::holds_alternative<StateRead>(graph.definitions.at(cache->value.index).op),
                        "Counter audit missing state read immediately before cache write");
                std::cout << "DELAY " << record << " read cache\n";
            } else if (std::holds_alternative<StateWrite>(effect.op)) {
                std::cout << "DELAY " << record << " commit\n";
            } else if (std::holds_alternative<LevelOutput>(effect.op)) {
                std::cout << "OUTPUT " << record << '\n';
            } else if (std::holds_alternative<Halt>(effect.op)) {
                require(effect.guard && index > start && steps[index - 1] == Step{*effect.guard} &&
                        index + 1 < steps.size() && std::holds_alternative<ValueId>(steps[index + 1]),
                        "Counter audit missing conflict/validity sequence");
                const auto& conflict_def = graph.definitions.at(effect.guard->index);
                const auto& valid_def = graph.definitions.at(std::get<ValueId>(steps[index + 1]).index);
                const auto* conflict = std::get_if<UnsignedCompare>(&conflict_def.op);
                const auto* valid = std::get_if<UnsignedCompare>(&valid_def.op);
                require(valid_def.origin == action && conflict && valid &&
                        conflict->relation == UnsignedRelation::greater &&
                        valid->relation == UnsignedRelation::greater_equal &&
                        conflict->lhs == valid->lhs && conflict->rhs == valid->rhs,
                        "Counter audit conflict/validity operands differ");
                std::cout << "BUS " << record << ' ' << counter_output_net(graph.request, action) << '\n';
            }
        }
        if (index == start) std::cout << "EMPTY " << record << '\n';
    }
    require(pack.has_value(), "Counter pack nomination did not resolve");
    return *pack;
}

ExecutionPlan counter_demand_plan(const SemanticGraph& graph, ValueId pack) {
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
        auto prepared = read_request(input);
        const auto graph = build_run_graph(std::move(prepared.request), prepared.bindings);
        const auto pack = audit_counter_graph(graph, prepared.pack_record);
        const auto original = original_plan(graph);
        const auto demand = counter_demand_plan(graph, pack);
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
