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

struct StatePairBinding {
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

struct SavedStaticIndexerBinding {
    std::uint32_t record_index;
    std::int64_t permanent_id;
    std::int64_t lsb_offset;  // The raw signed setting comes from the verified save.
};

struct ParentOutputAliasBinding {
    std::uint32_t pin;
    std::uint32_t net;
    bool tagged;
    bool owns_bus_tail;
};

struct ParentActionBinding {
    std::uint32_t record_index;
    std::int64_t permanent_id;
    std::vector<ParentOutputAliasBinding> aliases;
};

struct BusValueReadBinding {
    std::uint32_t record_index;
    std::uint32_t pin;
};

struct SharedBusBinding {
    std::uint32_t net;
    std::uint32_t tail_record;
    std::uint32_t tail_pin;
    std::vector<std::uint32_t> contributors;
    // These readers consume the completed value before the tail publishes validity.
    std::vector<BusValueReadBinding> early_value_readers = {};
};

struct ProjectedGuardedDriveBinding {
    std::uint32_t record_index;
    std::int64_t permanent_id;
    std::uint32_t data_input_offset;
    StateSlotId cache;
};

struct SavedConstantBinding {
    std::uint32_t record_index;
    std::int64_t permanent_id;
    std::int64_t setting;
};

struct HaltMessageBinding { std::string message; };
struct TimeBinding {};
struct CoordinateKeyboardBinding { StateSlotId cache; };
struct ScreenBankBinding { std::uint64_t byte_offset; };

struct RunDeviceBinding {
    std::uint32_t record_index;
    std::int64_t permanent_id;
    std::variant<HaltMessageBinding, TimeBinding, CoordinateKeyboardBinding, ScreenBankBinding> device;
};

struct RunTemplateBindings {
    RequestIdentity request;
    std::vector<LevelInputBinding> level_inputs;
    std::optional<LevelOutputBinding> level_output;
    std::vector<StatePairBinding> state_pairs;
    std::vector<OutputBoundaryBinding> output_boundaries;
    // Boundary nets for a slice region. The retained SI supplies runin<net>.
    std::vector<std::uint32_t> static_indexer_external_nets = {};
    std::vector<SavedStaticIndexerBinding> saved_static_indexers = {};
    // The adapter must bind runin<net> to the value version published at every local read.
    std::vector<std::uint32_t> external_input_nets = {};
    std::vector<ParentActionBinding> parent_actions = {};
    // A projected bus includes the complete contributor set in native emission order.
    std::vector<SharedBusBinding> shared_buses = {};
    std::vector<SavedConstantBinding> saved_constants = {};
    // The offline RAM boundary supplies an already evaluated load result via #RUN_INPUT.
    std::vector<ProjectedGuardedDriveBinding> projected_guarded_drives = {};
    bool enable_extended_state_pairs = false;
    std::vector<RunDeviceBinding> devices = {};
};

// An omitted output binding leaves its external readers unknown. For a shared net,
// attach the evidence to the output pin that owns settlement.
SemanticGraph build_run_graph(PreparedRequest request, const RunTemplateBindings& bindings);

}  // namespace tc::si

#endif
