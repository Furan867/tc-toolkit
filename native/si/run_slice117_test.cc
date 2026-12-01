#include "run_templates.hh"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string_view>

namespace {
using namespace tc::si;

struct Endpoint { std::uint32_t net, bits; };
struct Vector { std::uint64_t input, expected; };
struct Case {
    std::uint32_t index;
    std::int64_t permanent_id;
    StaticIndexerFields fields;
    Endpoint data, width, offset, output;
    std::string_view reference;
    std::array<Vector, 3> vectors;
};

constexpr Case cases[]{
#include "run_slice117_cases.inc"
};

struct Fixture {
    PreparedRequest request;
    RunTemplateBindings bindings;
};

Fixture make_fixture() {
    Fixture fixture{
        {{"8875da0e88cc878cb0fce30cfb63d20c5500cae341608af4d786649b88c8eb21", "slice117",
          "offline", 0, 2, "fixture-source"}, {}, {}, {}, {}, ActionOrderEvidence::observed_region},
        {},
    };
    auto& [request, bindings] = fixture;
    bindings.request = request.identity;
    for (const auto& row : cases) {
        constexpr auto in = PortDirection::input;
        constexpr auto out = PortDirection::output;
        request.records.push_back({row.index, 117, row.permanent_id, row.fields});
        request.actions.push_back({row.index, Phase::early});
        request.ports.insert(request.ports.end(), {
            {row.index, in, 0, row.data.net, row.data.bits},
            {row.index, in, 1, row.width.net, row.width.bits},
            {row.index, in, 2, row.offset.net, row.offset.bits},
            {row.index, out, 0, row.output.net, row.output.bits},
        });
        bindings.static_indexer_external_nets.push_back(row.data.net);
        bindings.output_boundaries.push_back({row.index, 0, {}});
    }
    // Keep the order supplied by actions independent of record and port table iteration.
    std::ranges::reverse(request.records);
    std::ranges::reverse(request.ports);
    return fixture;
}

void require(bool condition, std::string_view message) {
    if (!condition) throw std::runtime_error(std::string(message));
}

template<class Test>
void expect_rejected(Test test, std::string_view diagnostic) {
    try {
        test();
    } catch (const RunPlanError& error) {
        require(std::string_view(error.what()).starts_with(diagnostic), error.what());
        std::cout << "PASS rejected " << error.what() << '\n';
        return;
    }
    throw std::runtime_error("accepted invalid slice fixture: " + std::string(diagnostic));
}

Port& port(Fixture& fixture, std::uint32_t record, std::uint32_t pin) {
    return *std::ranges::find_if(fixture.request.ports, [=](const Port& p) {
        return p.record_index == record && p.direction == PortDirection::input && p.pin == pin;
    });
}

void check_rejections(const Fixture& fixture, const SemanticGraph& graph) {
    const auto reject = [&](const Fixture& bad, std::string_view diagnostic) {
        expect_rejected([&] { (void)build_run_graph(bad.request, bad.bindings); }, diagnostic);
    };
    auto bad = fixture;
    port(bad, 249, 2).bits = port(bad, 249, 1).bits;
    reject(bad, "unsupported static indexer shape");
    bad = fixture;
    port(bad, 249, 1).bits = 2;
    reject(bad, "unsupported static indexer port roles or output width");
    bad = fixture;
    port(bad, 687, 2).net = 890;
    reject(bad, "unsupported static indexer shape");
    bad = fixture;
    port(bad, 687, 1).bits = 32;
    auto& out = *std::ranges::find_if(bad.request.ports, [](const Port& p) {
        return p.record_index == 687 && p.direction == PortDirection::output;
    });
    out.bits = 32;
    bad.request.records.back().static_indexer->output_bits = 32;
    reject(bad, "unsupported static indexer shape");
    bad = fixture;
    port(bad, 687, 2).pin = 1;
    reject(bad, "duplicate port binding");
    bad = fixture;
    bad.request.records.front().static_indexer->output_bits = 16;
    reject(bad, "unsupported static indexer port roles or output width");
    bad = fixture;
    bad.request.records.front().static_indexer->config_length = 1;
    reject(bad, "unsupported static indexer record fields");
    bad = fixture;
    bad.request.records.front().static_indexer.reset();
    reject(bad, "unsupported static indexer record fields");
    bad = fixture;
    bad.bindings.static_indexer_external_nets.push_back(port(bad, 249, 2).net);
    reject(bad, "unknown static indexer external net");
    bad = fixture;
    bad.bindings.static_indexer_external_nets.pop_back();
    reject(bad, "net missing driver or reader");
    bad = fixture;
    bad.bindings.output_boundaries.pop_back();
    reject(bad, "net missing driver or reader");

    for (Width width : {Width::u12, Width::u16, Width::u20, Width::u24, Width::u27, Width::u64}) {
        auto storage = graph;
        storage.request.state_slots.push_back({{0}, width, 0});
        expect_rejected([&] { validate_graph(storage); }, "unsupported run storage width");
        storage = graph;
        storage.definitions.front().width = width;
        storage.definitions.front().op = Input{0};
        expect_rejected([&] { validate_graph(storage); }, "unsupported run storage width");
    }
    for (const EffectOp& effect : {EffectOp{Output{0, {1}}}, EffectOp{ReplayWrite{0, {1}}}}) {
        auto storage = graph;
        storage.effects.push_back({{0}, storage.request.actions.back(), {}, effect});
        storage.original_order.push_back(EffectId{0});
        expect_rejected([&] { validate_graph(storage); }, "unsupported run storage width");
    }
}

void check_graph(const SemanticGraph& graph) {
    require(graph.effects.empty(), "slice created a runtime effect");
    require(graph.definitions.size() == 2 * std::size(cases), "slice created a metadata reader");
    require(graph.original_order.size() == graph.definitions.size(), "incomplete slice original order");
    for (std::size_t i = 0; i < std::size(cases); ++i) {
        const auto& row = cases[i];
        const auto& input = graph.definitions.at(2 * i);
        const auto& result = graph.definitions.at(2 * i + 1);
        const auto origin = Action{row.index, Phase::early};
        require(input.origin == origin && result.origin == origin &&
                graph.original_order[2 * i] == Step{input.id} && graph.original_order[2 * i + 1] == Step{result.id},
                "slice changed observed original order");
        require(std::get<ExternalInput>(input.op).net == row.data.net &&
                static_cast<std::uint32_t>(input.width) == row.data.bits &&
                static_cast<std::uint32_t>(result.width) == row.output.bits && !result.boundary.complete,
                "slice lost its input, output width or boundary");
        const auto operand = input.width == Width::u32 ? std::get<ExtractBits>(result.op).operand
                                                       : std::get<Convert>(result.op).operand;
        require(operand == input.id, "slice did not read from in0");
    }
}

void check_local_driver(Fixture fixture) {
    auto& [request, bindings] = fixture;
    constexpr Action early{247, Phase::early}, late{700, Phase::late};
    request.records.insert(request.records.end(), {{247, 55, 1}, {700, 55, -1}});
    request.ports.insert(request.ports.end(), {
        {247, PortDirection::output, 0, 2074, 32}, {700, PortDirection::input, 0, 2074, 32},
    });
    request.actions.insert(request.actions.begin(), early);
    request.actions.push_back(late);
    request.state_slots = {{{0}, Width::u32, 0}, {{1}, Width::u32, 4}};
    bindings.state_pairs = {{247, 700, {0}, {1}}};
    expect_rejected([&] { (void)build_run_graph(request, bindings); }, "invalid static indexer external net");
    std::erase(bindings.static_indexer_external_nets, 2074u);
    const auto graph = build_run_graph(request, bindings);
    const auto result = std::ranges::find_if(graph.definitions, [](const Definition& d) {
        return d.origin == Action{249, Phase::early};
    });
    require(result != graph.definitions.end(), "missing slice with local data driver");
    const auto& input = graph.definitions.at(std::get<ExtractBits>(result->op).operand.index);
    require(input.origin == early && std::holds_alternative<StateRead>(input.op), "slice ignored local data driver");
    (void)emit_run(graph, original_plan(graph));
    std::cout << "PASS local U32 driver supplies slice in0\n";
}

void write_program(const std::filesystem::path& path, const SemanticGraph& graph, bool reference) {
    std::ofstream out;
    out.exceptions(std::ios::failbit | std::ios::badbit);
    out.open(path, std::ios::binary);
    out << "const #TEST_BASE = Ptr 0x18000000000\nrun_sim: while true {\n";
    for (std::size_t i = 0; i < std::size(cases); ++i) {
        const auto& row = cases[i];
        out << "let " << (reference ? "vid" : "runin") << row.data.net << " = load(<U" << row.data.bits
            << ">, #TEST_BASE + " << 8 * i << ")\n";
    }
    if (reference) {
        for (const auto& row : cases) out << row.reference << '\n';
    } else {
        out << emit_run(graph, original_plan(graph));
    }
    for (std::size_t i = 0; i < std::size(cases); ++i) {
        const auto& row = cases[i];
        out << "store(#TEST_BASE + " << 128 + 8 * i << ", U64 "
            << (reference ? "vid" : "runv")
            << (reference ? row.output.net : graph.definitions.at(2 * i + 1).id.index) << ")\n";
    }
    out << "break\n}\n";
    out.close();
}

void write_vectors(const std::filesystem::path& path) {
    std::ofstream out;
    out.exceptions(std::ios::failbit | std::ios::badbit);
    out.open(path, std::ios::binary);
    for (std::size_t i = 0; i < std::size(cases); ++i) {
        const auto& row = cases[i];
        for (const auto& entry : row.vectors) {
            out << i << ' ' << row.index << ' ' << entry.input << ' ' << entry.expected << '\n';
        }
    }
    out.close();
}
}  // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 2, "usage: run_slice117_test OUTPUT_DIRECTORY");
        const std::filesystem::path work = argv[1];
        const auto fixture = make_fixture();
        const auto graph = build_run_graph(fixture.request, fixture.bindings);
        check_graph(graph);
        check_rejections(fixture, graph);
        check_local_driver(fixture);
        auto substituted = fixture;
        const auto donor = port(substituted, 257, 2);
        auto& target = port(substituted, 249, 2);
        target.net = donor.net;
        target.bits = donor.bits;
        const auto bad_graph = build_run_graph(substituted.request, substituted.bindings);
        write_program(work / "cross-record.si", bad_graph, false);
        write_program(work / "candidate.si", graph, false);
        write_program(work / "reference.si", graph, true);
        write_vectors(work / "vectors.txt");
        std::cout << "PASS all 13 ordinary kind 117 records in observed order\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL run slice117: " << error.what() << '\n';
        return 1;
    }
}
