#ifndef NONCPU_RAND_BOARD_BIND_HH
#define NONCPU_RAND_BOARD_BIND_HH

#include <array>
#include <optional>
#include <ostream>
#include <vector>

#include "tc_sim_channel.h"
#include "tc_simulation.h"

namespace rand_board {

struct WireRead {
    int status{};
    TCWireInfoV1 info{};
};

struct ChannelRead {
    std::size_t wire_index{};
    int status{};
    TCSimWireChannelV1 info{};
    bool usable{};
};

struct Signal {
    std::vector<ChannelRead> candidates;
    std::optional<std::size_t> selected;
    const char* error{};
};

struct Binding {
    TCGameHandle board{};
    int current_status{};
    std::optional<int> count_status;
    TCBoardObjectSnapshotV1 counted{};
    std::optional<int> capture_status;
    TCBoardObjectSnapshotV1 captured{};
    std::optional<int> component_status;
    std::size_t component_index{};
    uint64_t dead_components{};
    std::vector<TCComponentInfoV1> components;
    std::vector<WireRead> wires;
    std::optional<int> state_size_status;
    uint64_t state_size{};
    std::array<Signal, 2> signals;
    const char* error{};
};

Binding bind(const TCBoardApiV4& boards, const TCSimChannelApiV1& channels,
             const TCSimulationApiV2& simulation);
void write_diagnostic(std::ostream& file, const Binding& binding);
void write_board(std::ostream& file, const Binding& binding);

}  // namespace rand_board

#endif
