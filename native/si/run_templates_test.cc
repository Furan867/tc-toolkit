#include "run_templates.hh"

#include <algorithm>
#include <initializer_list>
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
    require(std::ranges::all_of(std::get<Concatenate>(pack.op).low_to_high, [](ValueId bit) { return bit == ValueId{0}; }),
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

constexpr std::uint32_t gate_record = 40;

PreparedRequest bit_gate_request(std::uint32_t kind, std::uint32_t inputs, std::uint32_t pattern) {
    PreparedRequest request{
        {"8875da0e88cc878cb0fce30cfb63d20c5500cae341608af4d786649b88c8eb21", "bit_gate",
         "template-test", 10, 22, "synthetic-source"},
        {{gate_record, kind, 7}, {50, 16, 8}, {60, 69, 9}},
        {{gate_record, PortDirection::output, 0, 120, 1},
         {50, PortDirection::output, 0, 130, 8}, {60, PortDirection::input, 0, 130, 8}},
        {}, {}, ActionOrderEvidence::captured_index_array,
    };
    for (std::uint32_t pin = 0; pin < inputs; ++pin) {
        const auto producer = 10 + pin;
        const auto net = 100 + pin;
        request.records.push_back({producer, 1 + ((pattern >> pin) & 1), producer});
        request.actions.push_back({producer, Phase::early});
        request.ports.push_back({producer, PortDirection::output, 0, net, 1});
        request.ports.push_back({gate_record, PortDirection::input, pin, net, 1});
    }
    for (std::uint32_t pin = 0; pin < 8; ++pin) {
        request.ports.push_back({50, PortDirection::input, pin, 120, 1});
    }
    request.actions.insert(request.actions.end(), {{gate_record, Phase::early}, {50, Phase::early},
                                                   {60, Phase::early}});
    return request;
}

RunTemplateBindings bit_gate_bindings(const PreparedRequest& request) {
    return {request.identity, {}, LevelOutputBinding{60}, {}, {{gate_record, 0, {true, {}}}}};
}

bool evaluate_bit(const SemanticGraph& graph, ValueId value) {
    const auto& definition = graph.definitions.at(value.index);
    require(definition.width == Width::u1, "expected a U1 gate operand or result");
    if (const auto* constant = std::get_if<Constant>(&definition.op)) {
        return constant->value != 0;
    }
    if (const auto* invert = std::get_if<BitNot>(&definition.op)) {
        return !evaluate_bit(graph, invert->operand);
    }
    const auto& binary = std::get<Binary>(definition.op);
    const bool lhs = evaluate_bit(graph, binary.lhs);
    const bool rhs = evaluate_bit(graph, binary.rhs);
    require(binary.op == BitOp::bit_and || binary.op == BitOp::bit_or, "unexpected bit gate operator");
    return binary.op == BitOp::bit_and ? lhs && rhs : lhs || rhs;
}

void check_bit_gate_truth_table(std::uint32_t kind, std::uint32_t inputs, std::string_view name,
                                std::initializer_list<bool> expected) {
    require(expected.size() == (1u << inputs), "incomplete truth table");
    std::uint32_t pattern = 0;
    for (bool bit : expected) {
        const auto request = bit_gate_request(kind, inputs, pattern);
        const auto graph = build_run_graph(request, bit_gate_bindings(request));
        const auto& output = std::get<LevelOutput>(graph.effects.at(0).op);
        const auto& pack = std::get<Concatenate>(graph.definitions.at(output.value.index).op);
        const auto result = pack.low_to_high.front();
        const auto& definition = graph.definitions.at(result.index);
        require(definition.origin == Action{gate_record, Phase::early} && definition.boundary.complete,
                "gate output did not publish the settled definition");
        require(std::ranges::all_of(pack.low_to_high, [result](ValueId pin) { return pin == result; }),
                "pack did not read the wired gate output");
        if (evaluate_bit(graph, result) != bit) {
            throw std::runtime_error(std::string(name) + " truth table mismatch at row " + std::to_string(pattern));
        }
        (void)emit_run(graph, original_plan(graph));
        ++pattern;
    }
    std::cout << "PASS " << name << " truth table: " << pattern << " rows\n";
}

void check_bit_gate_truth_tables() {
    check_bit_gate_truth_table(1, 0, "off", {false});
    check_bit_gate_truth_table(4, 2, "and_bit", {false, false, false, true});
    check_bit_gate_truth_table(7, 2, "or_bit", {false, true, true, true});
    check_bit_gate_truth_table(8, 3, "or_3_bit", {false, true, true, true, true, true, true, true});
    check_bit_gate_truth_table(9, 2, "nor_bit", {true, false, false, false});
}

void check_bit_gate_rejections() {
    const auto gate = bit_gate_request(8, 3, 0);
    const auto bindings = bit_gate_bindings(gate);
    const auto gate_input = [](const Port& port) {
        return port.record_index == gate_record && port.direction == PortDirection::input && port.pin == 2;
    };
    const auto gate_output = [](const Port& port) {
        return port.record_index == gate_record && port.direction == PortDirection::output;
    };

    auto bad = gate;
    std::erase_if(bad.records, [](const ComponentRecord& record) { return record.index == 12; });
    std::erase_if(bad.actions, [](const Action& action) { return action.record_index == 12; });
    std::erase_if(bad.ports, [](const Port& port) { return port.net == 102; });
    expect_rejected(bad, bindings, "unsupported port arity at record 40");

    bad = gate;
    std::ranges::find_if(bad.ports, gate_input)->pin = 3;
    expect_rejected(bad, bindings, "missing template input pin");

    bad = gate;
    std::ranges::find_if(bad.ports, gate_input)->bits = 0;
    expect_rejected(bad, bindings, "unsupported net width");

    bad = gate;
    std::ranges::find_if(bad.records, [](const ComponentRecord& record) { return record.index == 12; })->kind = 61;
    for (auto& port : bad.ports) {
        if (port.net == 102) port.bits = 8;
    }
    auto wide_bindings = bindings;
    wide_bindings.level_inputs.push_back({12, LevelInputField::value, 0});
    expect_rejected(bad, wide_bindings, "template input width mismatch");

    bad = gate;
    std::erase_if(bad.ports, [](const Port& port) {
        return port.net == 102 && port.direction == PortDirection::output;
    });
    expect_rejected(bad, bindings, "net missing driver or reader");

    bad = gate;
    std::ranges::find_if(bad.ports, gate_output)->pin = 1;
    expect_rejected(bad, bindings, "missing template output pin");

    bad = gate;
    for (auto& port : bad.ports) {
        if (port.net == 120) port.bits = 8;
    }
    expect_rejected(bad, bindings, "template output width mismatch");

    bad = gate;
    std::erase_if(bad.ports, [](const Port& port) {
        return port.net == 120 && port.direction == PortDirection::input;
    });
    auto missing_boundary = bindings;
    missing_boundary.output_boundaries.clear();
    expect_rejected(bad, missing_boundary, "net missing driver or reader");

    bad = gate;
    bad.ports.push_back({10, PortDirection::output, 1, 120, 1});
    expect_rejected(bad, bindings, "unverified shared net drivers");
}
void check_unread_u2_equality_output() {
    constexpr auto in = PortDirection::input;
    constexpr auto out = PortDirection::output;
    PreparedRequest request{
        {"8875da0e88cc878cb0fce30cfb63d20c5500cae341608af4d786649b88c8eb21", "equal",
         "template-test", 10, 22, "synthetic-source"},
        {{26, 26, 1}}, {{26, in, 0, 100, 4}, {26, in, 1, 101, 4}, {26, out, 0, 120, 2}},
        {}, {{26, Phase::early}}, ActionOrderEvidence::observed_region,
    };
    RunTemplateBindings bindings{request.identity, {}, {}, {}, {{26, 0, {true, {}}}}};
    bindings.external_input_nets = {100, 101};
    const auto graph = build_run_graph(request, bindings);
    const auto& output = graph.definitions.at(graph.published_outputs.at(0).value.index);
    const auto& equal = graph.definitions.at(std::get<Convert>(output.op).operand.index);
    require(static_cast<std::uint32_t>(output.width) == 2 && equal.width == Width::u1 &&
                std::get<UnsignedCompare>(equal.op).relation == UnsignedRelation::equal,
            "U2 storage changed equality computation width");

    auto unknown = bindings;
    unknown.output_boundaries.front().readers.complete = false;
    expect_rejected(request, unknown, "unknown output boundary readers");
    auto outside = bindings;
    outside.output_boundaries.front().readers.has_out_of_region_readers = true;
    expect_rejected(request, outside, "U2 output carrying U1 requires a proven empty reader boundary");
    request.records.push_back({27, 26, 2});
    request.actions.push_back({27, Phase::early});
    request.ports.insert(request.ports.end(), {{27, in, 0, 120, 2}, {27, in, 1, 100, 4}, {27, out, 0, 121, 1}});
    bindings.output_boundaries.push_back({27, 0, {true, {}}});
    expect_rejected(request, bindings, "U2 output carrying U1 requires a proven empty reader boundary");
    std::cout << "PASS unread U2 equality output retains U1 operation\n";
}

void check_projected_splitter_outputs() {
    PreparedRequest request{
        {"8875da0e88cc878cb0fce30cfb63d20c5500cae341608af4d786649b88c8eb21", "splitter",
         "template-test", 10, 22, "synthetic-source"},
        {{4, 0, 0}, {5, 17, 6}}, {{5, PortDirection::input, 0, 100, 8}},
        {}, {{4, Phase::early}, {5, Phase::early}}, ActionOrderEvidence::observed_region,
    };
    RunTemplateBindings bindings{request.identity, {}, {}, {}, {}};
    bindings.external_input_nets = {100};
    for (std::uint32_t pin = 0; pin < 8; ++pin) {
        request.ports.push_back({5, PortDirection::output, pin, 120 + pin, 1});
        bindings.output_boundaries.push_back({5, pin, {true, {}, pin % 2 != 0}});
    }
    const auto graph = build_run_graph(request, bindings);
    require(graph.published_outputs.size() == 8, "wrong publication count");
    for (std::uint32_t pin = 0; pin < 8; ++pin) {
        const auto& output = graph.published_outputs.at(pin);
        const auto& definition = graph.definitions.at(output.value.index);
        require(output.action == request.actions.back() && output.pin == pin &&
                    std::get<ExtractBits>(definition.op).lsb == pin &&
                    definition.boundary.closed() == (pin % 2 == 0),
                "publication lost its origin, pin or boundary readers");
    }
    std::cout << "PASS splitter publication map with explicit empty and external boundaries\n";

    auto unknown = bindings;
    unknown.output_boundaries.back().readers.complete = false;
    expect_rejected(request, unknown, "unknown output boundary readers");
    auto wrong_pin = bindings;
    wrong_pin.output_boundaries.back().pin = 8;
    expect_rejected(request, wrong_pin, "net missing driver or reader");

    auto bad = graph;
    bad.published_outputs.front().action = request.actions.front();
    try {
        validate_graph(bad);
    } catch (const RunPlanError& error) {
        require(std::string_view(error.what()).find("invalid published output pin") !=
                    std::string_view::npos, error.what());
        std::cout << "PASS rejected publication with another action origin\n";
        return;
    }
    throw std::runtime_error("accepted publication with another action origin");
}

void check_cc_input_buffer() {
    constexpr auto in = PortDirection::input;
    constexpr auto out = PortDirection::output;
    PreparedRequest request{
        {"8875da0e88cc878cb0fce30cfb63d20c5500cae341608af4d786649b88c8eb21", "input_buffer",
         "template-test", 10, 22, "synthetic-source"},
        {{80, 80, 1}, {81, 80, 2}, {82, 80, 3}, {83, 80, 4}, {84, 80, 5}},
        {{80, in, 0, 510, 3}, {80, out, 0, 610, 3},
         {81, in, 0, 610, 3}, {81, out, 0, 611, 32},
         {82, in, 0, 1, 0}, {82, out, 0, 612, 1},
         {83, in, 0, 511, 1}, {83, out, 0, 613, 32},
         {84, in, 0, 511, 1}, {84, out, 0, 614, 1}},
        {}, {{80, Phase::early}, {81, Phase::early}, {82, Phase::early}, {83, Phase::early}, {84, Phase::early}},
        ActionOrderEvidence::observed_region,
    };
    RunTemplateBindings bindings{request.identity, {}, {}, {}, {
        {80, 0, {true, {}}}, {81, 0, {true, {}, true}}, {82, 0, {true, {}}},
        {83, 0, {true, {}}}, {84, 0, {true, {}}},
    }};
    bindings.external_input_nets = {510, 511};
    const auto graph = build_run_graph(request, bindings);
    require(graph.definitions.size() == 7 && graph.effects.empty(), "unexpected input buffer graph shape");
    require(graph.definitions.at(1).boundary.closed() && !graph.definitions.at(2).boundary.closed() &&
            graph.definitions.at(2).boundary.has_out_of_region_readers, "wrong input buffer boundary evidence");
    require(emit_run(graph, original_plan(graph)) ==
            "let runv0 = U3 (runin510)\n"
            "let runv1 = U3 (runv0)\n"
            "let runv2 = U32 (runv1)\n"
            "let runv3 = U1 (0)\n"
            "let runv4 = U1 (runin511)\n"
            "let runv5 = U32 (runv4)\n"
            "let runv6 = U1 (runv4)\n", "wrong input buffer emission");
    std::cout << "PASS cc_input_buffer same width, zero, U3/U1 widening, and shared settled reads\n";

    auto bad_bindings = bindings;
    bad_bindings.output_boundaries.front().readers.complete = false;
    expect_rejected(request, bad_bindings, "unknown input buffer boundary readers at record 80");
    bad_bindings = bindings;
    bad_bindings.external_input_nets.push_back(610);
    expect_rejected(request, bad_bindings, "external input net overlaps a local driver");

    auto bad = request;
    bad.ports.at(4).net = 0;
    expect_rejected(bad, bindings, "invalid input buffer disconnected port at record 82");
    bad = request;
    bad.ports.at(4).bits = 1;
    expect_rejected(bad, bindings, "invalid input buffer disconnected port at record 82");
    bad = request;
    bad.ports.at(3).bits = 8;
    expect_rejected(bad, bindings, "unsupported input buffer widths at record 81");
    bad = request;
    std::swap(bad.actions.at(0), bad.actions.at(1));
    expect_rejected(bad, bindings, "net read before final driver");
}

void check_guarded_drive_widths() {
    using enum PortDirection;
    const PreparedRequest request{
        {"8875da0e88cc878cb0fce30cfb63d20c5500cae341608af4d786649b88c8eb21", "guarded_word",
         "template-test", 10, 22, "synthetic-source"},
        {{4, 25, 7}}, {{4, input, 0, 8, 1}, {4, input, 1, 9, 24}, {4, output, 0, 10, 64}},
        {}, {{4, Phase::early}}, ActionOrderEvidence::captured_index_array,
    };
    RunTemplateBindings bindings{request.identity, {}, {}, {}, {{4, 0, {true, {}, true}}}};
    bindings.external_input_nets = {8, 9};
    bindings.shared_buses = {{10, 4, 0, {4}}};
    const auto graph = build_run_graph(request, bindings);
    const auto& halt = graph.effects.at(0);
    const auto& conflict = std::get<UnsignedCompare>(graph.definitions.at(halt.guard.value().index).op);
    const auto& value = graph.definitions.at(conflict.lhs.index);
    const auto& intersection = graph.definitions.at(conflict.rhs.index);
    require(graph.effects.size() == 1 && std::holds_alternative<Halt>(halt.op) &&
            value.width == Width::u64 && value.boundary.complete && intersection.width == Width::u64,
            "singleton U64 switch did not settle a U64 value and intersection");
    const auto& accumulation = std::get<Select>(intersection.op);
    const auto& initial = graph.definitions.at(accumulation.when_false.index);
    require(initial.width == Width::u64 && std::holds_alternative<BitNot>(initial.op),
            "wide intersection must start with the full-width complement of zero");
    require(std::ranges::any_of(graph.definitions, [&](const Definition& def) {
        const auto* convert = std::get_if<Convert>(&def.op);
        return def.width == Width::u64 && convert &&
               graph.definitions.at(convert->operand.index).width == Width::u24;
    }), "switch did not convert its U24 data pin to its U64 output width");
    (void)emit_run(graph, original_plan(graph));
    std::cout << "PASS singleton word switch converts U24 to U64 and initializes all 64 AND bits\n";

    auto wrong_width = request;
    wrong_width.records.front().kind = 12;
    expect_rejected(wrong_width, bindings, "switch width disagrees with kind");
}
}  // namespace

int main() {
    try {
        check_build_run_graph();
        check_bit_gate_truth_tables();
        check_bit_gate_rejections();
        check_unread_u2_equality_output();
        check_projected_splitter_outputs();
        check_cc_input_buffer();
        check_guarded_drive_widths();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL run templates: " << error.what() << '\n';
        return 1;
    }
}
