#include "board_bind.hh"

#include <cassert>
#include <iostream>
#include <string_view>

namespace {

constexpr TCGameHandle board{sizeof(TCGameHandle), TC_GAME_OBJECT_BOARD, 12, 1};
constexpr uint64_t child_generation = 19;
constexpr int64_t frame = 42;

TCComponentInfoV1 component(uint64_t id, uint32_t kind, int32_t x, int32_t y)
{
    TCComponentInfoV1 info{};
    info.id = id;
    info.kind = kind;
    info.x = x;
    info.y = y;
    return info;
}

TCWireInfoV1 wire(int32_t x1, int32_t y1, int32_t x2, int32_t y2, uint64_t offset,
                  uint32_t bits = 32)
{
    TCWireInfoV1 info{};
    info.flags = TC_WIRE_INFO_HAS_ENDPOINT | TC_WIRE_INFO_HAS_WIDTH | TC_WIRE_INFO_HAS_STATE_SLOT;
    info.x1 = x1;
    info.y1 = y1;
    info.x2 = x2;
    info.y2 = y2;
    info.state_byte_offset = offset;
    info.bit_width = bits;
    return info;
}

struct MockSdk {
    std::vector<TCComponentInfoV1> components{
        {}, component(3286169363755268593, 42, 16, -2),
        component(7803192818612041812, 85, 21, -3),
        component(9022927090261873604, 23, 2, 4),
        component(5822704299877752880, 55, 9, -2),
    };
    std::vector<TCWireInfoV1> wires{
        wire(18, -2, 17, -3, 0), wire(17, -3, 18, -3, 120),
        wire(4, 4, 6, 4, 36), wire(6, 4, 6, -2, 36),
        wire(-56, -3, -51, -3, 799), wire(0, 0, 0, 0, 0),
    };
    int current_status = TC_HANDLE_OK;
    int count_status = TC_SNAPSHOT_ERR_CAPACITY;
    int capture_status = TC_SNAPSHOT_OK;
    int component_status = TC_SNAPSHOT_OK;
    int wire_status = TC_SNAPSHOT_OK;
    int first_channel_status = TC_SIM_CHANNEL_ERR_STATE;
    bool short_capture = false;
    bool wrong_channel_identity = false;

    static int get_current(void* context, TCGameHandle* out)
    {
        const auto& sdk = *static_cast<MockSdk*>(context);
        if (sdk.current_status == TC_HANDLE_OK)
            *out = board;
        return sdk.current_status;
    }

    static int capture_objects(void* context, const TCGameHandle* current,
                               TCBoardObjectSnapshotV1* out, uint32_t out_size,
                               const TCBoardObjectBuffersV1* buffers)
    {
        const auto& sdk = *static_cast<MockSdk*>(context);
        assert(current->kind == board.kind && current->generation == board.generation &&
               current->token == board.token && out_size == sizeof(*out));
        assert(buffers->size == sizeof(*buffers) &&
               buffers->version == TC_BOARD_OBJECT_SNAPSHOT_VERSION_1);
        const bool count = !buffers->component_capacity && !buffers->wire_capacity;
        *out = {sizeof(*out), TC_BOARD_OBJECT_SNAPSHOT_VERSION_1, board, frame, child_generation,
                sdk.components.size(), sdk.wires.size(), 0, 0,
                TC_BOARD_OBJECT_SNAPSHOT_HAS_COMPONENTS | TC_BOARD_OBJECT_SNAPSHOT_HAS_WIRES, 0};
        if (count) {
            assert(!buffers->components && !buffers->wires);
            return sdk.count_status;
        }
        assert(buffers->component_capacity == sdk.components.size() &&
               buffers->wire_capacity == sdk.wires.size());
        if (sdk.capture_status != TC_SNAPSHOT_OK)
            return sdk.capture_status;
        for (std::size_t i = 0; i < sdk.components.size(); ++i)
            buffers->components[i] = {sizeof(TCGameHandle), TC_GAME_OBJECT_COMPONENT, child_generation, i};
        for (std::size_t i = 0; i < sdk.wires.size(); ++i)
            buffers->wires[i] = {sizeof(TCGameHandle), TC_GAME_OBJECT_WIRE, child_generation, i};
        out->component_written = sdk.components.size();
        out->wire_written = sdk.wires.size() - sdk.short_capture;
        return TC_SNAPSHOT_OK;
    }

    static int read_component(void* context, const TCGameHandle* handle, TCComponentInfoV1* out,
                              uint32_t out_size)
    {
        const auto& sdk = *static_cast<MockSdk*>(context);
        assert(handle->kind == TC_GAME_OBJECT_COMPONENT && handle->generation == child_generation &&
               out_size == sizeof(*out));
        if (sdk.component_status == TC_SNAPSHOT_OK)
            *out = sdk.components.at(handle->token);
        return sdk.component_status;
    }

    static int read_wire(void* context, const TCGameHandle* handle, TCWireInfoV1* out, uint32_t out_size)
    {
        const auto& sdk = *static_cast<MockSdk*>(context);
        assert(handle->kind == TC_GAME_OBJECT_WIRE && handle->generation == child_generation &&
               out_size == sizeof(*out));
        if (sdk.wire_status == TC_SNAPSHOT_OK) {
            *out = sdk.wires.at(handle->token);
            out->id = handle->token;
        }
        return sdk.wire_status;
    }

    static int from_wire(void* context, const TCGameHandle* handle, TCSimWireChannelV1* out,
                         uint32_t out_size)
    {
        const auto& sdk = *static_cast<MockSdk*>(context);
        assert(out->size == sizeof(*out) && out_size == sizeof(*out) &&
               out->version == TCSIM_WIRE_CHANNEL_VERSION_1);
        if (handle->token == 0 && sdk.first_channel_status != TC_SIM_CHANNEL_OK)
            return sdk.first_channel_status;
        TCWireInfoV1 wire_info{};
        assert(read_wire(context, handle, &wire_info, sizeof(wire_info)) == TC_SNAPSHOT_OK);
        assert(wire_info.id < 4); // The detached wire and tombstone are not signal candidates.
        out->wire_id = wire_info.id + (sdk.wrong_channel_identity && wire_info.id == 1);
        out->channel_id = wire_info.id;
        out->byte_offset = wire_info.state_byte_offset;
        out->bits = wire_info.bit_width;
        out->x1 = wire_info.x1;
        out->y1 = wire_info.y1;
        out->x2 = wire_info.x2;
        out->y2 = wire_info.y2;
        return TC_SIM_CHANNEL_OK;
    }

    static int state_size(void*, uint64_t* size)
    {
        *size = 4096;
        return TC_SIMULATION_OK;
    }

    rand_board::Binding bind()
    {
        TCBoardApiV4 boards{};
        boards.context = this;
        boards.get_current = get_current;
        boards.capture_objects = capture_objects;
        boards.read_component = read_component;
        boards.read_wire = read_wire;
        TCSimChannelApiV1 channels{};
        channels.context = this;
        channels.from_wire = from_wire;
        TCSimulationApiV2 simulation{};
        simulation.state_size = state_size;
        return rand_board::bind(boards, channels, simulation);
    }
};

void expect_error(const rand_board::Binding& binding, std::string_view error)
{
    assert(binding.error && binding.error == error);
}

void emit(const char* section, const rand_board::Binding& binding)
{
    std::cout << "{\"case\":\"" << section << '"';
    rand_board::write_diagnostic(std::cout, binding);
    std::cout << "}\n";
}

void check_object_stages()
{
    MockSdk sdk;
    sdk.current_status = TC_HANDLE_ERR_UNAVAILABLE;
    const auto unavailable = sdk.bind();
    expect_error(unavailable, "get_current");
    assert(unavailable.current_status == TC_HANDLE_ERR_UNAVAILABLE && !unavailable.count_status);
    emit("get_current_unavailable", unavailable);

    sdk.current_status = TC_HANDLE_OK;
    sdk.count_status = TC_SNAPSHOT_ERR_THREAD;
    const auto bad_count = sdk.bind();
    expect_error(bad_count, "capture_objects_count");
    assert(bad_count.count_status == TC_SNAPSHOT_ERR_THREAD && !bad_count.capture_status);
    emit("capture_count_thread", bad_count);

    sdk.count_status = TC_SNAPSHOT_ERR_CAPACITY;
    sdk.capture_status = TC_SNAPSHOT_ERR_STALE;
    const auto stale = sdk.bind();
    expect_error(stale, "capture_objects");
    assert(stale.count_status == TC_SNAPSHOT_ERR_CAPACITY && stale.capture_status == TC_SNAPSHOT_ERR_STALE);
    emit("capture_stale", stale);

    sdk.capture_status = TC_SNAPSHOT_OK;
    sdk.short_capture = true;
    expect_error(sdk.bind(), "capture_objects_incomplete");
    sdk.short_capture = false;

    sdk.component_status = TC_SNAPSHOT_ERR_STALE;
    expect_error(sdk.bind(), "read_component");
    sdk.component_status = TC_SNAPSHOT_OK;

    sdk.wire_status = TC_SNAPSHOT_ERR_RETRY;
    const auto bad_wire = sdk.bind();
    expect_error(bad_wire, "read_wire");
    assert(bad_wire.wires.size() == sdk.wires.size() && bad_wire.wires[0].status == TC_SNAPSHOT_ERR_RETRY);
    emit("read_wire_retry", bad_wire);
}

void check_wire_channels()
{
    MockSdk sdk;
    const auto good = sdk.bind();
    assert(!good.error && good.dead_components == 1 && good.components.size() == 4);
    const auto& visible = good.signals[0];
    const auto& feedback = good.signals[1];
    assert(visible.selected == 1 && visible.candidates.size() == 2 &&
           visible.candidates[0].status == TC_SIM_CHANNEL_ERR_STATE &&
           visible.candidates[1].info.byte_offset == 120);
    assert(feedback.selected == 0 && feedback.candidates.size() == 2 &&
           feedback.candidates[1].info.byte_offset == 36);
    emit("split_wires_and_tombstone", good);

    sdk.wires[1].bit_width = 1;
    const auto narrow = sdk.bind();
    expect_error(narrow, "wire_channels");
    assert(std::string_view(narrow.signals[0].error) == "no_32bit_channel" &&
           !narrow.signals[1].error && narrow.signals[1].selected == 0);
    emit("visible_wrong_width_feedback_ok", narrow);
    sdk.wires[1].bit_width = 32;

    sdk.wrong_channel_identity = true;
    const auto wrong_id = sdk.bind();
    expect_error(wrong_id, "wire_channels");
    assert(!wrong_id.signals[0].selected);
    sdk.wrong_channel_identity = false;

    sdk.first_channel_status = TC_SIM_CHANNEL_OK;
    const auto ambiguous = sdk.bind();
    expect_error(ambiguous, "wire_channels");
    assert(std::string_view(ambiguous.signals[0].error) == "ambiguous_channel");
    emit("visible_ambiguous", ambiguous);
    sdk.first_channel_status = TC_SIM_CHANNEL_ERR_STATE;

    sdk.wires[1].state_byte_offset = 38;
    expect_error(sdk.bind(), "overlapping_channels");
    sdk.wires[1].state_byte_offset = 4095;
    expect_error(sdk.bind(), "wire_channels");
    sdk.wires[1].state_byte_offset = 120;

    sdk.wires[3].x2 = 5;
    const auto disconnected = sdk.bind();
    expect_error(disconnected, "wire_channels");
    assert(std::string_view(disconnected.signals[1].error) == "pin_connectivity" &&
           disconnected.signals[1].candidates.empty() && !disconnected.signals[0].error);
    emit("feedback_disconnected_visible_ok", disconnected);
    sdk.components[2].id = 3;
    const auto wrong_component = sdk.bind();
    expect_error(wrong_component, "wire_channels");
    assert(std::string_view(wrong_component.signals[0].error) == "component_identity");
}

}  // namespace

int main()
{
    check_object_stages();
    check_wire_channels();
}
