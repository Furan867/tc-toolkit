#include "run_templates.hh"

#include <array>
#include <iostream>
#include <limits>
#include <string_view>
#include <utility>

namespace {
using namespace tc::si;

void require(bool condition, std::string_view message) {
    if (!condition) throw RunPlanError(std::string(message));
}

struct ConstantCase {
    std::uint32_t width;
    std::int64_t setting;
    std::uint64_t expected;
};

void check_signed_constants() {
    constexpr std::array cases{
        ConstantCase{1, -2, 0},
        ConstantCase{4, -9, 7},
        ConstantCase{7, 255, 127},
        ConstantCase{32, -2, 0xfffffffe},
        ConstantCase{63, -1, 0x7fffffffffffffff},
        ConstantCase{64, -1, 0xffffffffffffffff},
        ConstantCase{64, std::numeric_limits<std::int64_t>::min(), 0x8000000000000000},
    };
    PreparedRequest request{
        {"8875da0e88cc878cb0fce30cfb63d20c5500cae341608af4d786649b88c8eb21",
         "signed_constants", "offline", 1, 2, std::string(64, '1')},
        {}, {}, {}, {}, ActionOrderEvidence::observed_region,
    };
    RunTemplateBindings bindings{request.identity, {}, {}, {}, {}};
    for (std::uint32_t i = 0; i < cases.size(); ++i) {
        const auto& example = cases[i];
        const std::int64_t permanent_id = 100 + i;
        request.records.push_back({i, 46, permanent_id, {}, ConstantFields{example.width, 1}});
        request.ports.push_back({i, PortDirection::output, 0, 100 + i, example.width});
        request.actions.push_back({i, Phase::early});
        bindings.output_boundaries.push_back({i, 0, {true, {}, true}});
        bindings.saved_constants.push_back({i, permanent_id, example.setting});
    }
    const auto graph = build_run_graph(request, bindings);
    require(graph.definitions.size() == cases.size(), "unexpected signed constant definition count");
    for (std::size_t i = 0; i < cases.size(); ++i) {
        const auto& definition = graph.definitions[i];
        require(static_cast<std::uint32_t>(definition.width) == cases[i].width &&
                    std::get<Constant>(definition.op).value == cases[i].expected,
                "incorrect signed constant truncation");
    }
    auto wrong_binding = bindings;
    ++wrong_binding.saved_constants.front().permanent_id;
    try {
        (void)build_run_graph(std::move(request), wrong_binding);
    } catch (const RunPlanError& error) {
        require(std::string_view(error.what()) == "saved constant binding identity mismatch",
                "wrong rejection for cross-record constant setting");
        std::cout << emit_run(graph, original_plan(graph));
        return;
    }
    throw RunPlanError("wrong permanent ID accepted for saved constant setting");
}
}  // namespace

int main() {
    try {
        check_signed_constants();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL signed constants: " << error.what() << '\n';
        return 1;
    }
}
