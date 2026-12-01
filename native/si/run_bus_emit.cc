#include "run_templates.hh"

#include <algorithm>
#include <iostream>

namespace {
using namespace tc::si;

constexpr std::uint32_t input_word = 1;
constexpr std::uint32_t split_byte = 2;
constexpr std::uint32_t switch_a = 3;
constexpr std::uint32_t switch_b = 4;
constexpr std::uint32_t pack_byte = 5;
constexpr std::uint32_t output_word = 6;
constexpr std::uint32_t bus_net = 30;

SemanticGraph make_bus_graph() {
    using enum PortDirection;
    PreparedRequest request{
        {"8875da0e88cc878cb0fce30cfb63d20c5500cae341608af4d786649b88c8eb21", "two_switch_bus",
         "offline-fixture", 1, 1, "synthetic-source"},
        {{input_word, 61, 1}, {split_byte, 17, 2}, {switch_a, 12, 3}, {switch_b, 12, 4},
         {pack_byte, 16, 5}, {output_word, 69, 6}},
        {{input_word, output, 0, 10, 8}, {split_byte, input, 0, 10, 8},
         {switch_a, input, 0, 20, 1}, {switch_a, input, 1, 21, 1},
         {switch_b, input, 0, 22, 1}, {switch_b, input, 1, 23, 1},
         {switch_a, output, 0, bus_net, 1}, {switch_b, output, 0, bus_net, 1},
         {pack_byte, input, 0, bus_net, 1}, {pack_byte, output, 0, 40, 8},
         {output_word, input, 0, 40, 8}},
        {}, {{input_word, Phase::early}, {split_byte, Phase::early}, {switch_a, Phase::early},
             {switch_b, Phase::early}, {pack_byte, Phase::early}, {output_word, Phase::early}},
        ActionOrderEvidence::observed_region,
    };
    for (std::uint32_t pin = 0; pin < 8; ++pin) {
        request.ports.push_back({split_byte, output, pin, 20 + pin, 1});
        // Preserve the upper nibble as a write witness and use its zero bit for padding.
        if (pin != 0) request.ports.push_back({pack_byte, input, pin, 20 + std::max(pin, 4u), 1});
    }
    const RunTemplateBindings bindings{
        request.identity, {{input_word, LevelInputField::value, 0}}, LevelOutputBinding{output_word}, {}, {},
    };
    return build_run_graph(request, bindings);
}

void emit_observations(const SemanticGraph& graph) {
    const Action final_driver{switch_b, Phase::early};
    std::optional<ValueId> halt_guard;
    for (const auto& effect : graph.effects) {
        if (!std::holds_alternative<Halt>(effect.op)) continue;
        if (halt_guard || !effect.guard || effect.origin != final_driver) {
            throw std::runtime_error("expected one guarded Halt from the final switch");
        }
        halt_guard = effect.guard;
    }
    if (!halt_guard) throw std::runtime_error("missing Halt from the final switch");

    const auto& settled = std::get<UnsignedCompare>(graph.definitions.at(halt_guard->index).op);
    std::optional<ValueId> validity;
    for (const auto& def : graph.definitions) {
        if (def.origin != final_driver || def.id == *halt_guard) continue;
        const auto* compare = std::get_if<UnsignedCompare>(&def.op);
        if (!compare) continue;
        if (validity || compare->lhs != settled.lhs || compare->rhs != settled.rhs) {
            throw std::runtime_error("expected one validity comparison on the settled bus");
        }
        validity = def.id;
    }
    if (!validity) throw std::runtime_error("missing settled bus validity");

    // The public region leaves these locals in scope. Store them so O2 cannot discard them.
    std::cout << "let report = #TEST_BASE + 32 + cycle * 8\n"
              << "store(report, U8 runv" << settled.lhs.index << ")\n"
              << "store(report + 1, U8 runv" << settled.rhs.index << ")\n"
              << "store(report + 2, U8 runv" << validity->index << ")\n"
              << "store(report + 3, level_output.output)\n"
              << "store(report + 4, U8 level_output.output_is_z)\n";
}

}  // namespace

int main() {
    try {
        const auto graph = make_bus_graph();
        std::cout << emit_run(graph, original_plan(graph));
        emit_observations(graph);
        return std::cout ? 0 : 1;
    } catch (const std::exception& error) {
        std::cerr << "FAIL U1 bus emission: " << error.what() << '\n';
        return 1;
    }
}
