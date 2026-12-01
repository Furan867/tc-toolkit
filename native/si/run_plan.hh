#ifndef TC_SI_RUN_PLAN_HH
#define TC_SI_RUN_PLAN_HH

#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

namespace tc::si {

struct ValueId { std::uint32_t index; auto operator<=>(const ValueId&) const = default; };
struct EffectId { std::uint32_t index; auto operator<=>(const EffectId&) const = default; };
struct BlockId { std::uint32_t index; auto operator<=>(const BlockId&) const = default; };
struct StateSlotId { std::uint32_t index; auto operator<=>(const StateSlotId&) const = default; };
struct StateVersion { std::uint32_t index; auto operator<=>(const StateVersion&) const = default; };

enum class Width : std::uint32_t {
    u1 = 1, u2 = 2, u3 = 3, u8 = 8, u12 = 12, u16 = 16, u20 = 20, u24 = 24, u27 = 27,
    u32 = 32, u33 = 33, u64 = 64,
};

constexpr bool is_unsigned_value_width(std::uint32_t bits) {
    return bits >= static_cast<std::uint32_t>(Width::u1) && bits <= static_cast<std::uint32_t>(Width::u64);
}

enum class Phase { early, late };
enum class PortDirection { input, output };
enum class ActionOrderEvidence { observed_region, captured_index_array };

struct RequestIdentity {
    std::string build;
    std::string board;
    std::string session;
    std::uint32_t pid;
    std::uint32_t request_index;
    std::string source_sha256;
    bool operator==(const RequestIdentity&) const = default;
};

struct Action {
    std::uint32_t record_index;
    Phase phase;
    auto operator<=>(const Action&) const = default;
};

struct StaticIndexerFields {
    std::int64_t output_bits;       // Record +0xe0.
    std::uint64_t config_length;    // Record +0xa8.
    std::uint64_t config_payload;   // Record +0xb0.
};

struct ConstantFields {
    std::int64_t word_size;         // Record +0xe0, which is not the emitted width for kind 90.
    std::uint64_t config_length;    // Record +0xa8.
};

struct RamRegionFields {
    std::uint64_t bytes;
    std::uint64_t forward;
};

struct RamPortFields {
    std::uint64_t region_record;
    std::uint64_t region_bytes;
    std::uint64_t value_bits;
    std::uint64_t cache_offset;
    std::uint64_t cache_bytes;
};

struct ComponentRecord {
    std::uint32_t index;
    std::uint32_t kind;
    std::int64_t permanent_id;
    std::optional<StaticIndexerFields> static_indexer = std::nullopt;
    std::optional<ConstantFields> constant = std::nullopt;
    std::optional<RamRegionFields> ram_region = std::nullopt;
    std::optional<RamPortFields> ram_port = std::nullopt;
};

struct Port {
    std::uint32_t record_index;
    PortDirection direction;
    std::uint32_t pin;
    std::uint32_t net;
    std::uint32_t bits;
};

struct StateSlot {
    StateSlotId id;
    Width width;
    std::uint64_t byte_offset;
};

struct PreparedRequest {
    RequestIdentity identity;
    std::vector<ComponentRecord> records;
    std::vector<Port> ports;
    std::vector<StateSlot> state_slots;
    std::vector<Action> actions;
    ActionOrderEvidence action_order_evidence;
};

struct SlotVersion {
    StateSlotId slot;
    StateVersion version;
};

struct Constant { std::uint64_t value; };
struct Input { std::uint32_t index; };
// The preserved SI declares a fixed-width runin<net> before the emitted region.
struct ExternalInput { std::uint32_t net; };
enum class LevelInputField { set, value };
struct LevelInput { LevelInputField field; };
struct Convert { ValueId operand; };
struct ExtractBits { ValueId operand; std::uint8_t lsb; };
enum class ShiftDirection { left, right };
struct ConstantShift { ShiftDirection direction; ValueId operand; std::uint8_t amount; };
struct BitNot { ValueId operand; };
enum class UnsignedRelation { greater, greater_equal, equal, less };
struct UnsignedCompare { UnsignedRelation relation; ValueId lhs; ValueId rhs; };
struct SignedLess32 { ValueId lhs; ValueId rhs; };
enum class ShiftOp { logical_left, logical_right, arithmetic_right };
struct WordShift { ShiftOp op; ValueId word; ValueId count; };
struct Concatenate { std::vector<ValueId> low_to_high; };
enum class BitOp { add, multiply, bit_and, bit_or, bit_xor };
struct Binary { BitOp op; ValueId lhs; ValueId rhs; };
enum class DivModOp { quotient, remainder };
struct UnsignedDivMod { DivModOp op; ValueId dividend; ValueId divisor; };
struct UnsignedNegate { ValueId operand; };
struct StateRead { SlotVersion source; };
struct RamId { std::int64_t permanent_id; auto operator<=>(const RamId&) const = default; };
struct RamVersion { RamId ram; std::uint32_t version; };
struct RamOffset { RamId ram; ValueId address; };
struct RamLoad { RamVersion source; ValueId offset; };
enum class DeviceField { time, keyboard_pending, keyboard_down, keyboard_key };
struct DeviceResult { EffectId effect; DeviceField field; };
struct Select {
    ValueId condition;
    ValueId when_true;
    ValueId when_false;
    bool operator==(const Select&) const = default;
};
using ValueOp = std::variant<Constant, Input, ExternalInput, LevelInput, Convert, ExtractBits, ConstantShift,
                             BitNot, UnsignedCompare, SignedLess32, WordShift, Concatenate, Binary,
                             UnsignedDivMod, UnsignedNegate, StateRead, RamOffset, RamLoad,
                             DeviceResult, Select>;

struct BoundaryReaders {
    bool complete = false;
    std::vector<Action> readers;
    bool has_out_of_region_readers = false;

    bool closed() const { return complete && readers.empty() && !has_out_of_region_readers; }
};

struct Definition {
    ValueId id;
    Action origin;
    Width width;
    ValueOp op;
    BoundaryReaders boundary;
};

struct CacheWrite { SlotVersion result; ValueId value; };
// A guarded write's successor is the reaching value after the action, including the hold path.
struct StateWrite { SlotVersion result; ValueId value; };
struct Output { std::uint32_t index; ValueId value; };
struct ReplayWrite { std::uint32_t index; ValueId value; };
struct RamOffsetReplay { ValueId offset; };
struct RamCommit { RamVersion result; ValueId offset; ValueId value; };
struct LevelOutput { ValueId value; ValueId high_z; };
struct Halt {};
struct DiagnosticHalt { std::size_t message_index; };
struct TimeAdvance {};
struct KeyboardRead { ValueId enable; SlotVersion cache; };
struct ScreenWrite { std::uint64_t bank_offset; ValueId row; ValueId pixels; };
using EffectOp = std::variant<CacheWrite, StateWrite, Output, ReplayWrite, RamOffsetReplay, RamCommit,
                              LevelOutput, Halt, DiagnosticHalt, TimeAdvance, KeyboardRead, ScreenWrite>;

struct Effect {
    EffectId id;
    Action origin;
    std::optional<ValueId> guard;
    EffectOp op;
};

using Step = std::variant<ValueId, EffectId>;

struct PublishedOutput {
    Action action;
    std::uint32_t pin;
    ValueId value;
};

struct SemanticGraph {
    PreparedRequest request;
    std::vector<Definition> definitions;
    std::vector<Effect> effects;
    std::vector<Step> original_order;
    std::vector<PublishedOutput> published_outputs = {};
    std::vector<std::string> halt_messages = {};
};

struct DemandTerm {
    ValueId condition;
    bool when_true;
    bool operator==(const DemandTerm&) const = default;
};

struct SharedDemandGuard {
    std::array<DemandTerm, 2> terms;
    bool operator==(const SharedDemandGuard&) const = default;
};

struct Branch {
    std::variant<ValueId, SharedDemandGuard> condition;
    BlockId when_true;
    BlockId when_false;
    BlockId join;
};

using MergeSource = std::variant<ValueId, Select>;

struct Merge {
    ValueId result;
    MergeSource from_true;
    MergeSource from_false;
    bool operator==(const Merge&) const = default;
};

struct Block {
    BlockId id;
    std::vector<Merge> merges;
    std::vector<Step> steps;
    std::optional<Branch> branch;
};

struct ExecutionPlan {
    RequestIdentity request;
    BlockId entry;
    std::vector<Block> blocks;
};

class RunPlanError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

void validate_graph(const SemanticGraph& graph);
ExecutionPlan original_plan(const SemanticGraph& graph);
void validate_plan(const SemanticGraph& graph, const ExecutionPlan& plan);
ExecutionPlan specialize_shared_demand(const SemanticGraph& graph, ExecutionPlan plan);
std::string emit_run(const SemanticGraph& graph, const ExecutionPlan& plan);

}  // namespace tc::si

#endif
