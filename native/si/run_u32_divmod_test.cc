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
    const RunTemplateBindings bindings{request.identity, {}, {}, DelayBinding{10, 40, state, cache},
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

void write_program(const std::filesystem::path& path, const std::string& region) {
    std::ofstream out;
    out.exceptions(std::ios::badbit | std::ios::failbit);
    out.open(path);
    out << "const #RUN_INPUT = Ptr 0x18000000000\n"
           "const #SIMULATION_STATE = #RUN_INPUT + 16\n"
           "const #RUN_OUTPUT = #RUN_INPUT + 32\n"
           "run_sim: while true {\n" << region << "break\n}\n";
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
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL U32 DIV/MOD: " << error.what() << '\n';
        return 1;
    }
}
