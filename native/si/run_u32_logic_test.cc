#include "run_templates.hh"

#include <algorithm>
#include <fstream>
#include <iostream>
#include <map>
#include <string_view>

namespace {
using namespace tc::si;

constexpr auto in = PortDirection::input;
constexpr auto out = PortDirection::output;
constexpr auto early = Phase::early;
constexpr auto late = Phase::late;

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void reject(const PreparedRequest& request, const RunTemplateBindings& bindings, std::string_view diagnostic) {
    try {
        (void)build_run_graph(request, bindings);
    } catch (const RunPlanError& error) {
        require(std::string_view(error.what()).find(diagnostic) != std::string_view::npos, error.what());
        std::cout << "PASS rejected " << error.what() << '\n';
        return;
    }
    throw std::runtime_error("accepted invalid U32 logic topology");
}

void check_dependency(const SemanticGraph& graph, const Port& port, ValueId operand) {
    const auto driver = std::ranges::find_if(graph.request.ports, [&](const Port& other) {
        return other.direction == out && other.net == port.net;
    });
    require(driver != graph.request.ports.end() &&
            graph.definitions.at(operand.index).origin.record_index == driver->record_index,
            "logic operand has wrong producer");
}

void check_operations(const SemanticGraph& graph, const std::vector<ComponentRecord>& gates) {
    const std::map<std::uint32_t, BitOp> binary_ops{{19, BitOp::bit_or}, {20, BitOp::bit_and}, {23, BitOp::bit_xor}};
    const std::map<std::uint32_t, ShiftOp> shift_ops{{33, ShiftOp::logical_left}, {34, ShiftOp::logical_right},
                                                    {37, ShiftOp::arithmetic_right}};
    for (const auto& gate : gates) {
        const auto def = std::ranges::find_if(graph.definitions, [&](const Definition& value) {
            return value.origin == Action{gate.index, early};
        });
        const bool compare = gate.kind == 26 || gate.kind == 27 || gate.kind == 28;
        const auto width = compare ? Width::u1 : Width::u32;
        require(def != graph.definitions.end() && def->width == width, "missing or mistyped U32 gate definition");
        const auto pin = [&](std::uint32_t number) -> const Port& {
            const auto p = std::ranges::find_if(graph.request.ports, [&](const Port& port) {
                return port.record_index == gate.index && port.direction == in && port.pin == number;
            });
            require(p != graph.request.ports.end(), "missing fixture input pin");
            return *p;
        };
        if (gate.kind == 18) {
            check_dependency(graph, pin(0), std::get<BitNot>(def->op).operand);
        } else if (gate.kind == 28) {
            const auto& op = std::get<SignedLess32>(def->op);
            check_dependency(graph, pin(0), op.lhs);
            check_dependency(graph, pin(1), op.rhs);
        } else if (compare) {
            const auto& op = std::get<UnsignedCompare>(def->op);
            require(op.relation == (gate.kind == 26 ? UnsignedRelation::equal : UnsignedRelation::less),
                    "wrong U32 comparison");
            check_dependency(graph, pin(0), op.lhs);
            check_dependency(graph, pin(1), op.rhs);
        } else if (shift_ops.contains(gate.kind)) {
            const auto& op = std::get<WordShift>(def->op);
            require(op.op == shift_ops.at(gate.kind), "wrong U32 shift");
            check_dependency(graph, pin(0), op.word);
            check_dependency(graph, pin(1), op.count);
        } else {
            const auto& binary = std::get<Binary>(def->op);
            require(binary.op == binary_ops.at(gate.kind), "wrong U32 binary operation");
            check_dependency(graph, pin(0), binary.lhs);
            check_dependency(graph, pin(1), binary.rhs);
        }
    }
}

void check_rejections(const PreparedRequest& request, const RunTemplateBindings& bindings,
                      const ComponentRecord& binary_gate) {
    const auto is_rhs = [&](const Port& p) {
        return p.record_index == binary_gate.index && p.direction == in && p.pin == 1;
    };
    const auto rhs = std::ranges::find_if(request.ports, is_rhs);
    require(rhs != request.ports.end(), "missing fixture binary RHS");
    const auto offset = rhs - request.ports.begin();
    auto bad = request;
    bad.ports.at(offset).pin = 2;
    reject(bad, bindings, "missing template input pin");
    bad = request;
    std::erase_if(bad.ports, is_rhs);
    reject(bad, bindings, "unsupported port arity");
    bad = request;
    bad.ports.at(offset).net = 0;
    bad.ports.at(offset).bits = 0;
    reject(bad, bindings, "unsupported net width");
    bad = request;
    bad.ports.at(offset).net = 0;
    reject(bad, bindings, "net missing driver or reader");
    bad = request;
    bad.records.push_back({900, 1, 900});
    bad.actions.insert(bad.actions.begin(), {900, early});
    constexpr std::uint32_t wrong_width_net = 0xffffff00;
    bad.ports.push_back({900, out, 0, wrong_width_net, 1});
    bad.ports.at(offset).net = wrong_width_net;
    bad.ports.at(offset).bits = 1;
    reject(bad, bindings, "template input width mismatch");
    bad = request;
    const auto output = std::ranges::find_if(request.ports, [&](const Port& port) {
        return port.record_index == binary_gate.index && port.direction == out;
    });
    require(output != request.ports.end(), "missing fixture output pin");
    for (auto& port : bad.ports) {
        if (port.net == output->net) port.bits = 8;
    }
    reject(bad, bindings, "template output width mismatch");
    bad = request;
    bad.ports.push_back({binary_gate.index, out, 1, output->net, 32});
    reject(bad, bindings, "unverified shared net drivers");
    bad = request;
    const auto action = std::ranges::find(bad.actions, Action{binary_gate.index, early});
    require(action != bad.actions.end(), "missing fixture gate action");
    std::iter_swap(bad.actions.begin(), action);
    reject(bad, bindings, "net read before final driver");
}

void emit_fixture(std::istream& packet, std::ostream& program) {
    PreparedRequest request{{}, {}, {}, {}, {}, ActionOrderEvidence::observed_region};
    auto& id = request.identity;
    packet >> id.build >> id.board >> id.session >> id.pid >> id.request_index >> id.source_sha256;
    RunTemplateBindings bindings{id, {}, {}, {}, {}};
    std::uint32_t gate_count = 0, seed_count = 0;
    packet >> gate_count >> seed_count;
    require(gate_count > 0 && seed_count > 0, "empty U32 fixture");
    std::vector<std::uint32_t> seeds(seed_count);
    for (auto& seed : seeds) packet >> seed;

    // Extend the U32 delay fixture's unaligned state/cache pair at offsets 1 and 5.
    for (std::uint32_t i = 0; i < seed_count; ++i) {
        const auto reader = 1000 + 2 * i;
        const auto writer = reader + 1;
        const auto permanent = static_cast<std::int64_t>(i + 1);
        const StateSlotId state{2 * i}, cache{2 * i + 1};
        request.records.push_back({reader, 55, permanent});
        request.records.push_back({writer, 55, -permanent});
        request.state_slots.push_back({state, Width::u32, 1 + 8 * i});
        request.state_slots.push_back({cache, Width::u32, 5 + 8 * i});
        request.actions.push_back({reader, early});
        request.ports.push_back({reader, out, 0, seeds[i], 32});
        bindings.state_pairs.push_back({reader, writer, state, cache});
    }
    std::vector<ComponentRecord> gates(gate_count);
    std::vector<std::uint32_t> comparisons;
    std::uint32_t word_results = 0;
    for (auto& gate : gates) {
        std::uint32_t port_count = 0;
        packet >> gate.index >> gate.kind >> gate.permanent_id >> port_count;
        request.records.push_back(gate);
        request.actions.push_back({gate.index, early});
        for (std::uint32_t j = 0; j < port_count; ++j) {
            std::string direction;
            Port port{gate.index, in, 0, 0, 0};
            packet >> direction >> port.pin >> port.net >> port.bits;
            require(direction == "in" || direction == "out", "invalid fixture port direction");
            if (direction == "out") {
                port.direction = out;
                if (port.bits == 1) {
                    comparisons.push_back(port.net);
                } else {
                    require(port.bits == 32 && word_results < seed_count, "fixture needs one commit slot per word");
                    request.ports.push_back({1001 + 2 * word_results++, in, 0, port.net, 32});
                }
            }
            request.ports.push_back(port);
        }
    }
    require(static_cast<bool>(packet), "invalid U32 logic packet");
    // The byte sink gives each comparison a reader and preserves every result in its own bit.
    constexpr std::uint32_t pack = 800, sink = 801, packed_net = 3000;
    require(!comparisons.empty() && comparisons.size() <= 8, "fixture comparison byte is out of range");
    comparisons.resize(8, comparisons.back());
    request.records.insert(request.records.end(), {{pack, 16, pack}, {sink, 69, sink}});
    request.actions.insert(request.actions.end(), {{pack, early}, {sink, early}});
    for (std::uint32_t pin = 0; pin < comparisons.size(); ++pin) {
        request.ports.push_back({pack, in, pin, comparisons[pin], 1});
    }
    request.ports.insert(request.ports.end(), {{pack, out, 0, packed_net, 8}, {sink, in, 0, packed_net, 8}});
    bindings.level_output = LevelOutputBinding{sink};
    for (std::uint32_t i = 0; i < seed_count; ++i) {
        const auto writer = 1001 + 2 * i;
        request.actions.push_back({writer, late});
        if (i >= word_results) request.ports.push_back({writer, in, 0, seeds[i], 32});
    }
    const auto graph = build_run_graph(request, bindings);
    check_operations(graph, gates);
    const auto shared_input_gate = std::ranges::find_if(gates, [](const ComponentRecord& gate) {
        return gate.index == 341;
    });
    require(shared_input_gate != gates.end(), "missing shared-input gate 341");
    check_rejections(request, bindings, *shared_input_gate);
    auto reversed = request;
    const auto producer = std::ranges::find(reversed.actions, Action{399, early});
    const auto consumer = std::ranges::find(reversed.actions, Action{400, early});
    require(producer != reversed.actions.end() && consumer != reversed.actions.end(), "missing internal edge");
    std::iter_swap(producer, consumer);
    reject(reversed, bindings, "net read before final driver");
    program << "const #RUN_INPUT = Ptr 0x18000000000\n"
               "const #SIMULATION_STATE = #RUN_INPUT + 16\n"
               "type Output Struct {\n    output: U8,\n    output_is_z: Bool,\n}\n"
               "var level_output = Output {}\n"
               "run_sim: while true {\n"
            << emit_run(graph, original_plan(graph))
            << "store(#RUN_INPUT + 1, level_output.output)\nbreak\n}\n";
    std::cout << "PASS " << gates.size() << " U32 logic definitions and pin dependencies\n";
}
}  // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 3, "usage: run_u32_logic_test PACKET OUTPUT_SI");
        std::ifstream packet(argv[1]);
        std::ofstream program(argv[2]);
        program.exceptions(std::ios::badbit | std::ios::failbit);
        emit_fixture(packet, program);
        program.close();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL U32 logic: " << error.what() << '\n';
        return 1;
    }
}
