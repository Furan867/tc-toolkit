#ifndef TC_SI_RUN_TEMPLATES_HH
#define TC_SI_RUN_TEMPLATES_HH

#include "run_plan.hh"

namespace tc::si {

struct LevelInputBinding {
    std::uint32_t record_index;
    LevelInputField field;
    std::uint32_t replay_index;
};

struct LevelOutputBinding {
    std::uint32_t record_index;
};

struct DelayBinding {
    std::uint32_t early_record;
    std::uint32_t late_record;
    StateSlotId state;
    StateSlotId cache;
};

struct OutputBoundaryBinding {
    std::uint32_t record_index;
    std::uint32_t pin;
    BoundaryReaders readers;
};

struct RunTemplateBindings {
    RequestIdentity request;
    std::vector<LevelInputBinding> level_inputs;
    std::optional<LevelOutputBinding> level_output;
    std::optional<DelayBinding> delay;
    std::vector<OutputBoundaryBinding> output_boundaries;
};

// An omitted output binding leaves its external readers unknown. For a shared net,
// attach the evidence to the final driver's output pin, where the net value settles.
SemanticGraph build_run_graph(PreparedRequest request, const RunTemplateBindings& bindings);

}  // namespace tc::si

#endif
