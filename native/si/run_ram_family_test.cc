#include "prepared_run_test_input.hh"
#include "run_templates.hh"

#include <algorithm>
#include <fstream>
#include <iostream>
#include <string_view>
#include <utility>

namespace {
using namespace tc::si;
using namespace tc::si::test_input;

void emit_fixture(std::istream& in, std::string_view mutation) {
    auto request = read_prepared_request(in, 256, 2048, 7);
    RunTemplateBindings bindings{request.identity, {}, {}, {}, {}};
    for (auto& record : request.records) {
        if (record.kind == 118) {
            auto& fields = record.ram_region.emplace();
            read(in, fields.bytes, fields.forward);
        } else if (record.kind == 54 || record.kind == 56) {
            auto& fields = record.ram_port.emplace();
            read(in, fields.region_record, fields.region_bytes, fields.value_bits,
                 fields.cache_offset, fields.cache_bytes);
        }
    }
    for (auto& slot : request.state_slots) {
        std::uint32_t width = 0;
        read(in, width);
        slot.width = static_cast<Width>(width);
    }
    bindings.external_input_nets.resize(count(in, "external", 32));
    for (auto& net : bindings.external_input_nets) read(in, net);
    bindings.shared_buses.resize(count(in, "ram_buses", 8));
    for (auto& bus : bindings.shared_buses) {
        read(in, bus.net);
        bus.contributors.resize(count(in, "drivers", 8));
        require(!bus.contributors.empty(), "empty RAM bus fixture");
        for (auto& index : bus.contributors) read(in, index);
        bus.tail_record = bus.contributors.back();
        bus.tail_pin = 0;
        bindings.output_boundaries.push_back({bus.tail_record, bus.tail_pin, {true, {}, true}});
    }
    if (std::ranges::any_of(request.records, [](const auto& record) { return record.index == 290; })) {
        bindings.output_boundaries.push_back({290, 0, {true, {}, true}});
    }
    finish(in);
    if (mutation == "wrong_request") {
        ++bindings.request.pid;
    } else if (mutation == "missing_bus") {
        bindings.shared_buses.clear();
    } else if (mutation == "wrong_order") {
        auto bus = std::ranges::find(bindings.shared_buses, 2154u, &SharedBusBinding::net);
        std::swap(bus->contributors.at(0), bus->contributors.at(1));
    } else if (mutation == "projected_real_load") {
        const auto load = std::ranges::find(request.records, 28u, &ComponentRecord::index);
        bindings.projected_guarded_drives.push_back({load->index, load->permanent_id, 0, {load->index}});
    } else if (mutation == "delay_uses_ram_cache") {
        // A real cache consumed by another binding must still be claimed by its RAM load.
        const auto slot = std::ranges::find(request.state_slots, StateSlotId{28}, &StateSlot::id);
        const auto other_slot = std::ranges::find(request.state_slots, StateSlotId{3}, &StateSlot::id);
        request.records.push_back({1000, 55, 1});
        request.records.push_back({1001, 55, -1});
        bindings.state_pairs.push_back({1000, 1001, other_slot->id, slot->id});
    } else if (mutation == "missing_cache") {
        request.state_slots.pop_back();
    } else if (mutation == "wrong_region") {
        auto found = std::ranges::find_if(request.records, [](const auto& r) { return r.index == 28; });
        found->ram_port->region_record = 1;
    } else if (mutation == "unknown_option_pin") {
        auto found = std::ranges::find_if(request.ports, [](const auto& p) {
            return p.record_index == 5 && p.direction == PortDirection::input && p.pin == 3;
        });
        found->bits = 1;
    }
    auto graph = build_run_graph(std::move(request), bindings);
    auto plan = original_plan(graph);
    if (mutation == "stale_region") {
        auto found = std::ranges::find_if(graph.definitions, [](const auto& d) {
            return std::holds_alternative<RamLoad>(d.op);
        });
        ++std::get<RamLoad>(found->op).source.version;
    } else if (mutation == "unguarded_commit") {
        auto found = std::ranges::find_if(graph.effects, [](const auto& e) {
            return std::holds_alternative<RamCommit>(e.op);
        });
        found->guard.reset();
    } else if (mutation == "missing_replay_effect" || mutation == "missing_cache_effect") {
        const auto found = std::ranges::find_if(graph.effects, [&](const auto& effect) {
            return mutation == "missing_replay_effect" ? std::holds_alternative<RamOffsetReplay>(effect.op)
                                                        : std::holds_alternative<CacheWrite>(effect.op);
        });
        std::erase(graph.original_order, Step{found->id});
        graph.effects.erase(found);
        plan.blocks.front().steps = graph.original_order;
    } else if (mutation == "missing_replay") {
        const auto found = std::ranges::find_if(graph.effects, [](const auto& e) {
            return std::holds_alternative<RamOffsetReplay>(e.op);
        });
        std::erase(plan.blocks.front().steps, Step{found->id});
    } else if (mutation == "missing_commit") {
        const auto found = std::ranges::find_if(graph.effects, [](const auto& e) {
            return std::holds_alternative<RamCommit>(e.op);
        });
        std::erase(plan.blocks.front().steps, Step{found->id});
    }
    const auto region = emit_run(graph, plan);
    std::cout << region;
    for (std::size_t i = 0; i < bindings.shared_buses.size(); ++i) {
        const auto owner = bindings.shared_buses[i].tail_record;
        for (const auto& def : graph.definitions) {
            const auto* compare = std::get_if<UnsignedCompare>(&def.op);
            if (def.origin.record_index != owner || !compare ||
                compare->relation != UnsignedRelation::greater_equal) continue;
            std::cout << "store(#RUN_OBSERVE + " << i * 16 << ", U64 runv" << compare->lhs.index << ")\n"
                      << "store(#RUN_OBSERVE + " << i * 16 + 8 << ", U64 runv" << def.id.index << ")\n";
        }
    }
    for (const auto& def : graph.definitions) {
        if (def.origin.record_index == 290 && std::holds_alternative<Convert>(def.op)) {
            std::cout << "store(#RUN_OBSERVE + 128, U64 runv" << def.id.index << ")\n";
        }
    }
}
}  // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 2 || argc == 3, "usage: run_ram_family_test PACKET [MUTATION]");
        std::ifstream packet(argv[1]);
        require(packet.is_open(), "cannot open RAM family packet");
        emit_fixture(packet, argc == 3 ? argv[2] : "");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "REJECT RAM family: " << error.what() << '\n';
        return 1;
    }
}
