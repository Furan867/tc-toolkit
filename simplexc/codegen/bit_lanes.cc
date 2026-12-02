#include "bit_lanes.hh"

#include <llvm-c/Core.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace simplexc::codegen {
namespace {

constexpr int kMaxWidth = 64;
// Bound the work of considering an OR whose operands are already word operations.
constexpr int kMaxValues = 1024;
constexpr int kMaxDepth = 128;

using SignalId = unsigned;
using Lanes = std::array<SignalId, kMaxWidth>;
using Signal = std::tuple<LLVMOpcode, unsigned, int>;
using Instructions = std::vector<LLVMValueRef>;
using InstructionSet = std::unordered_set<LLVMValueRef>;
constexpr SignalId kZero = 0;
constexpr SignalId kOne = 1;
constexpr SignalId kUnknown = std::numeric_limits<SignalId>::max();
constexpr LLVMOpcode kSource = LLVMRet;

int width_of(LLVMValueRef value) {
    auto type = LLVMTypeOf(value);
    if (LLVMGetTypeKind(type) != LLVMIntegerTypeKind) return 0;
    const unsigned width = LLVMGetIntTypeWidth(type);
    return width <= kMaxWidth ? static_cast<int>(width) : 0;
}

LLVMValueRef literal(LLVMTypeRef type, std::uint64_t bits) {
    return LLVMConstInt(type, bits, false);
}

class Provenance {
public:
    explicit Provenance(LLVMBasicBlockRef block) : block_(block) {}

    const Lanes* trace(LLVMValueRef value, int depth = 0) {
        auto found = values_.find(value);
        if (found != values_.end()) return &found->second;
        if (depth == kMaxDepth || ++visited_ > kMaxValues) return nullptr;
        const int width = width_of(value);
        if (width == 0) return nullptr;

        Lanes bits{};
        if (LLVMIsAConstantInt(value)) {
            const auto mask = LLVMConstIntGetZExtValue(value);
            for (int i = 0; i < width; ++i) bits[i] = (mask >> i) & 1;
        } else if (const auto opcode = supported_opcode(value, width); opcode != kSource) {
            const auto operand = LLVMGetOperand(value, 0);
            const auto* lhs = trace(operand, depth + 1);
            if (!lhs) return nullptr;
            if (opcode == LLVMTrunc || opcode == LLVMZExt) {
                std::copy_n(lhs->begin(), std::min(width, width_of(operand)), bits.begin());
            } else if (opcode == LLVMShl || opcode == LLVMLShr) {
                const int shift = static_cast<int>(LLVMConstIntGetZExtValue(LLVMGetOperand(value, 1)));
                for (int i = 0; i < width; ++i) {
                    const int from = opcode == LLVMShl ? i - shift : i + shift;
                    if (from >= 0 && from < width) bits[i] = (*lhs)[from];
                }
            } else {
                const auto* rhs = trace(LLVMGetOperand(value, 1), depth + 1);
                if (!rhs) return nullptr;
                for (int i = 0; i < width; ++i) bits[i] = gate(opcode, (*lhs)[i], (*rhs)[i]);
            }
            traced.insert(value);
        } else {
            const auto source = static_cast<unsigned>(sources.size());
            sources.push_back(value);
            for (int i = 0; i < width; ++i) bits[i] = intern(kSource, source, i);
        }
        return &values_.emplace(value, bits).first->second;
    }

    SignalId relative(SignalId id, int destination) {
        if (id <= kOne) return id;
        auto& cache = relatives_[destination];
        const auto found = cache.find(id);
        if (found != cache.end()) return found->second;
        if (relative_budget_ == 0) return kUnknown;
        --relative_budget_;
        const auto [op, lhs, rhs] = signals[id];
        SignalId result;
        if (op == kSource) {
            result = intern(op, lhs, rhs - destination);
        } else {
            const auto left = relative(lhs, destination);
            if (left == kUnknown) return kUnknown;
            const auto right = relative(static_cast<SignalId>(rhs), destination);
            if (right == kUnknown) return kUnknown;
            result = gate(op, left, right);
        }
        cache.emplace(id, result);
        return result;
    }

    InstructionSet traced;
    std::vector<LLVMValueRef> sources;
    std::vector<Signal> signals = std::vector<Signal>(2);

private:
    LLVMOpcode supported_opcode(LLVMValueRef value, int width) const {
        // The cost comparison only covers work in the root's block. Moving a producer
        // from another block could make it execute more often, even at lower static cost.
        if (!LLVMIsAInstruction(value) || LLVMGetInstructionParent(value) != block_) return kSource;
        const auto op = LLVMGetInstructionOpcode(value);
        switch (op) {
            case LLVMAnd: case LLVMXor: case LLVMTrunc:
                return op;
            case LLVMOr:
                return LLVMGetIsDisjoint(value) ? kSource : op;
            case LLVMZExt:
                return LLVMGetNNeg(value) ? kSource : op;
            case LLVMShl: case LLVMLShr: {
                const auto amount = LLVMGetOperand(value, 1);
                if (!LLVMIsAConstantInt(amount) || LLVMConstIntGetZExtValue(amount) >=
                    static_cast<unsigned>(width)) return kSource;
                if (op == LLVMShl && (LLVMGetNUW(value) || LLVMGetNSW(value))) return kSource;
                if (op == LLVMLShr && LLVMGetExact(value)) return kSource;
                return op;
            }
            default:
                return kSource;
        }
    }

    SignalId intern(LLVMOpcode opcode, unsigned lhs, int rhs) {
        Signal signal{opcode, lhs, rhs};
        const auto [it, inserted] = ids_.emplace(signal, static_cast<SignalId>(signals.size()));
        if (inserted) signals.push_back(signal);
        return it->second;
    }

    SignalId gate(LLVMOpcode op, SignalId lhs, SignalId rhs) {
        if (lhs > rhs) std::swap(lhs, rhs);
        if (op == LLVMAnd && lhs <= kOne) return lhs == kZero ? kZero : rhs;
        if (op == LLVMOr && lhs <= kOne) return lhs == kZero ? rhs : kOne;
        if (op == LLVMXor && lhs == kZero) return rhs;
        return intern(op, lhs, static_cast<int>(rhs));
    }

    LLVMBasicBlockRef block_;
    int visited_ = 0;
    int relative_budget_ = kMaxValues * kMaxWidth;
    std::map<Signal, SignalId> ids_;
    std::unordered_map<LLVMValueRef, Lanes> values_;
    std::array<std::unordered_map<SignalId, SignalId>, kMaxWidth> relatives_;
};

class LaneEmitter {
public:
    LaneEmitter(LLVMBuilderRef builder, LLVMTypeRef type, int width, const Provenance& provenance)
        : builder_(builder), type_(type), width_(width), provenance_(provenance) {}

    LLVMValueRef pack(const std::map<SignalId, std::uint64_t>& groups) {
        auto result = literal(type_, 0);
        const auto full_mask = ~std::uint64_t{0} >> (kMaxWidth - width_);
        for (const auto& [id, mask] : groups) {
            if (id == kOne) {
                result = LLVMBuildOr(builder_, result, literal(type_, mask), "lanes.join");
            } else {
                auto value = word(id);
                if (mask != full_mask) value = LLVMBuildAnd(builder_, value, literal(type_, mask), "lanes.mask");
                if (LLVMIsAConstantInt(result) && LLVMConstIntGetZExtValue(result) == 0) result = value;
                else result = LLVMBuildOr(builder_, result, value, "lanes.join");
            }
        }
        return result;
    }

private:
    LLVMValueRef word(SignalId id) {
        if (id == kOne) return LLVMConstAllOnes(type_);
        const auto found = emitted_.find(id);
        if (found != emitted_.end()) return found->second;
        const auto [op, lhs, rhs] = provenance_.signals[id];
        LLVMValueRef value;
        if (op == kSource) {
            value = provenance_.sources[lhs];
            // Handle right shifts before narrowing so high source bits stay available.
            if (rhs > 0) value = LLVMBuildLShr(builder_, value, literal(LLVMTypeOf(value), rhs), "lanes.right");
            const int source_width = width_of(value);
            if (source_width < width_) value = LLVMBuildZExt(builder_, value, type_, "lanes.width");
            if (source_width > width_) value = LLVMBuildTrunc(builder_, value, type_, "lanes.width");
            if (rhs < 0) value = LLVMBuildShl(builder_, value, literal(type_, -rhs), "lanes.left");
        } else {
            const auto left = word(lhs);
            const auto right = word(static_cast<SignalId>(rhs));
            value = LLVMBuildBinOp(builder_, op, left, right, "lanes.gate");
        }
        emitted_.emplace(id, value);
        return value;
    }

    LLVMBuilderRef builder_;
    LLVMTypeRef type_;
    int width_;
    const Provenance& provenance_;
    std::unordered_map<SignalId, LLVMValueRef> emitted_;
};

Instructions removable(LLVMValueRef root, const InstructionSet& traced,
                       const InstructionSet& retired) {
    Instructions dead{root};
    std::unordered_map<LLVMValueRef, unsigned> remaining;
    for (std::size_t i = 0; i < dead.size(); ++i) {
        const auto user = dead[i];
        for (int operand = 0; operand < LLVMGetNumOperands(user); ++operand) {
            auto value = LLVMGetOperand(user, operand);
            if (traced.count(value) == 0) continue;
            auto [it, inserted] = remaining.emplace(value, 0);
            if (inserted) {
                for (auto use = LLVMGetFirstUse(value); use; use = LLVMGetNextUse(use)) {
                    if (retired.count(LLVMGetUser(use)) == 0) ++it->second;
                }
            }
            if (--it->second == 0) dead.push_back(value);
        }
    }
    return dead;
}

void try_recover(LLVMBuilderRef builder, LLVMValueRef root, Instructions& dead,
                 InstructionSet& retired, BitLaneReport& report) {
    const int width = width_of(root);
    if (width <= 1 || LLVMGetIsDisjoint(root)) return;
    auto use = LLVMGetFirstUse(root);
    while (use && retired.count(LLVMGetUser(use)) != 0) use = LLVMGetNextUse(use);
    if (!use) return;

    // A plain OR of opaque inputs cannot repack lanes.
    if (!LLVMIsAInstruction(LLVMGetOperand(root, 0)) && !LLVMIsAInstruction(LLVMGetOperand(root, 1))) return;
    Provenance provenance(LLVMGetInstructionParent(root));
    const auto* lanes = provenance.trace(root);
    if (!lanes || provenance.traced.size() <= 1) return;
    // Equal gate trees with equal source offsets can share a single word computation.
    std::map<SignalId, std::uint64_t> groups;
    for (int i = 0; i < width; ++i) {
        if ((*lanes)[i] == kZero) continue;
        const auto relative = provenance.relative((*lanes)[i], i);
        if (relative == kUnknown) return;
        groups[relative] |= std::uint64_t{1} << i;
    }
    // One-off expressions cannot establish a parallel operation. A rewrite can still
    // retain isolated lanes when some other equivalence class packs multiple lanes.
    const auto multiple_lanes = [](const auto& group) { return (group.second & (group.second - 1)) != 0; };
    if (std::none_of(groups.begin(), groups.end(), multiple_lanes)) return;

    const auto previous = LLVMGetPreviousInstruction(root);
    LLVMPositionBuilderBefore(builder, root);
    auto replacement = LaneEmitter(builder, LLVMTypeOf(root), width, provenance).pack(groups);
    Instructions inserted;
    for (auto inst = LLVMGetPreviousInstruction(root); inst != previous; inst = LLVMGetPreviousInstruction(inst)) {
        inserted.push_back(inst);
    }
    const auto removed = removable(root, provenance.traced, retired);
    if (inserted.size() >= removed.size()) {
        for (auto inst : inserted) LLVMInstructionEraseFromParent(inst);
        return;
    }
    LLVMReplaceAllUsesWith(root, replacement);
    dead.insert(dead.end(), removed.begin(), removed.end());
    retired.insert(removed.begin(), removed.end());
    ++report.roots;
    report.inserted += inserted.size();
    report.removed += removed.size();
}

}  // namespace

BitLaneReport recover_bit_lanes(LLVMModuleRef module) {
    BitLaneReport report;
    std::unique_ptr<LLVMOpaqueBuilder, decltype(&LLVMDisposeBuilder)> builder(
        LLVMCreateBuilderInContext(LLVMGetModuleContext(module)), LLVMDisposeBuilder);
    for (auto fn = LLVMGetFirstFunction(module); fn; fn = LLVMGetNextFunction(fn)) {
        Instructions roots;
        for (auto block = LLVMGetFirstBasicBlock(fn); block; block = LLVMGetNextBasicBlock(block)) {
            for (auto inst = LLVMGetFirstInstruction(block); inst; inst = LLVMGetNextInstruction(inst)) {
                if (LLVMGetInstructionOpcode(inst) == LLVMOr) roots.push_back(inst);
            }
        }
        Instructions dead;
        InstructionSet retired;
        for (auto it = roots.rbegin(); it != roots.rend(); ++it) {
            if (retired.count(*it) == 0) try_recover(builder.get(), *it, dead, retired, report);
        }
        for (auto inst : dead) LLVMInstructionEraseFromParent(inst);
    }
    return report;
}

}  // namespace simplexc::codegen
