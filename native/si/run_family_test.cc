#include "prepared_run_test_input.hh"
#include "run_templates.hh"

#include <fstream>
#include <iostream>
#include <map>
#include <string_view>
#include <utility>

namespace {
using namespace tc::si;
using namespace tc::si::test_input;
using Pin = std::pair<std::uint32_t, std::uint32_t>;

void write_origins(const char* path, const SemanticGraph& graph) {
    std::ofstream output;
    output.exceptions(std::ios::failbit | std::ios::badbit);
    output.open(path, std::ios::binary);
    for (const auto& step : graph.original_order) {
        const auto id = std::get<ValueId>(step);
        const auto& definition = graph.definitions.at(id.index);
        require(definition.id == id, "origin report definition index mismatch");
        output << id.index << ' ' << definition.origin.record_index << '\n';
    }
    output.close();
}

void emit_fixture(std::istream& input, const char* origins_path) {
    auto request = read_prepared_request(input, 4096, 16384);
    RunTemplateBindings bindings{request.identity, {}, {}, {}, {}};
    require(request.state_slots.empty(), "family fixture cannot observe state effects");
    std::map<std::uint32_t, ComponentRecord*> records;
    for (auto& record : request.records) records.emplace(record.index, &record);
    const auto saved_count = count(input, "saved_static_indexers", 4096);
    for (std::uint32_t entry = 0; entry < saved_count; ++entry) {
        StaticIndexerFields fields{};
        SavedStaticIndexerBinding saved{};
        read(input, fields.output_bits, fields.config_length, fields.config_payload,
             saved.record_index, saved.permanent_id, saved.lsb_offset);
        const auto record = records.find(saved.record_index);
        require(record != records.end() && !record->second->static_indexer,
                "invalid saved static indexer binding record");
        record->second->static_indexer = fields;
        bindings.saved_static_indexers.push_back(saved);
    }
    const auto configured_count = count(input, "configured_static_indexers", 4096);
    for (std::uint32_t entry = 0; entry < configured_count; ++entry) {
        std::uint32_t index = 0;
        StaticIndexerFields fields{};
        read(input, index, fields.output_bits, fields.config_length, fields.config_payload);
        const auto record = records.find(index);
        require(record != records.end() && record->second->kind == 117 && !record->second->static_indexer,
                "invalid configured static indexer binding record");
        record->second->static_indexer = fields;
    }
    const auto static_eval_count = count(input, "static_evals", 4096);
    for (std::uint32_t entry = 0; entry < static_eval_count; ++entry) {
        std::uint32_t index = 0;
        ConstantFields fields{};
        read(input, index, fields.word_size, fields.config_length);
        const auto record = records.find(index);
        require(record != records.end() && record->second->kind == 94 && !record->second->constant,
                "invalid static eval binding record");
        record->second->constant = fields;
    }
    bindings.saved_constants.resize(count(input, "saved_constants", 4096));
    for (auto& saved : bindings.saved_constants) {
        ConstantFields fields{};
        read(input, saved.record_index, saved.permanent_id, fields.word_size, fields.config_length,
             saved.setting);
        const auto record = records.find(saved.record_index);
        require(record != records.end() && !record->second->constant,
                "invalid saved constant binding record");
        record->second->constant = fields;
    }
    bindings.external_input_nets.resize(count(input, "external_input_nets", 16384));
    for (auto& net : bindings.external_input_nets) read(input, net);
    bindings.output_boundaries.resize(count(input, "output_boundaries", 16384));
    std::map<Pin, BoundaryReaders> boundaries;
    for (auto& boundary : bindings.output_boundaries) {
        read(input, boundary.record_index, boundary.pin, boundary.readers.complete,
             boundary.readers.has_out_of_region_readers);
        require(boundaries.emplace(Pin{boundary.record_index, boundary.pin}, boundary.readers).second,
                "duplicate fixture output boundary");
    }
    finish(input);

    const auto graph = build_run_graph(std::move(request), bindings);
    require(graph.effects.empty(), "family fixture cannot observe graph effects");
    std::map<std::uint32_t, std::map<std::uint32_t, ValueId>> outputs;
    for (const auto& output : graph.published_outputs) {
        const auto& definition = graph.definitions.at(output.value.index);
        const auto boundary = boundaries.find({output.action.record_index, output.pin});
        require(boundary != boundaries.end() && boundary->second.complete &&
                    definition.boundary.complete == boundary->second.complete &&
                    definition.boundary.readers == boundary->second.readers &&
                    definition.boundary.has_out_of_region_readers == boundary->second.has_out_of_region_readers,
                "family result did not preserve complete output boundary evidence");
        outputs[output.action.record_index].emplace(output.pin, output.value);
        boundaries.erase(boundary);
    }
    require(boundaries.empty(), "family fixture has unpublished output boundaries");
    std::string result;
    for (const auto& action : graph.request.actions) {
        const auto record = outputs.find(action.record_index);
        if (record == outputs.end()) continue;
        for (const auto& [pin, value] : record->second) {
            result += "RESULT " + std::to_string(action.record_index) + ' ' + std::to_string(pin) +
                      ' ' + std::to_string(value.index) + '\n';
        }
    }
    result += emit_run(graph, original_plan(graph));
    if (origins_path) write_origins(origins_path, graph);
    std::cout << result;
}
}  // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 2 || (argc == 4 && std::string_view(argv[2]) == "--origins"),
                "usage: run_family_test PREPARED [--origins PATH]");
        std::ifstream input(argv[1]);
        emit_fixture(input, argc == 4 ? argv[3] : nullptr);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL family fixture: " << error.what() << '\n';
        return 1;
    }
}
