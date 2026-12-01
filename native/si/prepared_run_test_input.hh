#ifndef TC_SI_PREPARED_RUN_TEST_INPUT_HH
#define TC_SI_PREPARED_RUN_TEST_INPUT_HH

#include "run_plan.hh"

#include <istream>
#include <string_view>

namespace tc::si::test_input {

inline void require(bool condition, std::string_view message) {
    if (!condition) throw RunPlanError(std::string(message));
}

template<class... Fields>
void read(std::istream& in, Fields&... fields) {
    require(static_cast<bool>((in >> ... >> fields)), "incomplete PreparedRequest field");
}

inline void expect(std::istream& in, std::string_view label) {
    std::string token;
    read(in, token);
    require(token == label, "unexpected PreparedRequest field: " + token);
}

inline std::uint32_t count(std::istream& in, std::string_view label, std::uint32_t limit) {
    expect(in, label);
    std::uint32_t entries = 0;
    read(in, entries);
    require(entries <= limit, "PreparedRequest count exceeds format limit");
    return entries;
}

inline void finish(std::istream& in) {
    expect(in, "end");
    std::string extra;
    require(!(in >> extra) && in.eof(), "trailing PreparedRequest data");
}

inline PreparedRequest read_prepared_request(std::istream& in, std::uint32_t record_limit = 256,
                                             std::uint32_t port_limit = 2048, std::uint32_t slot_limit = 2) {
    expect(in, "prepared_run");
    std::string version;
    read(in, version);
    require(version == "1" || version == "2", "unsupported PreparedRequest format version");
    PreparedRequest request{};
    auto& id = request.identity;
    expect(in, "identity");
    read(in, id.build, id.board, id.session, id.pid, id.request_index, id.source_sha256);
    expect(in, "observed_region");
    request.action_order_evidence = ActionOrderEvidence::observed_region;
    request.records.resize(count(in, "records", record_limit));
    for (auto& record : request.records) read(in, record.index, record.kind, record.permanent_id);
    request.ports.resize(count(in, "ports", port_limit));
    for (auto& port : request.ports) {
        std::string direction;
        read(in, port.record_index, direction, port.pin, port.net, port.bits);
        require(direction == "in" || direction == "out", "unsupported port direction");
        port.direction = direction == "in" ? PortDirection::input : PortDirection::output;
    }
    request.state_slots.resize(count(in, "slots", version == "1" ? slot_limit : 256u));
    for (auto& slot : request.state_slots) {
        read(in, slot.id.index, slot.byte_offset);
        std::uint32_t bits = static_cast<std::uint32_t>(Width::u8);
        if (version == "2") read(in, bits);
        require(is_unsigned_value_width(bits), "unsupported state slot width");
        slot.width = static_cast<Width>(bits);
    }
    request.actions.resize(count(in, "actions", record_limit));
    for (auto& action : request.actions) {
        std::string phase;
        read(in, action.record_index, phase);
        require(phase == "early" || phase == "late", "unsupported phase");
        action.phase = phase == "early" ? Phase::early : Phase::late;
    }
    return request;
}

}  // namespace tc::si::test_input

#endif
