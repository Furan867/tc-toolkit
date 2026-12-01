#ifndef TC_SI_COUNTER_RUN_TEST_INPUT_HH
#define TC_SI_COUNTER_RUN_TEST_INPUT_HH

#include "prepared_run_test_input.hh"
#include "run_templates.hh"

namespace tc::si::test_input {

struct CounterInput {
    PreparedRequest request;
    RunTemplateBindings bindings;
    std::uint32_t pack_record;
};

inline CounterInput read_counter_request(std::istream& in) {
    CounterInput input{};
    input.request = read_prepared_request(in);
    auto& bindings = input.bindings;
    bindings.request = input.request.identity;
    expect(in, "level_set");
    LevelInputBinding set{};
    set.field = LevelInputField::set;
    read(in, set.record_index, set.replay_index);
    expect(in, "level_value");
    LevelInputBinding value{};
    value.field = LevelInputField::value;
    read(in, value.record_index, value.replay_index);
    bindings.level_inputs = {set, value};
    expect(in, "level_output");
    read(in, bindings.level_output.emplace().record_index);
    expect(in, "delay");
    auto& delay = bindings.state_pairs.emplace_back();
    read(in, delay.early_record, delay.late_record, delay.state.index, delay.cache.index);
    expect(in, "demand_pack");
    bool pack_readers_known;
    read(in, input.pack_record, pack_readers_known);
    bindings.output_boundaries.push_back({input.pack_record, 0, {pack_readers_known, {}}});
    finish(in);
    return input;
}

}  // namespace tc::si::test_input

#endif
