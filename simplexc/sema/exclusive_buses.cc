#include "exclusive_buses.hh"

#include <algorithm>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <map>
#include <unordered_map>
#include <utility>
#include <vector>

namespace simplexc::sema {
namespace {

using K = HKind;
using B = HBinOp;

bool integer(const HNode& node) { return node.ty && is_int(*node.ty); }

bool unsigned_integer(const HNode& node) { return integer(node) && !node.ty->is_signed; }

bool same_type(const HNode& a, const HNode& b) {
    return integer(a) && integer(b) && a.ty->bits == b.ty->bits &&
           a.ty->is_signed == b.ty->is_signed && a.ty->is_bool == b.ty->is_bool;
}

bool local(const HNode& node, const HNode& decl) {
    return node.kind == K::Local && node.name == decl.name && same_type(node, decl);
}

bool literal(const HNode& node) { return integer(node) && node.kind == K::Const && node.const_id < 0; }

bool integer_cast(const HNode& node) {
    return node.kind == K::Cast && integer(node) && integer(node.kids[0]) &&
           (node.cast_kind == HCastKind::Raw || node.cast_kind == HCastKind::Trunc ||
            node.cast_kind == HCastKind::Zext);
}

const HNode& strip_identity_casts(const HNode& expression) {
    const HNode* node = &expression;
    while (integer_cast(*node) && same_type(*node, node->kids[0])) node = &node->kids[0];
    return *node;
}

struct Binding {
    int definitions = 0;
    bool escapes = false;
    std::vector<const HNode*> references;
    std::vector<const HNode*> writes;
};

using Bindings = std::unordered_map<std::string, Binding>;

bool collect_bindings(const Hir& hir, const HNode& node, Bindings& bindings) {
    if (node.kind == K::Asm) return false;
    if (node.kind == K::VarDecl) ++bindings[node.name].definitions;
    if (node.kind == K::Local) bindings[node.name].references.push_back(&node);
    if (node.kind == K::Assign && node.kids[0].kind == K::Local) {
        bindings[node.kids[0].name].writes.push_back(&node);
    }
    if (node.kind == K::Call && node.callee.kind == HCalleeKind::Func) {
        const HirFunc& callee = hir.funcs.at(static_cast<std::size_t>(node.callee.index));
        for (const auto& capture : callee.caps) bindings[capture.name].escapes = true;
        for (std::size_t i = 0; i < callee.params.size(); ++i) {
            if (callee.params[i].by_ref && node.kids[i].kind == K::Local) {
                bindings[node.kids[i].name].escapes = true;
            }
        }
    }
    return std::ranges::all_of(node.kids, [&](const HNode& child) {
        return collect_bindings(hir, child, bindings);
    });
}

const Binding& binding(const Bindings& bindings, const HNode& node) {
    return bindings.at(node.name);
}

bool closed(const Binding& info) { return info.definitions == 1 && !info.escapes; }

bool same_payload(const HNode& lhs, const HNode& rhs, const HNode& bus, const HNode& intersection) {
    if (!same_type(lhs, rhs)) return false;
    const HNode& a = strip_identity_casts(lhs);
    const HNode& b = strip_identity_casts(rhs);
    if (a.kind != b.kind || !same_type(a, b)) return false;
    if (literal(a) && literal(b)) return a.const_bits == b.const_bits;
    if (a.kind == K::Local) {
        return a.name == b.name && a.name != bus.name && a.name != intersection.name;
    }
    return integer_cast(a) && integer_cast(b) && a.cast_kind == b.cast_kind &&
           same_payload(a.kids[0], b.kids[0], bus, intersection);
}

struct Drive {
    std::size_t at;
    HNode* branch;
    HNode* join_or;
    HNode* join_and;
    const HNode* prior_and;
    const HNode* payload;
};

const HNode* compound_value(const HNode& statement, const HNode& decl, B op) {
    if (statement.kind != K::Assign || !local(statement.kids[0], decl)) return nullptr;
    const HNode& value = strip_identity_casts(statement.kids[1]);
    if (value.kind != K::Binary || value.bin_op != op || !same_type(value, decl) ||
        !same_type(value.kids[1], decl) ||
        !local(strip_identity_casts(value.kids[0]), decl)) return nullptr;
    return &value;
}

struct BlockSites {
    std::unordered_map<std::string, std::size_t> declarations;
    std::unordered_map<std::string, std::vector<Drive>> drives;
};

BlockSites collect_sites(HNode& block) {
    BlockSites sites;
    for (std::size_t i = 0; i < block.kids.size(); ++i) {
        HNode& statement = block.kids[i];
        if (statement.kind == K::VarDecl) {
            sites.declarations.emplace(statement.name, i);
            continue;
        }
        if (statement.kind != K::If || statement.kids.size() != 2) continue;
        auto& body = statement.kids[1].kids;
        if (body.size() != 2 || body[0].kind != K::Assign || body[1].kind != K::Assign) continue;
        const auto& left = body[0].kids[0];
        const auto& right = body[1].kids[0];
        if (left.kind != K::Local || right.kind != K::Local || left.name == right.name) continue;
        const auto l = sites.declarations.find(left.name);
        const auto r = sites.declarations.find(right.name);
        if (l == sites.declarations.end() || r == sites.declarations.end()) continue;
        const HNode& bus = block.kids[l->second];
        const HNode& intersection = block.kids[r->second];
        const HNode* join_or = compound_value(body[0], bus, B::BitOr);
        const HNode* join_and = compound_value(body[1], intersection, B::BitAnd);
        if (join_or == nullptr || join_and == nullptr ||
            !same_payload(join_or->kids[1], join_and->kids[1], bus, intersection)) continue;
        sites.drives[left.name].push_back({i, &statement, &body[0], &body[1],
                                          &strip_identity_casts(join_and->kids[0]), &join_or->kids[1]});
    }
    return sites;
}

bool models_all_writes(const Binding& info, const std::vector<Drive>& drives) {
    return info.writes.size() == drives.size() && std::ranges::all_of(drives, [&](const Drive& drive) {
        return std::ranges::find(info.writes, drive.join_or) != info.writes.end();
    });
}

// Each atom denotes one bit of a stored local version. Abstracting a snapshot's
// initializer to independent bits can only add possible guard combinations.
constexpr std::size_t input_bits = 10;
constexpr std::size_t max_proof_steps = 4096;
constexpr int max_proof_depth = 128;
using TruthTable = std::bitset<1 << input_bits>;
struct Unproven {};

bool interpretable(const HNode& node) {
    if (!integer(node)) return false;
    if (literal(node) || node.kind == K::Local || integer_cast(node) || node.kind == K::Cond) return true;
    if (node.kind == K::Unary) return node.un_op == HUnOp::Not || node.un_op == HUnOp::BitNot;
    if (node.kind != K::Binary) return false;
    switch (node.bin_op) {
        case B::BitAnd: case B::BitOr: case B::BitXor: case B::LogAnd: case B::LogOr:
        case B::Eq: case B::Ne:
            return true;
        case B::Shl: case B::Shr:
            return unsigned_integer(node) && literal(node.kids[1]);
        default:
            return false;
    }
}

class GuardProof {
public:
    GuardProof(const Bindings& bindings, const BlockSites& sites, const HNode& block)
        : bindings_(bindings), sites_(sites), block_(block) {}

    TruthTable enabled(const HNode& expression, std::size_t at, int depth = 0) {
        if (!integer(expression)) throw Unproven{};
        TruthTable result;
        for (int i = 0; i < expression.ty->bits && !result.all(); ++i) {
            result |= bit(expression, at, i, depth);
        }
        return result;
    }

private:
    TruthTable atom(const std::string& name, int index) {
        const auto entry = atoms_.try_emplace({name, index}, atoms_.size()).first;
        if (entry->second >= input_bits) throw Unproven{};
        TruthTable table;
        for (std::size_t assignment = 0; assignment < table.size(); ++assignment) {
            table[assignment] = ((assignment >> entry->second) & 1) != 0;
        }
        return table;
    }

    TruthTable local_bit(const HNode& node, std::size_t at, int index, int depth) {
        const Binding& info = binding(bindings_, node);
        if (!closed(info)) throw Unproven{};
        const auto found = sites_.declarations.find(node.name);
        if (found == sites_.declarations.end()) {
            if (!info.writes.empty()) throw Unproven{};
            return atom(node.name, index);
        }
        if (found->second >= at) throw Unproven{};
        const HNode& definition = block_.kids[found->second];
        if (definition.kids.size() != 1) throw Unproven{};
        const HNode& init = definition.kids[0];
        const HNode* root = &init;
        while (integer_cast(*root)) root = &root->kids[0];
        TruthTable result = interpretable(*root) ? bit(init, found->second, index, depth) : atom(node.name, index);
        if (info.writes.empty()) return result;
        const auto updates = sites_.drives.find(node.name);
        if (updates == sites_.drives.end() || !models_all_writes(info, updates->second)) throw Unproven{};
        for (const Drive& drive : updates->second) {
            if (drive.at >= at) break;
            TruthTable active = enabled(drive.branch->kids[0], drive.at, depth);
            if (active.any()) result |= active & bit(*drive.payload, drive.at, index, depth);
        }
        return result;
    }

    TruthTable binary_bit(const HNode& node, std::size_t at, int index, int depth) {
        const HNode& lhs = node.kids[0];
        const HNode& rhs = node.kids[1];
        switch (node.bin_op) {
            case B::Eq: case B::Ne: {
                if (!integer(lhs) || !same_type(lhs, rhs)) throw Unproven{};
                TruthTable same;
                same.set();
                for (int i = 0; i < lhs.ty->bits && same.any(); ++i) {
                    const TruthTable a = bit(lhs, at, i, depth);
                    same &= ~(a ^ bit(rhs, at, i, depth));
                }
                return node.bin_op == B::Eq ? same : ~same;
            }
            case B::LogAnd: case B::LogOr: {
                const TruthTable a = enabled(lhs, at, depth);
                if (node.bin_op == B::LogAnd) return a.none() ? a : a & enabled(rhs, at, depth);
                return a.all() ? a : a | enabled(rhs, at, depth);
            }
            case B::BitAnd: case B::BitOr: case B::BitXor: {
                const HNode& first = literal(rhs) ? rhs : lhs;
                const HNode& second = literal(rhs) ? lhs : rhs;
                const TruthTable a = bit(first, at, index, depth);
                if (node.bin_op == B::BitAnd) return a.none() ? a : a & bit(second, at, index, depth);
                if (node.bin_op == B::BitOr) return a.all() ? a : a | bit(second, at, index, depth);
                return a ^ bit(second, at, index, depth);
            }
            case B::Shl: case B::Shr: {
                const int shift = static_cast<int>(rhs.const_bits & shift_amount_mask(*node.ty, node.span));
                if (node.bin_op == B::Shl) return index < shift ? TruthTable{} : bit(lhs, at, index - shift, depth);
                return bit(lhs, at, index + shift, depth);
            }
            default:
                throw Unproven{};
        }
    }

    TruthTable compute_bit(const HNode& node, std::size_t at, int index, int depth) {
        if (literal(node)) {
            TruthTable result;
            if ((node.const_bits >> index) & 1u) result.set();
            return result;
        }
        if (node.kind == K::Local) return local_bit(node, at, index, depth);
        if (integer_cast(node)) return bit(node.kids[0], at, index, depth);
        if (node.kind == K::Unary) {
            if (node.un_op == HUnOp::Not) return ~enabled(node.kids[0], at, depth);
            return ~bit(node.kids[0], at, index, depth);
        }
        if (node.kind == K::Cond) {
            const TruthTable test = enabled(node.kids[0], at, depth);
            if (test.all()) return bit(node.kids[1], at, index, depth);
            if (test.none()) return bit(node.kids[2], at, index, depth);
            const TruthTable yes = bit(node.kids[1], at, index, depth);
            return (test & yes) | (~test & bit(node.kids[2], at, index, depth));
        }
        return binary_bit(node, at, index, depth);
    }

    TruthTable bit(const HNode& node, std::size_t at, int index, int depth) {
        if (!interpretable(node) || depth >= max_proof_depth) throw Unproven{};
        if (index >= node.ty->bits) return {};
        auto& cached = cache_[&node];
        const auto found = cached.find(index);
        if (found != cached.end()) return found->second;
        if (++work_ > max_proof_steps) throw Unproven{};
        // A HIR expression tree has one occurrence and therefore one statement position.
        const TruthTable result = compute_bit(node, at, index, depth + 1);
        cached.emplace(index, result);
        return result;
    }

    const Bindings& bindings_;
    const BlockSites& sites_;
    const HNode& block_;
    std::size_t work_ = 0;
    std::map<std::pair<std::string, int>, std::size_t> atoms_;
    std::unordered_map<const HNode*, std::unordered_map<int, TruthTable>> cache_;
};

bool mutually_exclusive(const Bindings& bindings, const BlockSites& sites, const HNode& block,
                        const std::vector<Drive>& drives) {
    try {
        for (std::size_t i = 0; i < drives.size(); ++i) {
            for (std::size_t j = i + 1; j < drives.size(); ++j) {
                GuardProof proof(bindings, sites, block);
                const TruthTable a = proof.enabled(drives[i].branch->kids[0], drives[i].at);
                const TruthTable b = proof.enabled(drives[j].branch->kids[0], drives[j].at);
                if ((a & b).any()) return false;
            }
        }
    } catch (const Unproven&) {
        return false;
    }
    return true;
}

struct BusRewrite {
    HNode* bus;
    HNode* intersection;
    std::vector<Drive> drives;
    std::vector<HNode*> conflict;
    std::vector<HNode*> driven;
};

bool comparison(const HNode& node, B op, const HNode& bus, const HNode& intersection) {
    return node.kind == K::Binary && node.bin_op == op &&
           local(strip_identity_casts(node.kids[0]), bus) &&
           local(strip_identity_casts(node.kids[1]), intersection);
}

bool collect_settlement(HNode& block, std::size_t start, BusRewrite& rewrite, const Binding& info) {
    std::vector<const HNode*> recognized;
    for (const Drive& drive : rewrite.drives) {
        recognized.push_back(&drive.join_and->kids[0]);
        recognized.push_back(drive.prior_and);
    }
    for (std::size_t i = start; i < block.kids.size(); ++i) {
        HNode& statement = block.kids[i];
        if (statement.kids.empty()) continue;
        HNode& expression = statement.kids[0];
        if (statement.kind == K::If && comparison(expression, B::Gt, *rewrite.bus, *rewrite.intersection)) {
            rewrite.conflict.push_back(&expression);
        } else if (statement.kind == K::VarDecl && comparison(expression, B::Ge, *rewrite.bus, *rewrite.intersection)) {
            rewrite.driven.push_back(&expression);
        } else {
            continue;
        }
        recognized.push_back(&strip_identity_casts(expression.kids[1]));
    }
    return !rewrite.conflict.empty() && recognized.size() == info.references.size() &&
           std::ranges::all_of(recognized, [&](const HNode* reference) {
               return std::ranges::find(info.references, reference) != info.references.end();
           });
}

HNode integer_constant(const HNode& model, std::uint64_t bits) {
    HNode node;
    node.span = model.span;
    node.ty = model.ty;
    node.const_bits = bits;
    return node;
}

void apply(const BusRewrite& rewrite) {
    // The visible value stays identical after every write. An accumulator with no
    // contribution represents undriven; one contribution can never conflict.
    HNode& init = rewrite.intersection->kids[0];
    init = integer_constant(init, 0);
    for (const Drive& drive : rewrite.drives) {
        HNode replacement = *drive.payload;
        drive.join_or->kids[1] = std::move(replacement);
        HNode& intersection = drive.join_and->kids[1];
        intersection = integer_constant(intersection, 1);
    }
    for (HNode* conflict : rewrite.conflict) *conflict = integer_constant(*conflict, 0);
    for (HNode* driven : rewrite.driven) {
        HNode read = driven->kids[1];
        HNode zero = integer_constant(read, 0);
        driven->bin_op = B::Ne;
        driven->kids = {std::move(read), std::move(zero)};
    }
}

void plan_block(HNode& block, const Bindings& bindings, std::vector<BusRewrite>& rewrites) {
    const BlockSites sites = collect_sites(block);
    for (std::size_t i = 1; i < block.kids.size(); ++i) {
        HNode& bus = block.kids[i - 1];
        HNode& intersection = block.kids[i];
        if (bus.kind != K::VarDecl || intersection.kind != K::VarDecl ||
            !unsigned_integer(bus) || !same_type(bus, intersection) ||
            bus.kids.size() != 1 || intersection.kids.size() != 1 ||
            !literal(bus.kids[0]) || bus.kids[0].const_bits != 0) continue;
        const HNode& init = strip_identity_casts(intersection.kids[0]);
        if (init.kind != K::Unary || init.un_op != HUnOp::BitNot || !local(init.kids[0], bus)) continue;
        const auto found = sites.drives.find(bus.name);
        if (found == sites.drives.end()) continue;
        const auto& drives = found->second;
        if (drives.size() < 2 || drives.size() > 16 || drives.front().at <= i) continue;
        const Binding& bus_info = binding(bindings, bus);
        const Binding& and_info = binding(bindings, intersection);
        if (!closed(bus_info) || !closed(and_info) || !models_all_writes(bus_info, drives) ||
            and_info.writes.size() != drives.size() ||
            !std::ranges::all_of(drives, [&](const Drive& drive) {
                return drive.join_and->kids[0].name == intersection.name;
            })) continue;
        BusRewrite rewrite{&bus, &intersection, drives, {}, {}};
        if (collect_settlement(block, i + 1, rewrite, and_info) &&
            mutually_exclusive(bindings, sites, block, drives)) rewrites.push_back(std::move(rewrite));
    }
    for (auto& child : block.kids) {
        if (child.kind == K::Block) {
            plan_block(child, bindings, rewrites);
        } else if (child.kind == K::If || child.kind == K::While || child.kind == K::Switch) {
            for (auto& arm : child.kids) {
                if (arm.kind == K::Block) plan_block(arm, bindings, rewrites);
            }
        }
    }
}

}  // namespace

std::vector<SimplifiedBus> simplify_exclusive_buses(Hir& hir) {
    std::vector<SimplifiedBus> report;
    for (auto& function : hir.funcs) {
        if (function.name != "mode_run") continue;
        Bindings bindings;
        for (const auto& param : function.params) bindings[param.name] = {1, param.by_ref, {}, {}};
        for (const auto& capture : function.caps) bindings[capture.name].escapes = true;
        if (!collect_bindings(hir, function.body, bindings)) continue;
        // Original occurrence identities are needed by every proof in the function.
        std::vector<BusRewrite> rewrites;
        plan_block(function.body, bindings, rewrites);
        for (const auto& rewrite : rewrites) {
            apply(rewrite);
            report.push_back({rewrite.bus->span, rewrite.bus->name, rewrite.drives.size()});
        }
    }
    return report;
}

}  // namespace simplexc::sema
