#include "decoder_dispatch.hh"

#include <llvm-c/Core.h>

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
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
constexpr std::size_t kMaxClusterClasses = 12;
constexpr std::size_t kMaxClusterCaseKeys = 32;
constexpr int kMaxClusterBits = 7;
constexpr std::size_t kMaxClusterTests = 32;

struct MaskTest {
    Value compare;
    std::uint64_t mask;
    std::uint64_t constant;
    bool negated;
};

struct MaskCluster {
    Value source;
    std::uint64_t mask = 0;
    std::vector<MaskTest> tests;
    std::map<std::uint64_t, std::vector<std::uint64_t>> classes;
    std::uint64_t default_class = 0;
};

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

bool clonable(Value inst, bool field = false) {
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
        case LLVMUnreachable: return field;
        case LLVMCall: {
            if (LLVMGetNumOperandBundles(inst) || LLVMIsTailCall(inst)) return false;
            auto callee = LLVMGetCalledValue(inst);
            if (!LLVMIsAFunction(callee) || !LLVMGetIntrinsicID(callee) ||
                has_duplication_constraint(inst, callee)) return false;
            const auto intrinsic = name(callee);
            return intrinsic.rfind("llvm.umin.", 0) == 0 || intrinsic.rfind("llvm.umax.", 0) == 0 ||
                   intrinsic.rfind("llvm.smin.", 0) == 0 || intrinsic.rfind("llvm.smax.", 0) == 0 ||
                   (field && intrinsic.rfind("llvm.bswap.", 0) == 0);
        }
        default:
            return false;
    }
}

struct Region {
    Value first;
    Block start;
    Block join;
    Blocks blocks;
    Blocks exits;
    Values live_out;
    std::map<unsigned long long, Value> cases;
    std::size_t instructions = 0;
    std::size_t controls = 0;

    bool repeated = false;
    std::optional<MaskCluster> cluster;
    Value field = nullptr;
    std::uint64_t mask = 0;
    std::uint64_t extra = 0;
    std::optional<std::uint64_t> extra_guard;
    std::vector<std::uint64_t> keys;

    Region(Value first_instruction, Block join_block)
        : first(first_instruction), start(LLVMGetInstructionParent(first)), join(join_block) {}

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
    if (successors.empty() &&
        !(region.field && LLVMIsAUnreachableInst(LLVMGetBasicBlockTerminator(block)))) return false;
    auto inst = block == region.start ? region.first : LLVMGetFirstInstruction(block);
    for (; inst; inst = LLVMGetNextInstruction(inst)) {
        if (!clonable(inst, region.field != nullptr) || ++region.instructions > limit) return false;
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
    for (auto inst = region.first; inst; inst = LLVMGetNextInstruction(inst)) {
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

bool check_region_boundaries(const FunctionGraph& graph, Region& region,
                             const std::unordered_map<Block, bool>& visited) {
    const auto start = region.start;
    const auto join = region.join;
    bool closed_join = true;
    for (auto predecessor : graph.predecessors.at(join)) {
        if (visited.count(predecessor)) region.exits.push_back(predecessor);
        else closed_join = false;
    }
    for (auto block : region.blocks) {
        if (block != start) {
            for (auto predecessor : graph.predecessors.at(block)) {
                if (!visited.count(predecessor)) return false;
            }
        }
        const auto label = LLVMBasicBlockAsValue(block);
        for (auto use = LLVMGetFirstUse(label); use; use = LLVMGetNextUse(use)) {
            if (LLVMIsABlockAddress(LLVMGetUser(use))) return false;
        }
        auto inst = block == start ? region.first : LLVMGetFirstInstruction(block);
        for (; inst; inst = LLVMGetNextInstruction(inst)) {
            bool escapes = false;
            for (auto use = LLVMGetFirstUse(inst); use; use = LLVMGetNextUse(use)) {
                auto user = LLVMGetUser(use);
                if (!LLVMIsAInstruction(user)) return false;
                if (in_region(user, region, visited)) continue;
                if (is_region_exit_use(use, user, region, visited)) continue;
                escapes = true;
            }
            if (!escapes) continue;
            // There can be no other way to reach a use after the join with its value undefined.
            if (!closed_join || reaches_block_without(graph, start, join, block)) return false;
            region.live_out.push_back(inst);
        }
    }
    region.repeated = reaches_block_without(graph, join, start, nullptr);
    return true;
}

std::optional<Region> analyze_region(const FunctionGraph& graph, Value root, Block join,
                                     std::size_t budget) {
    Region region(LLVMGetNextInstruction(root), join);
    std::unordered_map<Block, bool> visited;
    if (region.start == join || !collect_region(graph, region, region.start, visited, budget / 2)) {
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
        region.cases.size() > budget / region.instructions ||
        !check_region_boundaries(graph, region, visited)) return std::nullopt;
    const auto added = region.cases.size() * (region.instructions + 1) + region.live_out.size() + 2;
    if (added > budget) return std::nullopt;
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

std::optional<MaskTest> masked_test(Value compare, Value& source) {
    if (!LLVMIsAICmpInst(compare)) return std::nullopt;
    const auto predicate = LLVMGetICmpPredicate(compare);
    if (predicate != LLVMIntEQ && predicate != LLVMIntNE) return std::nullopt;
    auto masked = LLVMGetOperand(compare, 0);
    auto constant = LLVMGetOperand(compare, 1);
    if (LLVMIsAConstantInt(masked)) std::swap(masked, constant);
    if (!LLVMIsAConstantInt(constant) || LLVMGetIntTypeWidth(LLVMTypeOf(constant)) > 64 ||
        !LLVMIsAInstruction(masked) || LLVMGetInstructionOpcode(masked) != LLVMAnd) {
        return std::nullopt;
    }
    source = LLVMGetOperand(masked, 0);
    auto literal = LLVMGetOperand(masked, 1);
    if (LLVMIsAConstantInt(source)) std::swap(source, literal);
    if (!LLVMIsAConstantInt(literal)) return std::nullopt;
    const auto mask = LLVMConstIntGetZExtValue(literal);
    const auto bits = LLVMConstIntGetZExtValue(constant);
    if (mask == 0 || std::popcount(mask) > kMaxClusterBits || (bits & ~mask) != 0) {
        return std::nullopt;
    }
    return MaskTest{compare, mask, bits, predicate == LLVMIntNE};
}

bool collect_classes(MaskCluster& cluster) {
    std::size_t default_size = 0;
    for (std::uint64_t key = cluster.mask;; key = (key - 1) & cluster.mask) {
        std::uint64_t outcomes = 0;
        for (std::size_t i = 0; i < cluster.tests.size(); ++i) {
            const auto& test = cluster.tests[i];
            if (((key & test.mask) == test.constant) != test.negated) {
                outcomes |= std::uint64_t{1} << i;
            }
        }
        auto& keys = cluster.classes[outcomes];
        keys.push_back(key);
        if (cluster.classes.size() > kMaxClusterClasses) return false;
        if (keys.size() > default_size) {
            cluster.default_class = outcomes;
            default_size = keys.size();
        }
        if (key == 0) break;
    }
    const auto explicit_keys = (std::size_t{1} << std::popcount(cluster.mask)) - default_size;
    return cluster.classes.size() > 1 && explicit_keys <= kMaxClusterCaseKeys;
}

std::optional<Region> find_cluster_region(LLVMModuleRef module) {
    std::optional<Region> best;
    const auto score = [](const Region& region) {
        return std::tuple(region.repeated, region.controls,
                          -static_cast<long long>((region.cluster->classes.size() - 1) *
                                                  region.instructions));
    };
    for (auto fn = LLVMGetFirstFunction(module); fn; fn = LLVMGetNextFunction(fn)) {
        if (!LLVMCountBasicBlocks(fn)) continue;
        const FunctionGraph graph(fn);
        std::unordered_map<Value, std::vector<MaskTest>> by_source;
        for (auto block : graph.blocks) {
            for (auto inst = LLVMGetFirstInstruction(block); inst; inst = LLVMGetNextInstruction(inst)) {
                Value source = nullptr;
                if (const auto test = masked_test(inst, source)) by_source[source].push_back(*test);
            }
        }
        for (auto block : graph.blocks) {
            for (auto first = LLVMGetFirstInstruction(block); first; first = LLVMGetNextInstruction(first)) {
                Value source = nullptr;
                const auto first_test = masked_test(first, source);
                if (!first_test) continue;
                const auto& tests = by_source.at(source);
                std::vector<std::uint64_t> unions;
                for (const auto& test : tests) {
                    const auto combined = first_test->mask | test.mask;
                    if (test.mask != first_test->mask && (test.mask & first_test->mask) != 0 &&
                        std::popcount(combined) <= kMaxClusterBits &&
                        std::ranges::find(unions, combined) == unions.end()) {
                        unions.push_back(combined);
                    }
                }
                if (unions.empty()) continue;
                for (auto join : graph.blocks) {
                    Region region(first, join);
                    std::unordered_map<Block, bool> visited;
                    if (block == join || !collect_region(graph, region, block, visited,
                                                         kInstructionBudget / 2)) continue;
                    for (auto mask : unions) {
                        MaskCluster cluster{source, mask, {}, {}, 0};
                        std::unordered_set<Value> controls;
                        std::unordered_set<Value> visited_values;
                        bool different_masks = false;
                        for (const auto& test : tests) {
                            if ((test.mask & ~mask) != 0 || !in_region(test.compare, region, visited)) {
                                continue;
                            }
                            cluster.tests.push_back(test);
                            different_masks |= test.mask != first_test->mask;
                            count_controls(region, test.compare, controls, visited_values, visited);
                        }
                        if (!different_masks || cluster.tests.size() > kMaxClusterTests ||
                            controls.size() < 2) continue;
                        if (!collect_classes(cluster)) continue;
                        auto candidate = region;
                        candidate.controls = controls.size();
                        if (!check_region_boundaries(graph, candidate, visited)) continue;
                        const auto clones = cluster.classes.size() - 1;
                        const auto added = clones * (candidate.instructions + 1) +
                                           candidate.live_out.size() + 2;
                        if (added > kInstructionBudget) continue;
                        candidate.cluster = std::move(cluster);
                        if (!best || score(candidate) > score(*best)) best = std::move(candidate);
                    }
                }
            }
        }
    }
    return best;
}

// The pre-folding budget bounds compile time even if no clone simplifies.
constexpr std::size_t kMaxFieldInstructions = 2048;
constexpr std::size_t kMaxFieldCopies = 128;
constexpr std::size_t kFieldBudget = 98304;

struct Field {
    Value source;
    std::uint64_t mask;
    unsigned shift;
};

std::uint64_t full_mask(Value value) {
    return UINT64_MAX >> (64 - LLVMGetIntTypeWidth(LLVMTypeOf(value)));
}

// This analysis is only a profitability hint. Even an unhelpful guess will
// test the actual bits, not assume that the comparisons are exhaustive.
std::optional<Field> field_for(Value v) {
    if (LLVMGetTypeKind(LLVMTypeOf(v)) != LLVMIntegerTypeKind ||
        LLVMGetIntTypeWidth(LLVMTypeOf(v)) > 64) return {};
    unsigned offset = 0;
    auto mask = full_mask(v);
    while (LLVMIsAInstruction(v) && mask) {
        auto op = LLVMGetInstructionOpcode(v);
        if (op == LLVMAnd && LLVMIsAConstantInt(LLVMGetOperand(v, 1))) {
            mask &= LLVMConstIntGetZExtValue(LLVMGetOperand(v, 1));
        } else if (op == LLVMLShr && LLVMIsAConstantInt(LLVMGetOperand(v, 1))) {
            auto shift = LLVMConstIntGetZExtValue(LLVMGetOperand(v, 1));
            if (shift >= 64 - offset) return {};
            offset += static_cast<unsigned>(shift);
            mask <<= shift;
        } else if (op != LLVMTrunc && op != LLVMZExt) {
            if (!LLVMIsAPHINode(v) && std::popcount(mask) <= 8) return Field{v, mask, offset};
            return {};
        }
        v = LLVMGetOperand(v, 0);
        if (LLVMGetIntTypeWidth(LLVMTypeOf(v)) > 64) return {};
        mask &= full_mask(v);
    }
    return {};
}

unsigned span(std::uint64_t mask) {
    return static_cast<unsigned>(std::bit_width(mask >> std::countr_zero(mask)));
}

bool plan_keys(Region& r) {
    std::uint64_t singles = 0;
    std::map<std::uint64_t, std::uint64_t> gated;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> patterns;
    for (auto block : r.blocks) {
        for (auto i = block == r.start ? r.first : LLVMGetFirstInstruction(block); i;
             i = LLVMGetNextInstruction(i)) {
            auto op = LLVMGetInstructionOpcode(i);
            if (op == LLVMTrunc || op == LLVMAnd) {
                auto f = field_for(i);
                if (f && f->source == r.field && std::has_single_bit(f->mask)) singles |= f->mask;
            }
            if (op == LLVMSelect && LLVMIsAICmpInst(LLVMGetOperand(i, 0))) {
                auto cond = LLVMGetOperand(i, 0);
                const auto pred = LLVMGetICmpPredicate(cond);
                if ((pred == LLVMIntEQ || pred == LLVMIntNE) && LLVMIsAConstantInt(LLVMGetOperand(cond, 1))) {
                    auto guard = field_for(LLVMGetOperand(cond, 0));
                    auto arm = field_for(LLVMGetOperand(i, pred == LLVMIntEQ ? 1 : 2));
                    if (guard && guard->source == r.field && guard->mask == r.mask &&
                        arm && arm->source == r.field && !(arm->mask & r.mask)) {
                        auto key = LLVMConstIntGetZExtValue(LLVMGetOperand(cond, 1)) << guard->shift;
                        gated[key] |= arm->mask;
                    }
                }
            }
            if (op != LLVMICmp || !LLVMIsAConstantInt(LLVMGetOperand(i, 1))) continue;
            auto f = field_for(LLVMGetOperand(i, 0));
            if (!f || f->source != r.field) continue;
            if (std::has_single_bit(f->mask)) singles |= f->mask;
            // Expand a partial test into at most four primary keys.
            if ((f->mask & ~r.mask) || std::popcount(r.mask ^ f->mask) > 2) continue;
            patterns.emplace_back(f->mask, LLVMConstIntGetZExtValue(LLVMGetOperand(i, 1)) << f->shift);
        }
    }
    const auto limit = std::min(kMaxFieldCopies, kFieldBudget / (r.instructions + 2));
    for (auto key = r.mask;; key = (key - 1) & r.mask) {
        bool match = std::popcount(r.mask) <= 6;
        for (auto [mask, bits] : patterns) match |= (key & mask) == bits;
        if (match) r.keys.push_back(key);
        if (!key) break;
    }
    if (r.keys.size() < 2 || r.keys.size() > limit) return false;

    // Several neighbouring single-bit enables often feed a second mux tree.
    // Pack only disjoint fields whose entire span fits the original integer.
    singles &= ~r.mask;
    while (singles) {
        const auto start = std::countr_zero(singles);
        const auto len = std::min(std::countr_one(singles >> start), 4);
        if (len >= 2 && len > std::popcount(r.extra) &&
            span(r.mask) + static_cast<unsigned>(len) <= LLVMGetIntTypeWidth(LLVMTypeOf(r.field)) &&
            (r.keys.size() << len) <= limit) {
            r.extra = ((std::uint64_t{1} << len) - 1) << start;
        }
        singles &= singles - 1;
    }
    // A gated subdecoder should not multiply unrelated cases.
    if (!r.extra) {
        for (auto [key, bits] : gated) {
            if (std::ranges::find(r.keys, key) == r.keys.end() ||
                span(bits) < 2 || span(bits) > 6 || std::popcount(bits) <= std::popcount(r.extra) ||
                span(bits) != static_cast<unsigned>(std::popcount(bits)) ||
                span(bits) + span(r.mask) > LLVMGetIntTypeWidth(LLVMTypeOf(r.field)) ||
                r.keys.size() + (std::size_t{1} << span(bits)) - 1 > limit) continue;
            r.extra = bits;
            r.extra_guard = key;
        }
    }
    if (r.extra) {
        const auto primary = std::move(r.keys);
        r.keys.clear();
        for (auto k = r.mask | r.extra;; k = (k - 1) & (r.mask | r.extra)) {
            const auto main = k & r.mask;
            if (r.extra_guard && main != *r.extra_guard && (k & r.extra)) continue;
            if (std::ranges::find(primary, main) != primary.end()) r.keys.push_back(k);
            if (!k) break;
        }
    }
    return true;
}

std::optional<Region> find_field_region(LLVMModuleRef module) {
    std::optional<Region> best;
    for (auto fn = LLVMGetFirstFunction(module); fn; fn = LLVMGetNextFunction(fn)) {
        if (!LLVMCountBasicBlocks(fn)) continue;
        const FunctionGraph graph(fn);
        for (auto block : graph.blocks) {
            if (graph.predecessors.at(block).size() < 2) continue;
            std::vector<Field> fields;
            for (auto i = LLVMGetFirstInstruction(block); i; i = LLVMGetNextInstruction(i)) {
                if (!LLVMIsAICmpInst(i) || !LLVMIsAConstantInt(LLVMGetOperand(i, 1))) continue;
                auto field = field_for(LLVMGetOperand(i, 0));
                if (field && LLVMGetInstructionParent(field->source) == block) fields.push_back(*field);
            }
            for (auto field : fields) {
                if (std::popcount(field.mask) < 2) continue;
                std::size_t score = 0;
                for (auto other : fields) {
                    if (field.source == other.source && !(other.mask & ~field.mask)) ++score;
                }
                if (score < 3 || (best && best->controls >= score)) continue;
                // An early reconvergence would leave the expensive downstream
                // selectors eager even though the chosen key already fixes them.
                std::optional<Region> longest;
                for (auto join : graph.blocks) {
                    if (block == join) continue;
                    Region r(LLVMGetNextInstruction(field.source), join);
                    r.field = field.source;
                    r.mask = field.mask;
                    r.controls = score;
                    std::unordered_map<Block, bool> visited;
                    if (!collect_region(graph, r, block, visited, kMaxFieldInstructions) ||
                        r.instructions < 80 || (longest && r.instructions <= longest->instructions) ||
                        !check_region_boundaries(graph, r, visited) || !r.repeated || r.exits.empty()) continue;
                    longest = std::move(r);
                }
                if (longest && plan_keys(*longest)) best = std::move(longest);
            }
        }
    }
    return best;
}

// A loop latch can contain the final muxes and the stop condition. Leave
// its terminator (and thus all successor PHI predecessor identities) in place.
bool extend_region(Region& region, LLVMContextRef context) {
    auto join = region.join;
    auto fn = LLVMGetBasicBlockParent(join);
    const FunctionGraph graph(fn);
    if (graph.predecessors.at(join).size() != region.exits.size()) return true;
    const auto term = LLVMGetBasicBlockTerminator(join);
    auto end = LLVMGetFirstInstruction(join);
    auto length = region.instructions + 1;
    while (end != term && clonable(end, true)) {
        if (++length > kMaxFieldInstructions || (length + 2) * region.keys.size() > kFieldBudget) return true;
        end = LLVMGetNextInstruction(end);
    }
    if (end == LLVMGetFirstInstruction(join) || LLVMIsAPHINode(end)) return true;
    for (auto use = LLVMGetFirstUse(LLVMBasicBlockAsValue(join)); use; use = LLVMGetNextUse(use)) {
        if (LLVMIsABlockAddress(LLVMGetUser(use))) return true;
    }
    auto tail = LLVMInsertBasicBlockInContext(context, join, "field.tail");
    for (auto pred : region.exits) {
        auto branch = LLVMGetBasicBlockTerminator(pred);
        for (unsigned k = 0; k < LLVMGetNumSuccessors(branch); ++k) {
            if (LLVMGetSuccessor(branch, k) == join) LLVMSetSuccessor(branch, k, tail);
        }
    }
    auto b = LLVMCreateBuilderInContext(context);
    LLVMPositionBuilderAtEnd(b, tail);
    for (auto inst = LLVMGetFirstInstruction(join); inst != end;) {
        auto next = LLVMGetNextInstruction(inst);
        LLVMInstructionRemoveFromParent(inst);
        LLVMInsertIntoBuilder(b, inst);
        inst = next;
    }
    LLVMBuildBr(b, join);
    LLVMDisposeBuilder(b);
    Region fresh(region.first, join);
    std::unordered_map<Block, bool> visited;
    FunctionGraph updated(fn);
    fresh.field = region.field;
    if (!collect_region(updated, fresh, fresh.start, visited, kMaxFieldInstructions) ||
        !check_region_boundaries(updated, fresh, visited)) return false;
    fresh.mask = region.mask;
    fresh.extra = region.extra;
    fresh.extra_guard = region.extra_guard;
    fresh.keys = region.keys;
    fresh.controls = region.controls;
    region = std::move(fresh);
    return true;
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
    const auto first = region.first;
    LLVMPositionBuilderBefore(builder, first);
    Value selector;
    Value residual = nullptr;
    Value ungated = nullptr;
    if (region.field) {
        // The dispatch and the residual must see the same value even for undef.
        auto frozen = LLVMBuildFreeze(builder, region.field, "field.frozen");
        auto literal = [ty = LLVMTypeOf(frozen)](std::uint64_t n) { return LLVMConstInt(ty, n, false); };
        selector = LLVMBuildAnd(builder, frozen, literal(region.mask), "field.key");
        if (region.extra) {
            auto part = LLVMBuildAnd(builder, frozen, literal(region.extra), "field.extra");
            auto low = LLVMBuildLShr(builder, selector, literal(std::countr_zero(region.mask)), "field.low");
            auto high = LLVMBuildLShr(builder, part, literal(std::countr_zero(region.extra)), "field.high");
            auto shifted = LLVMBuildShl(builder, high, literal(span(region.mask)), "field.shift");
            if (region.extra_guard) {
                auto match = LLVMBuildICmp(builder, LLVMIntEQ, selector, literal(*region.extra_guard), "field.enable");
                shifted = LLVMBuildSelect(builder, match, shifted, literal(0), "field.enabled");
                ungated = LLVMBuildAnd(builder, frozen, literal(~region.mask), "field.ungated");
            }
            selector = LLVMBuildOr(builder, low, shifted, "field.id");
        }
        residual = LLVMBuildAnd(builder, frozen, literal(~(region.mask | region.extra)), "field.rest");
    } else if (region.cluster) {
        const auto& cluster = *region.cluster;
        // Freeze the dispatch input once. Each version substitutes only the proven comparisons.
        auto frozen = LLVMBuildFreeze(builder, cluster.source, "decoder.cluster.frozen");
        selector = LLVMBuildAnd(builder, frozen, LLVMConstInt(LLVMTypeOf(frozen), cluster.mask, false),
                                "decoder.cluster.key");
    } else {
        auto root = LLVMGetPreviousInstruction(first);
        // Switch cannot consume poison. Freeze all uses so case substitutions stay consistent.
        selector = LLVMBuildFreeze(builder, root, "decoder.frozen");
        LLVMReplaceAllUsesWith(root, selector);
        LLVMSetOperand(selector, 0, root);
    }

    auto fallback = LLVMAppendBasicBlockInContext(context, function, "decoder.default");
    std::vector<Version> versions;
    std::vector<Values> case_keys;
    std::unordered_map<Value, Value> default_values;
    const auto clone_version = [&](Version version, const std::string& prefix, Values keys,
                                   std::uint64_t specialization = 0) {
        for (auto block : region.blocks) {
            const auto label = block == region.start ? prefix
                : prefix + "." + name(LLVMBasicBlockAsValue(block));
            auto clone = LLVMAppendBasicBlockInContext(context, function, label.c_str());
            version.blocks.emplace(block, clone);
            LLVMPositionBuilderAtEnd(builder, clone);
            if (block == region.start && region.field) {
                auto bits = LLVMConstInt(LLVMTypeOf(selector), specialization, false);
                bool skip_extra = region.extra_guard && (specialization & region.mask) != *region.extra_guard;
                auto value = LLVMBuildOr(builder, skip_extra ? ungated : residual, bits, "field.specialized");
                version.values.emplace(region.field, value);
            }
            for (auto inst = block == region.start ? first : LLVMGetFirstInstruction(block);
                 inst; inst = LLVMGetNextInstruction(inst)) {
                if (version.values.contains(inst)) continue;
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
            if (original == region.field || !LLVMIsAInstruction(copy)) continue;
            if (LLVMIsAPHINode(original)) copy_incoming(copy, original, version);
            else {
                for (int i = 0; i < LLVMGetNumOperands(copy); ++i) {
                    LLVMSetOperand(copy, i, version.value(LLVMGetOperand(copy, i)));
                }
            }
        }
        versions.push_back(std::move(version));
        case_keys.push_back(std::move(keys));
    };
    if (region.field) {
        for (auto bits : region.keys) {
            auto key = bits;
            if (region.extra) {
                auto low = (bits & region.mask) >> std::countr_zero(region.mask);
                auto high = (bits & region.extra) >> std::countr_zero(region.extra);
                key = low | (high << span(region.mask));
            }
            clone_version(Version{}, "field." + std::to_string(key),
                          {LLVMConstInt(LLVMTypeOf(selector), key, false)}, bits);
        }
    } else if (region.cluster) {
        const auto& cluster = *region.cluster;
        for (const auto& [outcomes, keys] : cluster.classes) {
            Version version;
            for (std::size_t i = 0; i < cluster.tests.size(); ++i) {
                auto compare = cluster.tests[i].compare;
                const bool result = (outcomes & (std::uint64_t{1} << i)) != 0;
                version.values.emplace(compare, LLVMConstInt(LLVMTypeOf(compare), result, false));
            }
            if (outcomes == cluster.default_class) {
                default_values = std::move(version.values);
                continue;
            }
            Values literals;
            for (auto key : keys) literals.push_back(LLVMConstInt(LLVMTypeOf(selector), key, false));
            clone_version(std::move(version), "decoder.cluster." + std::to_string(outcomes),
                          std::move(literals));
        }
    } else {
        for (const auto& [constant, literal] : region.cases) {
            clone_version(Version{{}, {{selector, literal}}},
                          "decoder.case." + std::to_string(constant), {literal});
        }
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
    unsigned key_count = 0;
    for (const auto& keys : case_keys) key_count += static_cast<unsigned>(keys.size());
    auto dispatch = LLVMBuildSwitch(builder, selector, fallback, key_count);
    for (std::size_t i = 0; i < versions.size(); ++i) {
        for (auto key : case_keys[i]) LLVMAddCase(dispatch, key, versions[i].block(region.start));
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
    for (const auto& [compare, outcome] : default_values) {
        LLVMReplaceAllUsesWith(compare, outcome);
        LLVMInstructionEraseFromParent(compare);
    }
    LLVMDisposeBuilder(builder);
}

}  // namespace

std::optional<DecoderDispatchReport> version_decoder_dispatch(LLVMModuleRef module,
                                                              DecoderDispatchMode mode) {
    if (mode == DecoderDispatchMode::Off) return std::nullopt;
    auto region = mode == DecoderDispatchMode::Field ? find_field_region(module) :
                  mode == DecoderDispatchMode::Clustered ? find_cluster_region(module) : find_region(module);
    if (!region) return std::nullopt;
    if (region->field && !extend_region(*region, LLVMGetModuleContext(module))) return std::nullopt;
    specialize(*region, LLVMGetModuleContext(module));
    const auto cases = region->field ? region->keys.size() :
                       region->cluster ? region->cluster->classes.size() - 1 : region->cases.size();
    return DecoderDispatchReport{cases, region->controls, cases * region->instructions,
                                 region->cluster ? region->cluster->tests.size() : 0};
}

}  // namespace simplexc::codegen
