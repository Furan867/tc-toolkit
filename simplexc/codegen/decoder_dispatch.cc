#include "decoder_dispatch.hh"

#include <llvm-c/Core.h>

#include <algorithm>
#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace simplexc::codegen {
namespace {

using Block = LLVMBasicBlockRef;
using Value = LLVMValueRef;
using Blocks = std::vector<Block>;
using Values = std::vector<Value>;

constexpr std::size_t kInstructionBudget = 4096;
constexpr std::size_t kMaxCases = 8;

std::string name(Value value) {
    std::size_t size = 0;
    const char* text = LLVMGetValueName2(value, &size);
    return size == 0 ? std::string{} : std::string(text, size);
}

struct FunctionGraph {
    Blocks blocks;
    std::unordered_map<Block, Blocks> successors;
    std::unordered_map<Block, Blocks> predecessors;

    explicit FunctionGraph(Value function) {
        for (auto block = LLVMGetFirstBasicBlock(function); block;
             block = LLVMGetNextBasicBlock(block)) {
            blocks.push_back(block);
            auto term = LLVMGetBasicBlockTerminator(block);
            for (unsigned i = 0; i < LLVMGetNumSuccessors(term); ++i) {
                auto successor = LLVMGetSuccessor(term, i);
                successors[block].push_back(successor);
                predecessors[successor].push_back(block);
            }
            successors.try_emplace(block);
            predecessors.try_emplace(block);
        }
    }
};

bool has_duplication_constraint(Value call, Value callee) {
    const auto index = static_cast<LLVMAttributeIndex>(LLVMAttributeFunctionIndex);
    const auto noduplicate = LLVMGetEnumAttributeKindForName("noduplicate", sizeof("noduplicate") - 1);
    const auto convergent = LLVMGetEnumAttributeKindForName("convergent", sizeof("convergent") - 1);
    for (auto kind : {noduplicate, convergent}) {
        if (LLVMGetCallSiteEnumAttribute(call, index, kind) ||
            LLVMGetEnumAttributeAtIndex(callee, index, kind)) return true;
    }
    return false;
}

bool clonable(Value inst) {
    if (LLVMHasMetadata(inst) || LLVMGetFirstDbgRecord(inst)) return false;
    switch (LLVMGetInstructionOpcode(inst)) {
        case LLVMPHI: case LLVMUncondBr: case LLVMCondBr: case LLVMSwitch:
        case LLVMAdd: case LLVMSub: case LLVMMul:
        case LLVMUDiv: case LLVMSDiv: case LLVMURem: case LLVMSRem:
        case LLVMShl: case LLVMLShr: case LLVMAShr:
        case LLVMAnd: case LLVMOr: case LLVMXor:
        case LLVMTrunc: case LLVMZExt: case LLVMSExt:
        case LLVMPtrToInt: case LLVMIntToPtr: case LLVMBitCast:
        case LLVMGetElementPtr: case LLVMICmp: case LLVMSelect: case LLVMFreeze:
        case LLVMLoad: case LLVMStore:
            return true;
        case LLVMCall: {
            if (LLVMGetNumOperandBundles(inst) || LLVMIsTailCall(inst)) return false;
            auto callee = LLVMGetCalledValue(inst);
            if (!LLVMIsAFunction(callee) || !LLVMGetIntrinsicID(callee) ||
                has_duplication_constraint(inst, callee)) return false;
            const auto intrinsic = name(callee);
            return intrinsic.rfind("llvm.umin.", 0) == 0 || intrinsic.rfind("llvm.umax.", 0) == 0 ||
                   intrinsic.rfind("llvm.smin.", 0) == 0 || intrinsic.rfind("llvm.smax.", 0) == 0;
        }
        default:
            return false;
    }
}

struct Region {
    Value root;
    Block start;
    Block join;
    Blocks blocks;
    Blocks exits;
    Values live_out;
    std::map<unsigned long long, Value> cases;
    std::size_t instructions = 0;
    std::size_t controls = 0;

    bool repeated = false;

    auto score() const {
        return std::tuple(repeated, controls, cases.size(),
                          -static_cast<long long>(live_out.size()),
                          -static_cast<long long>(instructions));
    }
};

bool collect_region(const FunctionGraph& graph, Region& region, Block block,
                    std::unordered_map<Block, bool>& visited, std::size_t limit) {
    if (block == region.join) return true;
    const auto [position, inserted] = visited.try_emplace(block, false);
    if (!inserted) return position->second;
    const auto& successors = graph.successors.at(block);
    if (successors.empty()) return false;
    auto inst = block == region.start ? LLVMGetNextInstruction(region.root)
                                      : LLVMGetFirstInstruction(block);
    for (; inst; inst = LLVMGetNextInstruction(inst)) {
        if (!clonable(inst) || ++region.instructions > limit) return false;
    }
    region.blocks.push_back(block);
    for (auto successor : successors) {
        if (!collect_region(graph, region, successor, visited, limit)) return false;
    }
    visited.at(block) = true;
    return true;
}

Value compared_constant(Value compare, Value root) {
    if (!LLVMIsAICmpInst(compare)) return nullptr;
    const auto predicate = LLVMGetICmpPredicate(compare);
    if (predicate != LLVMIntEQ && predicate != LLVMIntNE) return nullptr;
    auto left = LLVMGetOperand(compare, 0);
    auto right = LLVMGetOperand(compare, 1);
    if (right == root) std::swap(left, right);
    return left == root ? LLVMIsAConstantInt(right) : nullptr;
}

bool in_region(Value value, const Region& region,
               const std::unordered_map<Block, bool>& visited) {
    if (!LLVMIsAInstruction(value)) return false;
    const auto block = LLVMGetInstructionParent(value);
    if (block != region.start) return visited.count(block) != 0;
    for (auto inst = LLVMGetNextInstruction(region.root); inst;
         inst = LLVMGetNextInstruction(inst)) {
        if (inst == value) return true;
    }
    return false;
}

void count_controls(const Region& region, Value value, std::unordered_set<Value>& controls,
                    std::unordered_set<Value>& visited_values,
                    const std::unordered_map<Block, bool>& visited_blocks) {
    if (!visited_values.insert(value).second) return;
    for (auto use = LLVMGetFirstUse(value); use; use = LLVMGetNextUse(use)) {
        auto user = LLVMGetUser(use);
        if (!in_region(user, region, visited_blocks)) continue;
        const auto opcode = LLVMGetInstructionOpcode(user);
        if (((opcode == LLVMSelect || opcode == LLVMSwitch) && LLVMGetOperand(user, 0) == value) ||
            (opcode == LLVMCondBr && LLVMGetCondition(user) == value)) {
            controls.insert(user);
        }
        if (opcode == LLVMAnd || opcode == LLVMOr || opcode == LLVMXor || opcode == LLVMFreeze ||
            opcode == LLVMPHI || opcode == LLVMSelect) {
            if (LLVMGetTypeKind(LLVMTypeOf(user)) == LLVMIntegerTypeKind &&
                LLVMGetIntTypeWidth(LLVMTypeOf(user)) == 1) {
                count_controls(region, user, controls, visited_values, visited_blocks);
            }
        }
    }
}

bool reaches_block_without(const FunctionGraph& graph, Block start, Block goal, Block excluded) {
    Blocks pending{start};
    std::unordered_set<Block> visited;
    while (!pending.empty()) {
        const auto block = pending.back();
        pending.pop_back();
        if (block == excluded || !visited.insert(block).second) continue;
        if (block == goal) return true;
        const auto& successors = graph.successors.at(block);
        pending.insert(pending.end(), successors.begin(), successors.end());
    }
    return false;
}

bool is_region_exit_use(LLVMUseRef use, Value phi, const Region& region,
                        const std::unordered_map<Block, bool>& visited) {
    if (!LLVMIsAPHINode(phi) || LLVMGetInstructionParent(phi) != region.join) return false;
    for (unsigned i = 0; i < LLVMCountIncoming(phi); ++i) {
        if (LLVMGetOperandUse(phi, i) == use) return visited.count(LLVMGetIncomingBlock(phi, i)) != 0;
    }
    return false;
}

std::optional<Region> analyze_region(const FunctionGraph& graph, Value root, Block join,
                                     std::size_t budget) {
    const auto start = LLVMGetInstructionParent(root);
    Region region{root, start, join, {}, {}, {}, {}};
    std::unordered_map<Block, bool> visited;
    if (start == join || !collect_region(graph, region, start, visited, budget / 2)) {
        return std::nullopt;
    }
    std::unordered_set<Value> controls;
    std::unordered_set<Value> visited_values;
    for (auto use = LLVMGetFirstUse(root); use; use = LLVMGetNextUse(use)) {
        auto compare = LLVMGetUser(use);
        if (!in_region(compare, region, visited)) continue;
        if (auto constant = compared_constant(compare, root)) {
            region.cases.emplace(LLVMConstIntGetZExtValue(constant), constant);
            count_controls(region, compare, controls, visited_values, visited);
        }
    }
    region.controls = controls.size();
    if (region.cases.size() < 2 || region.cases.size() > kMaxCases || region.controls < 2 ||
        region.cases.size() > budget / region.instructions) return std::nullopt;

    bool closed_join = true;
    for (auto predecessor : graph.predecessors.at(join)) {
        if (visited.count(predecessor)) region.exits.push_back(predecessor);
        else closed_join = false;
    }
    for (auto block : region.blocks) {
        if (block != start) {
            for (auto predecessor : graph.predecessors.at(block)) {
                if (!visited.count(predecessor)) return std::nullopt;
            }
        }
        const auto label = LLVMBasicBlockAsValue(block);
        for (auto use = LLVMGetFirstUse(label); use; use = LLVMGetNextUse(use)) {
            if (LLVMIsABlockAddress(LLVMGetUser(use))) return std::nullopt;
        }
        auto inst = block == start ? LLVMGetNextInstruction(root) : LLVMGetFirstInstruction(block);
        for (; inst; inst = LLVMGetNextInstruction(inst)) {
            bool escapes = false;
            for (auto use = LLVMGetFirstUse(inst); use; use = LLVMGetNextUse(use)) {
                auto user = LLVMGetUser(use);
                if (!LLVMIsAInstruction(user)) return std::nullopt;
                if (in_region(user, region, visited)) continue;
                if (is_region_exit_use(use, user, region, visited)) continue;
                escapes = true;
            }
            if (!escapes) continue;
            // There can be no other way to reach a use after the join with its value undefined.
            if (!closed_join || reaches_block_without(graph, start, join, block)) {
                return std::nullopt;
            }
            region.live_out.push_back(inst);
        }
    }
    const auto added = region.cases.size() * (region.instructions + 1) + region.live_out.size() + 2;
    if (added > budget) return std::nullopt;
    region.repeated = reaches_block_without(graph, join, start, nullptr);
    return region;
}

std::optional<Region> find_region(LLVMModuleRef module) {
    std::optional<Region> best;
    for (auto fn = LLVMGetFirstFunction(module); fn; fn = LLVMGetNextFunction(fn)) {
        if (!LLVMCountBasicBlocks(fn)) continue;
        const FunctionGraph graph(fn);
        for (auto block : graph.blocks) {
            for (auto root = LLVMGetFirstInstruction(block); root;
                 root = LLVMGetNextInstruction(root)) {
                auto type = LLVMTypeOf(root);
                if (LLVMGetTypeKind(type) != LLVMIntegerTypeKind || LLVMGetIntTypeWidth(type) > 64 ||
                    LLVMIsATerminatorInst(root) || LLVMIsAPHINode(root)) continue;
                std::unordered_set<Value> constants;
                for (auto use = LLVMGetFirstUse(root); use; use = LLVMGetNextUse(use)) {
                    if (auto value = compared_constant(LLVMGetUser(use), root)) {
                        constants.insert(value);
                    }
                }
                if (constants.size() < 2) continue;
                for (auto join : graph.blocks) {
                    auto region = analyze_region(graph, root, join, kInstructionBudget);
                    if (region && (!best || region->score() > best->score())) best = std::move(region);
                }
            }
        }
    }
    return best;
}

struct Version {
    std::unordered_map<Block, Block> blocks;
    std::unordered_map<Value, Value> values;

    Value value(Value original) const {
        if (auto found = values.find(original); found != values.end()) return found->second;
        if (LLVMValueIsBasicBlock(original)) {
            auto block = LLVMValueAsBasicBlock(original);
            if (auto found = blocks.find(block); found != blocks.end()) {
                return LLVMBasicBlockAsValue(found->second);
            }
        }
        return original;
    }

    Block block(Block original) const {
        return LLVMValueAsBasicBlock(value(LLVMBasicBlockAsValue(original)));
    }
};

void add_incoming(Value phi, Value value, Block block) {
    LLVMAddIncoming(phi, &value, &block, 1);
}

void copy_incoming(Value phi, Value original, const Version& version) {
    for (unsigned i = 0; i < LLVMCountIncoming(original); ++i) {
        add_incoming(phi, version.value(LLVMGetIncomingValue(original, i)),
                     version.block(LLVMGetIncomingBlock(original, i)));
    }
}

void specialize(const Region& region, LLVMContextRef context) {
    auto builder = LLVMCreateBuilderInContext(context);
    auto function = LLVMGetBasicBlockParent(region.start);
    auto first = LLVMGetNextInstruction(region.root);
    LLVMPositionBuilderBefore(builder, first);
    // Switch cannot consume poison. Freeze once for all uses so every case proves the substituted
    // value, even when the original decoder had a use that could mask poison or consume undef.
    auto frozen = LLVMBuildFreeze(builder, region.root, "decoder.frozen");
    LLVMReplaceAllUsesWith(region.root, frozen);
    LLVMSetOperand(frozen, 0, region.root);

    auto fallback = LLVMAppendBasicBlockInContext(context, function, "decoder.default");
    std::vector<Version> versions;
    for (const auto& [constant, literal] : region.cases) {
        Version version;
        version.values.emplace(frozen, literal);
        const auto prefix = "decoder.case." + std::to_string(constant);
        for (auto block : region.blocks) {
            const auto label = block == region.start ? prefix
                : prefix + "." + name(LLVMBasicBlockAsValue(block));
            auto clone = LLVMAppendBasicBlockInContext(context, function, label.c_str());
            version.blocks.emplace(block, clone);
            LLVMPositionBuilderAtEnd(builder, clone);
            for (auto inst = block == region.start ? first : LLVMGetFirstInstruction(block);
                 inst; inst = LLVMGetNextInstruction(inst)) {
                Value copy;
                if (LLVMIsAPHINode(inst)) {
                    copy = LLVMBuildPhi(builder, LLVMTypeOf(inst), "decoder.phi");
                } else {
                    copy = LLVMInstructionClone(inst);
                    LLVMInsertIntoBuilder(builder, copy);
                }
                version.values.emplace(inst, copy);
            }
        }
        for (const auto& [original, copy] : version.values) {
            if (original == frozen) continue;
            if (LLVMIsAPHINode(original)) copy_incoming(copy, original, version);
            else {
                for (int i = 0; i < LLVMGetNumOperands(copy); ++i) {
                    LLVMSetOperand(copy, i, version.value(LLVMGetOperand(copy, i)));
                }
            }
        }
        versions.push_back(std::move(version));
    }

    LLVMPositionBuilderAtEnd(builder, fallback);
    for (auto inst = first; inst;) {
        auto next = LLVMGetNextInstruction(inst);
        const auto label = name(inst);
        LLVMInstructionRemoveFromParent(inst);
        LLVMInsertIntoBuilderWithName(builder, inst, label.c_str());
        inst = next;
    }
    LLVMPositionBuilderAtEnd(builder, region.start);
    auto dispatch = LLVMBuildSwitch(builder, frozen, fallback, static_cast<unsigned>(versions.size()));
    for (const auto& version : versions) {
        LLVMAddCase(dispatch, version.value(frozen), version.block(region.start));
    }

    const Version original{{{region.start, fallback}}, {}};
    const std::unordered_set<Block> exits(region.exits.begin(), region.exits.end());
    for (auto phi = LLVMGetFirstInstruction(region.join); LLVMIsAPHINode(phi);) {
        auto next = LLVMGetNextInstruction(phi);
        LLVMPositionBuilderBefore(builder, phi);
        auto replacement = LLVMBuildPhi(builder, LLVMTypeOf(phi), "decoder.join.phi");
        copy_incoming(replacement, phi, original);
        for (unsigned i = 0; i < LLVMCountIncoming(phi); ++i) {
            auto predecessor = LLVMGetIncomingBlock(phi, i);
            if (!exits.count(predecessor)) continue;
            for (const auto& version : versions) {
                add_incoming(replacement, version.value(LLVMGetIncomingValue(phi, i)),
                             version.block(predecessor));
            }
        }
        LLVMReplaceAllUsesWith(phi, replacement);
        LLVMInstructionEraseFromParent(phi);
        phi = next;
    }
    std::unordered_set<Block> inside(region.blocks.begin(), region.blocks.end());
    inside.erase(region.start);
    inside.insert(fallback);
    LLVMPositionBuilderBefore(builder, LLVMGetFirstInstruction(region.join));
    for (auto value : region.live_out) {
        auto merged = LLVMBuildPhi(builder, LLVMTypeOf(value), "decoder.liveout");
        for (auto use = LLVMGetFirstUse(value); use;) {
            auto next = LLVMGetNextUse(use);
            auto user = LLVMGetUser(use);
            auto parent = LLVMGetInstructionParent(user);
            if (!inside.count(parent) && !(parent == region.join && LLVMIsAPHINode(user))) {
                for (int i = 0; i < LLVMGetNumOperands(user); ++i) {
                    if (LLVMGetOperandUse(user, i) == use) LLVMSetOperand(user, i, merged);
                }
            }
            use = next;
        }
        for (auto predecessor : region.exits) {
            add_incoming(merged, value, original.block(predecessor));
            for (const auto& version : versions) {
                add_incoming(merged, version.value(value), version.block(predecessor));
            }
        }
    }
    for (auto block : region.blocks) {
        if (block == region.start) continue;
        for (auto phi = LLVMGetFirstInstruction(block); phi && LLVMIsAPHINode(phi);) {
            auto next = LLVMGetNextInstruction(phi);
            for (unsigned i = 0; i < LLVMCountIncoming(phi); ++i) {
                if (LLVMGetIncomingBlock(phi, i) != region.start) continue;
                LLVMPositionBuilderBefore(builder, phi);
                auto replacement = LLVMBuildPhi(builder, LLVMTypeOf(phi), "decoder.default.phi");
                copy_incoming(replacement, phi, original);
                LLVMReplaceAllUsesWith(phi, replacement);
                LLVMInstructionEraseFromParent(phi);
                break;
            }
            phi = next;
        }
    }
    LLVMDisposeBuilder(builder);
}

}  // namespace

std::optional<DecoderDispatchReport> version_decoder_dispatch(LLVMModuleRef module) {
    const auto region = find_region(module);
    if (!region) return std::nullopt;
    specialize(*region, LLVMGetModuleContext(module));
    return DecoderDispatchReport{region->cases.size(), region->controls,
                                 region->cases.size() * region->instructions};
}

}  // namespace simplexc::codegen
