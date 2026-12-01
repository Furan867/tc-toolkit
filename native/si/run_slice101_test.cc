#include "run_templates.hh"

#include <algorithm>
#include <fstream>
#include <iostream>
#include <map>
#include <string_view>

namespace {
using namespace tc::si;

void require(bool condition, std::string_view message) {
    if (!condition) throw std::runtime_error(std::string(message));
}

void emit_fixture(std::istream& packet) {
    PreparedRequest request{{}, {}, {}, {}, {}, ActionOrderEvidence::observed_region};
    auto& id = request.identity;
    unsigned count = 0;
    packet >> id.build >> id.board >> id.session >> id.pid >> id.request_index >> id.source_sha256
           >> count;
    require(count == 50, "invalid slice101 packet count");
    RunTemplateBindings bindings{id, {}, {}, {}, {}};
    for (unsigned i = 0; i < count; ++i) {
        ComponentRecord record{};
        StaticIndexerFields fields{};
        SavedStaticIndexerBinding config{};
        Port data{}, output{};
        packet >> record.index >> record.kind >> record.permanent_id
               >> fields.output_bits >> fields.config_length >> fields.config_payload
               >> config.record_index >> config.permanent_id >> config.lsb_offset
               >> data.pin >> data.net >> data.bits >> output.pin >> output.net >> output.bits;
        require(static_cast<bool>(packet), "invalid slice101 packet row");
        record.static_indexer = fields;
        data.record_index = output.record_index = record.index;
        data.direction = PortDirection::input;
        output.direction = PortDirection::output;
        request.records.push_back(record);
        request.actions.push_back({record.index, Phase::early});
        request.ports.insert(request.ports.end(), {data, output});
        bindings.saved_static_indexers.push_back(config);
        bindings.output_boundaries.push_back({record.index, 0, {}});
        if (std::find(bindings.static_indexer_external_nets.begin(),
                      bindings.static_indexer_external_nets.end(), data.net) ==
            bindings.static_indexer_external_nets.end()) {
            bindings.static_indexer_external_nets.push_back(data.net);
        }
    }
    require((packet >> std::ws).peek() == std::char_traits<char>::eof(),
            "trailing slice101 packet data");
    const auto graph = build_run_graph(std::move(request), bindings);
    std::map<std::uint32_t, ValueId> results;
    for (const auto& def : graph.definitions) {
        if (!std::holds_alternative<ExternalInput>(def.op)) {
            require(results.emplace(def.origin.record_index, def.id).second,
                    "slice101 action defined more than one result");
        }
    }
    require(graph.effects.empty() && results.size() == count &&
            graph.definitions.size() == count + bindings.static_indexer_external_nets.size(),
            "unexpected slice101 graph shape");
    for (const auto& action : graph.request.actions) {
        std::cout << action.record_index << ' ' << results.at(action.record_index).index << '\n';
    }
    std::cout << emit_run(graph, original_plan(graph));
}
}  // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 2, "usage: run_slice101_test PACKET");
        std::ifstream packet(argv[1]);
        emit_fixture(packet);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL slice101: " << error.what() << '\n';
        return 1;
    }
}
