#include "run_templates.hh"

#include <algorithm>
#include <fstream>
#include <iostream>
#include <string_view>

namespace {
using namespace tc::si;

constexpr Action early_a{64, Phase::early}, late_a{689, Phase::late};
constexpr Action early_b{211, Phase::early}, late_b{690, Phase::late};
constexpr Action next_a{1000, Phase::early}, next_b{1001, Phase::early};
constexpr StateSlotId state_a{0}, cache_a{1}, state_b{2}, cache_b{3};

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

PreparedRequest delay_pair_request() {
    constexpr auto in = PortDirection::input;
    constexpr auto out = PortDirection::output;
    // Preserve the observed order and delay pins of RV32IM request 2. The two
    // synthetic negates replace the surrounding board to give independent tick expectations.
    return {
        {"8875da0e88cc878cb0fce30cfb63d20c5500cae341608af4d786649b88c8eb21", "rv32im_delay_fixture",
         "offline", 0, 2, "fixture-source"},
        {{64, 55, 933470758866029246}, {689, 55, -933470758866029246},
         {211, 55, 6488717460683187579}, {690, 55, -6488717460683187579},
         {1000, 29, 1}, {1001, 29, 2}},
        {{64, out, 0, 998, 32}, {689, in, 0, 1120, 32},
         {211, out, 0, 930, 32}, {690, in, 0, 2902, 32},
         {1000, in, 0, 930, 32}, {1000, out, 0, 1120, 32},
         {1001, in, 0, 998, 32}, {1001, out, 0, 2902, 32}},
        {{state_a, Width::u32, 3239}, {cache_a, Width::u32, 3243},
         {state_b, Width::u32, 3271}, {cache_b, Width::u32, 3275}},
        {early_b, early_a, next_a, late_a, next_b, late_b},
        ActionOrderEvidence::observed_region,
    };
}

void expect_rejected(const PreparedRequest& request, const RunTemplateBindings& bindings,
                     std::string_view diagnostic) {
    try {
        (void)build_run_graph(request, bindings);
    } catch (const RunPlanError& error) {
        require(std::string_view(error.what()).starts_with(diagnostic), error.what());
        std::cout << "PASS rejected: " << error.what() << '\n';
        return;
    }
    throw std::runtime_error("accepted invalid delay binding: " + std::string(diagnostic));
}

void check_delay_rejections(const PreparedRequest& request, const RunTemplateBindings& bindings) {
    auto bad = bindings;
    std::swap(bad.state_pairs[0].late_record, bad.state_pairs[1].late_record);
    expect_rejected(request, bad, "unpaired state records");
    bad = bindings;
    bad.state_pairs[1].cache = state_a;
    expect_rejected(request, bad, "unknown or reused state pair slot");
    bad = bindings;
    bad.state_pairs[1].cache = state_b;
    expect_rejected(request, bad, "unknown or reused state pair slot");

    auto invalid = request;
    invalid.actions = {early_b, next_a, late_a, early_a, next_b, late_b};
    expect_rejected(invalid, bindings, "late action precedes its early action");
    invalid = request;
    invalid.actions.back().phase = Phase::early;
    expect_rejected(invalid, bindings, "unsupported action phase");
    invalid = request;
    invalid.actions.insert(invalid.actions.begin(), early_b);
    expect_rejected(invalid, bindings, "unexpected repeated action");
    invalid = request;
    invalid.actions.push_back(late_b);
    expect_rejected(invalid, bindings, "unexpected repeated action");
    invalid = request;
    invalid.actions.pop_back();
    expect_rejected(invalid, bindings, "actions do not cover records");
    invalid = request;
    std::erase_if(invalid.records, [](const ComponentRecord& record) { return record.index == 690; });
    expect_rejected(invalid, bindings, "unknown template record 690");
    invalid = request;
    invalid.records[3].kind = 29;
    expect_rejected(invalid, bindings, "unpaired state records");

    invalid = request;
    invalid.state_slots.pop_back();
    expect_rejected(invalid, bindings, "unknown or reused state pair slot");
    invalid = request;
    invalid.state_slots.back().id = cache_a;
    expect_rejected(invalid, bindings, "duplicate state slot id");
    invalid = request;
    invalid.state_slots.push_back({{4}, Width::u32, 3280});
    expect_rejected(invalid, bindings, "unbound state slots");
    bad = bindings;
    bad.state_pairs.push_back({64, 689, {4}, {5}});
    invalid.state_slots.push_back({{5}, Width::u32, 3284});
    expect_rejected(invalid, bad, "reused state pair record");

    invalid = request;
    invalid.state_slots.back().width = Width::u8;
    expect_rejected(invalid, bindings, "unsupported or mismatched state pair slot widths");
    invalid.state_slots[2].width = invalid.state_slots.back().width = Width::u1;
    expect_rejected(invalid, bindings, "unsupported or mismatched state pair slot widths");
    invalid = request;
    invalid.state_slots.back().byte_offset = 3274;
    expect_rejected(invalid, bindings, "aliasing state slot ranges");
    invalid.state_slots.back().byte_offset = 3246;
    expect_rejected(invalid, bindings, "aliasing state slot ranges");
}

void check_delay_pairs(const char* program_path) {
    const auto request = delay_pair_request();
    RunTemplateBindings bindings{request.identity, {}, {}, {{64, 689, state_a, cache_a},
                                                             {211, 690, state_b, cache_b}}, {}};
    const auto graph = build_run_graph(request, bindings);
    require(graph.request.actions == request.actions, "graph changed the requested action order");
    std::vector<Action> origins;
    for (const auto& step : graph.original_order) {
        if (const auto* id = std::get_if<ValueId>(&step)) {
            origins.push_back(graph.definitions.at(id->index).origin);
        } else {
            origins.push_back(graph.effects.at(std::get<EffectId>(step).index).origin);
        }
    }
    require(origins == std::vector{early_b, early_b, early_a, early_a, next_a, late_a, next_b, late_b},
            "delay reads, caches and commits are not in observed order");
    const auto region = emit_run(graph, original_plan(graph));
    std::ranges::reverse(bindings.state_pairs);
    const auto reversed = build_run_graph(request, bindings);
    require(emit_run(reversed, original_plan(reversed)) == region, "binding order changed emission");
    std::ranges::reverse(bindings.state_pairs);
    check_delay_rejections(request, bindings);

    std::ofstream program;
    program.exceptions(std::ios::badbit | std::ios::failbit);
    program.open(program_path, std::ios::binary);
    program << "const #SIMULATION_STATE = Ptr 0x18000000000\nrun_sim: while true {\n"
            << region << "break\n}\n";
    program.close();
    std::cout << "PASS observed delay action order and binding-order independence\n";
}
}  // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 2, "usage: run_delay_pairs_test OUTPUT.si");
        check_delay_pairs(argv[1]);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL delay pairs: " << error.what() << '\n';
        return 1;
    }
}
