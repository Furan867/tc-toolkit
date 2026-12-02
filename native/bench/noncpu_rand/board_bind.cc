#include "board_bind.hh"

#include <algorithm>
#include <map>
#include <utility>

namespace rand_board {
namespace {

using Point = std::pair<int32_t, int32_t>;
using Ends = std::pair<Point, Point>;

struct Pin {
    uint64_t component_id;
    uint32_t kind;
    Point relative;
};

struct SignalSpec {
    const char* name;
    Pin source;
    Pin sink;
};

constexpr std::array<SignalSpec, 2> signal_specs{{
    {"visible", {3286169363755268593, 42, {2, 0}}, {7803192818612041812, 85, {-3, 0}}},
    {"feedback", {9022927090261873604, 23, {2, 0}}, {5822704299877752880, 55, {-3, 0}}},
}};
constexpr uint32_t word_bits = 32;
constexpr uint64_t word_bytes = word_bits / 8;

template<class Wire>
Ends endpoints(const Wire& wire)
{
    const Point first{wire.x1, wire.y1};
    const Point last{wire.x2, wire.y2};
    return first < last ? Ends{first, last} : Ends{last, first};
}

bool same_board(const TCGameHandle& first, const TCGameHandle& second)
{
    return first.kind == second.kind && first.generation == second.generation &&
           first.token == second.token;
}

class WireNets {
public:
    void join(Ends ends)
    {
        if (ends.first == ends.second)
            return;
        parents_.try_emplace(ends.first, ends.first);
        parents_.try_emplace(ends.second, ends.second);
        parents_.at(root(ends.second)) = root(ends.first);
    }

    bool contains(Point point) const { return parents_.contains(point); }

    Point root(Point point) const
    {
        while (parents_.at(point) != point)
            point = parents_.at(point);
        return point;
    }

private:
    std::map<Point, Point> parents_;
};

std::optional<Point> pin_point(const std::vector<TCComponentInfoV1>& components, Pin pin)
{
    std::optional<Point> point;
    for (const auto& component : components) {
        if (component.id != pin.component_id)
            continue;
        if (point || component.kind != pin.kind || component.rotation >= 4)
            return std::nullopt;
        auto [x, y] = pin.relative;
        for (uint32_t turn = 0; turn < component.rotation; ++turn) {
            const auto old_x = x;
            x = -y;
            y = old_x;
        }
        point = Point{component.x + x, component.y + y};
    }
    return point;
}

void bind_signal(const TCSimChannelApiV1& channels, const std::vector<TCGameHandle>& handles,
                 const WireNets& nets, const Binding& binding, const SignalSpec& spec, Signal& signal)
{
    const auto source = pin_point(binding.components, spec.source);
    const auto sink = pin_point(binding.components, spec.sink);
    if (!source || !sink) {
        signal.error = "component_identity";
        return;
    }
    if (!nets.contains(*source) || !nets.contains(*sink) || nets.root(*source) != nets.root(*sink)) {
        signal.error = "pin_connectivity";
        return;
    }
    const auto net = nets.root(*sink);
    for (std::size_t index = 0; index < binding.wires.size(); ++index) {
        const auto& wire = binding.wires[index].info;
        const auto ends = endpoints(wire);
        if (ends.first == ends.second || nets.root(ends.first) != net)
            continue;
        ChannelRead read{index};
        read.status = tc::sim_channel::fromWire(channels, &handles[index], &read.info);
        const auto& channel = read.info;
        // Simulation reads a uint64_t before masking it to the channel width.
        read.usable = read.status == TC_SIM_CHANNEL_OK && channel.bits == word_bits &&
                      (wire.flags & TC_WIRE_INFO_HAS_WIDTH) && wire.bit_width == word_bits &&
                      (wire.flags & TC_WIRE_INFO_HAS_STATE_SLOT) && channel.wire_id == wire.id &&
                      channel.byte_offset == wire.state_byte_offset && endpoints(channel) == ends &&
                      binding.state_size >= sizeof(uint64_t) &&
                      channel.byte_offset <= binding.state_size - sizeof(uint64_t);
        if (read.usable) {
            if (!signal.selected) {
                signal.selected = signal.candidates.size();
            } else if (signal.candidates[*signal.selected].info.byte_offset != channel.byte_offset) {
                signal.error = "ambiguous_channel";
            }
        }
        signal.candidates.push_back(read);
    }
    if (!signal.selected)
        signal.error = "no_32bit_channel";
}

void write_status(std::ostream& file, std::optional<int> status)
{
    if (status)
        file << *status;
    else
        file << "null";
}

void write_string(std::ostream& file, const char* text)
{
    if (text)
        file << '"' << text << '"';
    else
        file << "null";
}

void write_snapshot(std::ostream& file, std::optional<int> status,
                    const TCBoardObjectSnapshotV1& snapshot)
{
    file << "{\"status\":";
    write_status(file, status);
    file << ",\"flags\":" << snapshot.flags << ",\"engine_frame\":" << snapshot.engine_frame
         << ",\"snapshot_generation\":" << snapshot.snapshot_generation
         << ",\"component_count\":" << snapshot.component_count
         << ",\"component_written\":" << snapshot.component_written
         << ",\"wire_count\":" << snapshot.wire_count
         << ",\"wire_written\":" << snapshot.wire_written << '}';
}

void write_ends(std::ostream& file, Ends ends)
{
    file << "[[" << ends.first.first << ',' << ends.first.second << "],["
         << ends.second.first << ',' << ends.second.second << "]]";
}

void write_components(std::ostream& file, const Binding& binding)
{
    file << ",\"components\":[";
    const char* separator = "";
    for (const auto& info : binding.components) {
        file << separator << '[' << info.id << ',' << info.kind << ',' << info.x << ','
             << info.y << ',' << info.rotation << ']';
        separator = ",";
    }
    file << ']';
}

}  // namespace

Binding bind(const TCBoardApiV4& boards, const TCSimChannelApiV1& channels,
             const TCSimulationApiV2& simulation)
{
    Binding result;
    result.current_status = boards.get_current(boards.context, &result.board);
    if (result.current_status != TC_HANDLE_OK) {
        result.error = "get_current";
        return result;
    }

    TCBoardObjectBuffersV1 buffers{sizeof(buffers), TC_BOARD_OBJECT_SNAPSHOT_VERSION_1,
                                   nullptr, 0, nullptr, 0};
    result.count_status = boards.capture_objects(boards.context, &result.board, &result.counted,
                                                 sizeof(result.counted), &buffers);
    if (result.count_status != TC_SNAPSHOT_ERR_CAPACITY && result.count_status != TC_SNAPSHOT_OK) {
        result.error = "capture_objects_count";
        return result;
    }
    std::vector<TCGameHandle> components(result.counted.component_count);
    std::vector<TCGameHandle> wires(result.counted.wire_count);
    buffers.components = components.data();
    buffers.component_capacity = components.size();
    buffers.wires = wires.data();
    buffers.wire_capacity = wires.size();
    result.capture_status = boards.capture_objects(boards.context, &result.board, &result.captured,
                                                   sizeof(result.captured), &buffers);
    if (result.capture_status != TC_SNAPSHOT_OK) {
        result.error = "capture_objects";
        return result;
    }
    const auto& snapshot = result.captured;
    constexpr auto required_flags = TC_BOARD_OBJECT_SNAPSHOT_HAS_COMPONENTS |
                                    TC_BOARD_OBJECT_SNAPSHOT_HAS_WIRES;
    if ((snapshot.flags & required_flags) != required_flags ||
        !same_board(result.board, snapshot.board) ||
        snapshot.engine_frame != result.counted.engine_frame ||
        snapshot.snapshot_generation != result.counted.snapshot_generation ||
        snapshot.component_count != components.size() ||
        snapshot.component_written != components.size() || snapshot.wire_count != wires.size() ||
        snapshot.wire_written != wires.size()) {
        result.error = "capture_objects_incomplete";
        return result;
    }

    for (std::size_t index = 0; index < components.size(); ++index) {
        TCComponentInfoV1 info{};
        result.component_index = index;
        result.component_status = boards.read_component(boards.context, &components[index],
                                                        &info, sizeof(info));
        if (result.component_status != TC_SNAPSHOT_OK) {
            result.error = "read_component";
            return result;
        }
        // The SDK enumerates tombstones, including slot zero on a freshly loaded board.
        if (info.kind == 0)
            ++result.dead_components;
        else
            result.components.push_back(info);
    }

    WireNets nets;
    bool wires_complete = true;
    for (const auto& handle : wires) {
        WireRead read;
        read.status = boards.read_wire(boards.context, &handle, &read.info, sizeof(read.info));
        if (read.status != TC_SNAPSHOT_OK || !(read.info.flags & TC_WIRE_INFO_HAS_ENDPOINT))
            wires_complete = false;
        else
            nets.join(endpoints(read.info));
        result.wires.push_back(read);
    }
    if (!wires_complete) {
        result.error = "read_wire";
        return result;
    }

    result.state_size_status = simulation.state_size(simulation.context, &result.state_size);
    if (result.state_size_status != TC_SIMULATION_OK) {
        result.error = "state_size";
        return result;
    }
    for (std::size_t i = 0; i < signal_specs.size(); ++i)
        bind_signal(channels, wires, nets, result, signal_specs[i], result.signals[i]);
    const auto& visible = result.signals[0];
    const auto& feedback = result.signals[1];
    if (visible.error || feedback.error) {
        result.error = "wire_channels";
    } else {
        const auto a = visible.candidates[*visible.selected].info.byte_offset;
        const auto b = feedback.candidates[*feedback.selected].info.byte_offset;
        if (std::max(a, b) - std::min(a, b) < word_bytes)
            result.error = "overlapping_channels";
    }
    return result;
}

void write_diagnostic(std::ostream& file, const Binding& binding)
{
    file << ",\"error\":";
    write_string(file, binding.error);
    file << ",\"get_current\":{\"status\":" << binding.current_status << '}'
         << ",\"capture_objects_count\":";
    write_snapshot(file, binding.count_status, binding.counted);
    file << ",\"capture_objects\":";
    write_snapshot(file, binding.capture_status, binding.captured);
    file << ",\"read_component\":{\"status\":";
    write_status(file, binding.component_status);
    file << ",\"last_index\":" << binding.component_index << ",\"live\":"
         << binding.components.size() << ",\"tombstones\":" << binding.dead_components << '}';
    write_components(file, binding);
    file << ",\"state_size\":{\"status\":";
    write_status(file, binding.state_size_status);
    file << ",\"bytes\":" << binding.state_size << "},\"read_wire\":[";
    const char* separator = "";
    for (const auto& [status, wire] : binding.wires) {
        file << separator << "{\"status\":" << status << ",\"id\":" << wire.id
             << ",\"flags\":" << wire.flags << ",\"bits\":" << wire.bit_width
             << ",\"offset\":" << wire.state_byte_offset << ",\"ends\":";
        write_ends(file, endpoints(wire));
        file << '}';
        separator = ",";
    }
    file << "],\"signals\":{";
    separator = "";
    for (std::size_t i = 0; i < signal_specs.size(); ++i) {
        const auto& spec = signal_specs[i];
        const auto& signal = binding.signals[i];
        file << separator << '"' << spec.name << "\":{\"source_id\":" << spec.source.component_id
             << ",\"sink_id\":" << spec.sink.component_id << ",\"error\":";
        write_string(file, signal.error);
        file << ",\"candidates\":[";
        const char* candidate_separator = "";
        for (std::size_t index = 0; index < signal.candidates.size(); ++index) {
            const auto& candidate = signal.candidates[index];
            file << candidate_separator << "{\"wire_index\":" << candidate.wire_index
                 << ",\"status\":" << candidate.status << ",\"wire_id\":" << candidate.info.wire_id
                 << ",\"bits\":" << candidate.info.bits << ",\"offset\":"
                 << candidate.info.byte_offset << ",\"usable\":"
                 << (candidate.usable ? "true" : "false") << ",\"selected\":"
                 << (signal.selected == index && !signal.error ? "true" : "false") << '}';
            candidate_separator = ",";
        }
        file << "]}";
        separator = ",";
    }
    file << '}';
}

void write_board(std::ostream& file, const Binding& binding)
{
    write_components(file, binding);
    file << ",\"wires\":[";
    const char* separator = "";
    for (const auto& wire : binding.wires) {
        file << separator;
        write_ends(file, endpoints(wire.info));
        separator = ",";
    }
    file << "],\"channels\":[";
    separator = "";
    for (std::size_t i = 0; i < signal_specs.size(); ++i) {
        const auto& spec = signal_specs[i];
        const auto& signal = binding.signals[i];
        const auto& chosen = signal.candidates[*signal.selected];
        file << separator << "{\"name\":\"" << spec.name << "\",\"source_id\":"
             << spec.source.component_id << ",\"sink_id\":" << spec.sink.component_id
             << ",\"ends\":";
        write_ends(file, endpoints(binding.wires[chosen.wire_index].info));
        file << ",\"offset\":" << chosen.info.byte_offset << ",\"bits\":" << chosen.info.bits << '}';
        separator = ",";
    }
    file << ']';
}

}  // namespace rand_board
