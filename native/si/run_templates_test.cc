#include "run_templates.hh"

#include <algorithm>
#include <iostream>
#include <string_view>

namespace {
using namespace tc::si;

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void expect_rejected(const PreparedRequest& request, const RunTemplateBindings& bindings,
                     std::string_view diagnostic) {
    try {
        (void)build_run_graph(request, bindings);
    } catch (const RunPlanError& error) {
        require(std::string_view(error.what()).find(diagnostic) != std::string_view::npos, error.what());
        std::cout << "PASS rejected: " << error.what() << '\n';
        return;
    }
    throw std::runtime_error("accepted invalid template input: " + std::string(diagnostic));
}

void check_build_run_graph() {
    PreparedRequest request{
        {"8875da0e88cc878cb0fce30cfb63d20c5500cae341608af4d786649b88c8eb21", "constant_byte",
         "template-test", 10, 22, "synthetic-source"},
        {{5, 2, 6}, {140, 16, 7}, {250, 69, 8}},
        {{5, PortDirection::output, 0, 90, 1}, {140, PortDirection::output, 0, 44, 8},
         {250, PortDirection::input, 0, 44, 8}},
        {}, {{5, Phase::early}, {140, Phase::early}, {250, Phase::early}},
        ActionOrderEvidence::captured_index_array,
    };
    for (std::uint32_t pin = 0; pin < 8; ++pin) {
        request.ports.push_back({140, PortDirection::input, pin, 90, 1});
    }
    RunTemplateBindings bindings{request.identity, {}, LevelOutputBinding{250}, {}, {{140, 0, {true, {}}}}};
    const auto graph = build_run_graph(request, bindings);
    require(graph.request.identity == request.identity, "graph lost request identity");
    require(graph.definitions.size() == 3 && graph.effects.size() == 1, "unexpected constant-byte graph shape");
    const auto& pack = graph.definitions.at(1);
    require(pack.origin == request.actions.at(1) && pack.width == Width::u8 &&
            pack.boundary.complete && pack.boundary.readers.empty(), "pack lost its type or boundary evidence");
    require(std::ranges::all_of(std::get<PackByte>(pack.op).bits, [](ValueId bit) { return bit == ValueId{0}; }),
            "pack did not read the wired ON value");
    require(!graph.definitions.front().boundary.complete, "unknown readers became complete");
    require(std::get<LevelOutput>(graph.effects.front().op).value == pack.id, "output did not read pack");
    const auto region = emit_run(graph, original_plan(graph));
    require(region.find("level_output.output = runv1\n") != std::string::npos, "missing emitted output");
    std::cout << "PASS build_run_graph for constant_byte using typed pin evidence and no Counter nomination\n";

    auto other_request = request;
    ++other_request.identity.request_index;
    expect_rejected(other_request, bindings, "template binding request identity mismatch");

    auto unrecognized = request;
    unrecognized.records.front().kind = 51;  // Shared PE target with kind 0 is insufficient evidence.
    expect_rejected(unrecognized, bindings, "unsupported record kind");

    auto bad_boundary = bindings;
    bad_boundary.output_boundaries.front().pin = 1;
    expect_rejected(request, bad_boundary, "boundary binding did not resolve to a settled output");

    auto bad_order = request;
    std::swap(bad_order.actions.front(), bad_order.actions.back());
    expect_rejected(bad_order, bindings, "net read before final driver");

    auto other_build = request;
    other_build.identity.build = "unverified-build";
    auto other_bindings = bindings;
    other_bindings.request = other_build.identity;
    expect_rejected(other_build, other_bindings, "unsupported run template build");
}
}  // namespace

int main() {
    try {
        check_build_run_graph();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL run templates: " << error.what() << '\n';
        return 1;
    }
}
