#include "demand_plan.hh"
#include "run_templates.hh"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <string_view>

namespace {
using namespace tc::si;

constexpr Action action{0, Phase::early};
constexpr StateSlotId state{0}, cache{1};
constexpr ValueId p{0}, q{1}, dividend{2}, divisor{3}, fallback_p{4}, fallback_q{5};
constexpr ValueId result{6}, first{7}, second{8};

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void reject(const SemanticGraph& graph, std::string_view diagnostic) {
    try {
        validate_graph(graph);
    } catch (const RunPlanError& error) {
        require(std::string_view(error.what()).find(diagnostic) != std::string_view::npos, error.what());
        std::cout << "PASS rejected " << error.what() << '\n';
        return;
    }
    throw std::runtime_error("accepted invalid U32 graph");
}

SemanticGraph shared_fixture(DivModOp op) {
    return {
        {{"fixture-build", "shared_u32", "offline", 0, 1, "fixture-source"},
         {{0, 0, 1}}, {}, {{state, Width::u32, 1}, {cache, Width::u32, 5}}, {action},
         ActionOrderEvidence::observed_region},
        {{p, action, Width::u1, Input{0}, {}},
         {q, action, Width::u1, Input{1}, {}},
         {dividend, action, Width::u32, StateRead{{state, {0}}}, {}},
         {divisor, action, Width::u32, Input{3}, {}},
         {fallback_p, action, Width::u32, Constant{100}, {}},
         {fallback_q, action, Width::u32, Constant{200}, {}},
         {result, action, Width::u32, UnsignedDivMod{op, dividend, divisor}, {true, {}}},
         {first, action, Width::u32, Select{p, result, fallback_p}, {}},
         {second, action, Width::u32, Select{q, result, fallback_q}, {}}},
        {{{0}, action, {}, CacheWrite{{cache, {1}}, dividend}},
         {{1}, action, {}, StateWrite{{state, {1}}, first}},
         {{2}, action, {}, Output{1, first}},
         {{3}, action, {}, Output{5, second}}},
        {p, q, dividend, EffectId{0}, divisor, fallback_p, fallback_q, result, first, second,
         EffectId{1}, EffectId{2}, EffectId{3}}};
}

SemanticGraph cascade_fixture() {
    constexpr auto in = PortDirection::input;
    constexpr auto out = PortDirection::output;
    const PreparedRequest request{
        {"8875da0e88cc878cb0fce30cfb63d20c5500cae341608af4d786649b88c8eb21", "u32_cascade",
         "offline", 0, 1, "fixture-source"},
        {{10, 55, 1}, {20, 32, 2}, {30, 108, 3}, {40, 55, -1}},
        {{10, out, 0, 70, 32}, {20, in, 0, 70, 32}, {20, in, 1, 70, 32}, {20, out, 0, 71, 32},
         {30, in, 0, 71, 32}, {30, in, 1, 70, 32}, {30, out, 0, 72, 32}, {40, in, 0, 72, 32}},
        {{state, Width::u32, 1}, {cache, Width::u32, 5}},
        {{10, Phase::early}, {20, Phase::early}, {30, Phase::early}, {40, Phase::late}},
        ActionOrderEvidence::observed_region};
    const RunTemplateBindings bindings{request.identity, {}, {}, {{10, 40, state, cache}},
                                       {{20, 0, {true, {}}}}};
    const auto graph = build_run_graph(request, bindings);
    const auto& quotient = std::get<UnsignedDivMod>(graph.definitions.at(1).op);
    const auto& remainder = std::get<UnsignedDivMod>(graph.definitions.at(2).op);
    require(graph.definitions.at(1).boundary.complete && quotient.op == DivModOp::quotient &&
            quotient.dividend == ValueId{0} && quotient.divisor == ValueId{0} &&
            remainder.op == DivModOp::remainder && remainder.dividend == ValueId{1} &&
            remainder.divisor == ValueId{0}, "U32 cascade pin or operation mismatch");
    auto bad = request;
    bad.ports.at(5).pin = 2;
    try {
        (void)build_run_graph(bad, bindings);
    } catch (const RunPlanError& error) {
        require(std::string_view(error.what()) == "missing template input pin", error.what());
        std::cout << "PASS U32 cascade and rejection of wrong MOD pin\n";
        return graph;
    }
    throw std::runtime_error("accepted wrong U32 MOD pin");
}

SemanticGraph word_cascade_fixture() {
    constexpr auto in = PortDirection::input;
    constexpr auto out = PortDirection::output;
    const PreparedRequest request{
        {"8875da0e88cc878cb0fce30cfb63d20c5500cae341608af4d786649b88c8eb21", "u32_word",
         "offline", 0, 1, "fixture-source"},
        {{1, 55, 1}, {2, 60, 2}, {3, 29, 3}, {4, 55, -1},
         {531, 32, 5}, {532, 108, 6}, {534, 29, 7}, {535, 42, 8}, {536, 29, 9}, {537, 42, 10},
         {540, 42, 11}},
        {{1, out, 0, 1901, 32}, {2, out, 0, 1899, 1},
         {3, in, 0, 1901, 32}, {3, out, 0, 2387, 32},
         {532, in, 0, 1901, 32}, {532, in, 1, 2387, 32}, {532, out, 0, 2395, 32},
         {536, in, 0, 2395, 32}, {536, out, 0, 2403, 32},
         {537, in, 0, 1899, 1}, {537, in, 1, 2395, 32}, {537, in, 2, 2403, 32}, {537, out, 0, 2411, 32},
         {531, in, 0, 1901, 32}, {531, in, 1, 2387, 32}, {531, out, 0, 2419, 32},
         {534, in, 0, 2419, 32}, {534, out, 0, 2427, 32},
         {535, in, 0, 1899, 1}, {535, in, 1, 2419, 32}, {535, in, 2, 2427, 32}, {535, out, 0, 2435, 32},
         {540, in, 0, 1899, 1}, {540, in, 1, 2435, 32}, {540, in, 2, 2411, 32}, {540, out, 0, 2451, 32},
         {4, in, 0, 2451, 32}},
        {{state, Width::u32, 1}, {cache, Width::u32, 5}},
        {{1, Phase::early}, {2, Phase::early}, {3, Phase::early},
         {532, Phase::early}, {536, Phase::early}, {537, Phase::early},
         {531, Phase::early}, {534, Phase::early}, {535, Phase::early}, {540, Phase::early}, {4, Phase::late}},
        ActionOrderEvidence::observed_region};
    const RunTemplateBindings bindings{request.identity, {{2, LevelInputField::set, 0}}, {},
                                       {{1, 4, state, cache}}, {{532, 0, {true, {}}}}};
    auto graph = build_run_graph(request, bindings);
    const auto value_at = [&](std::uint32_t record_index) -> const Definition& {
        for (const auto& def : graph.definitions) {
            if (def.origin.record_index == record_index) return def;
        }
        throw std::runtime_error("missing word cascade definition");
    };
    for (const auto& records : {std::array{532u, 536u, 537u}, std::array{531u, 534u, 535u}}) {
        const auto& source = value_at(records[0]);
        const auto& negate = value_at(records[1]);
        const auto& mux = value_at(records[2]);
        require(std::get<UnsignedNegate>(negate.op).operand == source.id &&
                std::get<Select>(mux.op) == Select{value_at(2).id, negate.id, source.id},
                "word cascade pin order mismatch");
    }
    require(value_at(537).id < value_at(531).id, "MOD/NEG/MUX must stay before DIV");
    require(plan_single_demand(graph).blocks.size() == 1, "NEG must retain the MOD reader");

    const auto reject_request = [&](const PreparedRequest& bad, std::string_view diagnostic) {
        try {
            (void)build_run_graph(bad, bindings);
        } catch (const RunPlanError& error) {
            require(std::string_view(error.what()).find(diagnostic) != std::string_view::npos, error.what());
            std::cout << "PASS rejected " << error.what() << '\n';
            return;
        }
        throw std::runtime_error("accepted unsupported NEG or MUX connections");
    };
    const auto change_input = [&](std::uint32_t record, std::uint32_t pin, std::uint32_t new_pin,
                                  std::uint32_t net, std::uint32_t bits, std::string_view diagnostic) {
        auto bad = request;
        for (auto& port : bad.ports) {
            if (port.record_index == record && port.direction == in && port.pin == pin) {
                port = {record, in, new_pin, net, bits};
            }
        }
        reject_request(bad, diagnostic);
    };
    change_input(536, 0, 1, 2395, 32, "missing template input pin");
    change_input(536, 0, 0, 1899, 1, "template input width mismatch");
    change_input(537, 1, 3, 2395, 32, "missing template input pin");
    change_input(537, 0, 0, 1, 0, "unsupported disconnected pure input");
    change_input(537, 2, 2, 1, 0, "unsupported disconnected pure input");
    change_input(537, 1, 1, 1, 32, "invalid disconnected pure operation port");
    change_input(537, 0, 0, 2395, 32, "template input width mismatch");
    change_input(537, 1, 1, 1899, 1, "template input width mismatch");
    auto bad = request;
    std::erase_if(bad.ports, [&](const Port& p) { return p.record_index == 537 && p.direction == in && p.pin == 1; });
    reject_request(bad, "unsupported port arity");
    bad = request;
    std::erase_if(bad.ports, [&](const Port& p) { return p.record_index == 537 && p.direction == out; });
    reject_request(bad, "net missing driver or reader");
    bad = request;
    for (auto& port : bad.ports) {
        if (port.net == 2403) port.bits = 8;
    }
    reject_request(bad, "template output width mismatch");
    bad = request;
    for (auto& port : bad.ports) {
        if (port.net == 2411) port.bits = 1;
    }
    reject_request(bad, "unsupported mux output width");
    bad = request;
    for (auto& port : bad.ports) {
        if (port.net == 2427) port.net = 2403;
    }
    reject_request(bad, "unverified shared net drivers");
    bad = request;
    std::swap(bad.actions[4], bad.actions[5]);
    reject_request(bad, "net read before final driver");

    auto bad_graph = graph;
    bad_graph.definitions.at(value_at(536).id.index).width = Width::u8;
    reject(bad_graph, "invalid published output value");
    for (auto& port : bad_graph.request.ports) {
        if (port.net == 2403) port.bits = 8;
    }
    reject(bad_graph, "unsigned negate result must be U32");
    bad_graph = graph;
    std::get<UnsignedNegate>(bad_graph.definitions.at(value_at(536).id.index).op).operand = value_at(2).id;
    reject(bad_graph, "graph operand width mismatch");

    for (const auto& [record, offset] : {std::pair{3u, 1u}, std::pair{535u, 5u}, std::pair{537u, 9u}}) {
        const EffectId id{static_cast<std::uint32_t>(graph.effects.size())};
        graph.effects.push_back({id, request.actions.back(), {}, Output{offset, value_at(record).id}});
        graph.original_order.push_back(id);
    }
    std::cout << "PASS U32 MOD/NEG/MUX and DIV/NEG/MUX original order\n";
    return graph;
}

void check_ranges_and_types() {
    auto graph = shared_fixture(DivModOp::quotient);
    graph.request.state_slots[1].byte_offset = 4;
    reject(graph, "aliasing state slot ranges");
    graph.request.state_slots[1].width = Width::u1;
    reject(graph, "aliasing state slot ranges");
    graph = shared_fixture(DivModOp::quotient);
    graph.request.state_slots[1].byte_offset = std::numeric_limits<std::uint64_t>::max() - 2;
    reject(graph, "state slot range exceeds");
    graph = shared_fixture(DivModOp::quotient);
    std::get<Input>(graph.definitions[divisor.index].op).index = std::numeric_limits<std::uint32_t>::max() - 2;
    reject(graph, "run IO range exceeds");
    graph = shared_fixture(DivModOp::remainder);
    std::get<Output>(graph.effects[3].op).index = std::numeric_limits<std::uint32_t>::max() - 2;
    reject(graph, "run IO range exceeds");
    graph = shared_fixture(DivModOp::quotient);
    std::get<Input>(graph.definitions[divisor.index].op).index = 1;
    reject(graph, "partially overlapping run IO ranges");
    graph = shared_fixture(DivModOp::remainder);
    std::get<Output>(graph.effects[3].op).index = 4;
    reject(graph, "partially overlapping run IO ranges");
    graph = shared_fixture(DivModOp::remainder);
    std::get<UnsignedDivMod>(graph.definitions[result.index].op).divisor = p;
    reject(graph, "graph operand width mismatch");
    graph = shared_fixture(DivModOp::quotient);
    graph.definitions[result.index].width = Width::u8;
    reject(graph, "unsigned div/mod result must be U32");
}

void write_program(const std::filesystem::path& path, const std::string& region, bool level_input = false) {
    std::ofstream out;
    out.exceptions(std::ios::badbit | std::ios::failbit);
    out.open(path);
    out << "const #RUN_INPUT = Ptr 0x18000000000\n"
           "const #SIMULATION_STATE = #RUN_INPUT + 16\n"
           "const #RUN_OUTPUT = #RUN_INPUT + 32\n";
    if (level_input) {
        out << "type Input Struct {\n    set: U1,\n}\n"
               "var level_input = Input {}\n"
               "var input_replay = raw_cast(<Arr[U64]>, #RUN_INPUT + 64)\n";
    }
    out << "run_sim: while true {\n";
    if (level_input) out << "level_input.set = load(<U1>, #RUN_INPUT)\n";
    out << region << "break\n}\n";
    out.close();
}

void write_shared_fixtures(const std::filesystem::path& work, DivModOp op, const std::string& name) {
    auto graph = shared_fixture(op);
    const auto demand = plan_single_demand(graph);
    require(demand.blocks.size() == 4 && demand.blocks[1].steps == std::vector<Step>{result} &&
            demand.blocks[2].steps.empty(), "shared plan must guard the U32 producer once");
    write_program(work / (name + "-original.si"), emit_run(graph, original_plan(graph)));
    write_program(work / (name + "-demand.si"), emit_run(graph, demand));
    graph.effects.push_back({{4}, action, {}, Output{9, result}});
    graph.original_order.push_back(EffectId{4});
    const auto strict = plan_single_demand(graph);
    const auto region = emit_run(graph, strict);
    require(strict.blocks.size() == 1 && region == emit_run(graph, original_plan(graph)),
            "unconditional reader must preserve original sequence");
    write_program(work / (name + "-strict.si"), region);
    std::cout << "PASS " << name << " shared guard and strict-reader fallback\n";
}
}  // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 2, "usage: run_u32_divmod_test OUTPUT_DIRECTORY");
        const std::filesystem::path work = argv[1];
        check_ranges_and_types();
        write_shared_fixtures(work, DivModOp::quotient, "quotient");
        write_shared_fixtures(work, DivModOp::remainder, "remainder");
        const auto cascade = cascade_fixture();
        write_program(work / "cascade.si", emit_run(cascade, original_plan(cascade)));
        const auto word_cascade = word_cascade_fixture();
        write_program(work / "word-cascade.si", emit_run(word_cascade, original_plan(word_cascade)), true);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL U32 DIV/MOD: " << error.what() << '\n';
        return 1;
    }
}
