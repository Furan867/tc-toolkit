#include "demand_guards.hh"

#include <algorithm>
#include <array>
#include <cstddef>
#include <iterator>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string_view>
#include <utility>
#include <variant>

#include "builtins.hh"

namespace simplexc::sema {
namespace {

using K = HKind;
using B = HBinOp;
using Names = std::set<std::string>;

bool integer(const HNode& node) { return node.ty && is_int(*node.ty); }

bool unsigned_width(const HNode& node, int bits) {
    return integer(node) && node.ty->bits == bits && !node.ty->is_signed;
}

bool pure_integer(const HNode& node) {
    if (!integer(node)) return false;
    switch (node.kind) {
        case K::Const:
        case K::Local:
        case K::Unary:
        case K::Cast:
        case K::Cond:
            break;
        case K::Binary:
            if (node.bin_op == B::Div || node.bin_op == B::Rem ||
                node.bin_op == B::StrEq || node.bin_op == B::StrNe) return false;
            break;
        default:
            return false;
    }
    return std::ranges::all_of(node.kids, pure_integer);
}

bool builtin(const HNode& node, HBuiltin id) {
    return node.kind == K::Call && node.callee.kind == HCalleeKind::Builtin &&
           node.callee.index == static_cast<int>(id);
}

struct Bindings {
    Names names;
    // HIR locals have names rather than slot IDs. Exclude names without a unique,
    // non-escaping declaration and a single version within this function.
    Names unstable;
    Names escaped;
    bool asm_present = false;
};

void collect_bindings(const Hir& hir, const HNode& node, Bindings& bindings) {
    const auto invalidate = [&](const HNode& operand) {
        if (operand.kind == K::Local) bindings.unstable.insert(operand.name);
    };
    if (node.kind == K::VarDecl && !bindings.names.insert(node.name).second) {
        bindings.unstable.insert(node.name);
    } else if (node.kind == K::Assign) {
        invalidate(node.kids[0]);
    } else if (node.kind == K::Asm) {
        bindings.asm_present = true;
    } else if (node.kind == K::Call && node.callee.kind == HCalleeKind::Func) {
        const HirFunc& callee = hir.funcs.at(static_cast<std::size_t>(node.callee.index));
        for (const auto& capture : callee.caps) {
            bindings.unstable.insert(capture.name);
            bindings.escaped.insert(capture.name);
        }
        for (std::size_t i = 0; i < callee.params.size() && i < node.kids.size(); ++i) {
            const HNode& arg = node.kids[i];
            if (callee.params[i].by_ref && arg.kind == K::Local) {
                bindings.unstable.insert(arg.name);
                bindings.escaped.insert(arg.name);
            }
        }
    }
    for (const auto& child : node.kids) collect_bindings(hir, child, bindings);
}

using Definitions = std::map<std::string, std::size_t>;

const HNode& strip_identity(const HNode& expression, int bits) {
    const HNode* node = &expression;
    // A same-width unsigned cast only masks an already normalized value.
    while (node->kind == K::Cast &&
           (node->cast_kind == HCastKind::Raw || node->cast_kind == HCastKind::Trunc) &&
           unsigned_width(*node, bits) && unsigned_width(node->kids[0], bits)) {
        node = &node->kids[0];
    }
    return *node;
}

const HNode* operand_root(const HNode& expression, const HNode& block,
                          const Definitions& definitions) {
    const HNode* node = &strip_identity(expression, 32);
    while (unsigned_width(*node, 32) && node->kind == K::Local) {
        const auto found = definitions.find(node->name);
        if (found == definitions.end()) break;
        const auto& statement = block.kids[found->second];
        if (statement.kids.empty()) return nullptr;
        const HNode& init = strip_identity(statement.kids[0], 32);
        if (!unsigned_width(init, 32) || (init.kind != K::Local && init.kind != K::Const)) return node;
        // A copy of an unstable binding is itself a snapshot and gets its own identity.
        if (init.kind == K::Local && !definitions.contains(init.name)) return node;
        node = &init;
    }
    return unsigned_width(*node, 32) && node->kind == K::Const && node->const_id < 0 ? node : nullptr;
}

bool same_operand(const HNode& a, const HNode& b) {
    return a.kind == b.kind && (a.kind == K::Local ? a.name == b.name : a.const_bits == b.const_bits);
}

struct Division {
    std::size_t at;
    const HNode* operation;
    const HNode* lhs;
    const HNode* rhs;
};

// A term is one path of necessary conditions. Empty terms are strict reads.
using Literal = std::pair<std::size_t, bool>;
using Term = std::vector<Literal>;
using Formula = std::vector<Term>;
constexpr std::size_t max_terms = 32;

bool contains_term(const Term& larger, const Term& smaller) {
    return std::ranges::includes(larger, smaller);
}

std::optional<Term> combine(const Term& left, const Term& right) {
    Term common;
    bool complementary = false;
    if (left.size() != right.size()) return std::nullopt;
    for (std::size_t i = 0; i < left.size(); ++i) {
        if (left[i] == right[i]) common.push_back(left[i]);
        else if (complementary || left[i].first != right[i].first) return std::nullopt;
        else complementary = true;
    }
    return common;
}

void add_term(Formula& formula, Term term, bool& too_complex) {
    for (std::size_t i = 0; i < formula.size();) {
        if (contains_term(term, formula[i])) return;
        if (contains_term(formula[i], term)) {
            formula.erase(formula.begin() + i);
        } else if (auto common = combine(formula[i], term)) {
            term = std::move(*common);
            formula.erase(formula.begin() + i);
            i = 0;
        } else {
            ++i;
        }
    }
    if (formula.size() >= max_terms || term.size() >= max_terms) too_complex = true;
    else formula.push_back(std::move(term));
}

struct ReaderDemand {
    std::map<std::string, Formula> propagated;
    std::vector<const HNode*> conditions;
    bool too_complex = false;

    void find_reads(const HNode& node, Term& path, Formula& result) {
        if (too_complex) return;
        if (node.kind == K::Local) {
            const auto found = propagated.find(node.name);
            if (found != propagated.end()) {
                for (const Term& prior : found->second) {
                    Term term = prior;
                    term.insert(term.end(), path.begin(), path.end());
                    std::ranges::sort(term);
                    term.erase(std::unique(term.begin(), term.end()), term.end());
                    if (std::adjacent_find(term.begin(), term.end(), [](Literal a, Literal b) {
                            return a.first == b.first;
                        }) == term.end()) add_term(result, std::move(term), too_complex);
                }
            }
            return;
        }
        if ((node.kind == K::Cond || node.kind == K::If) && pure_integer(node.kids[0])) {
            find_reads(node.kids[0], path, result);
            const std::size_t id = conditions.size();
            conditions.push_back(&node.kids[0]);
            path.emplace_back(id, true);
            find_reads(node.kids[1], path, result);
            if (node.kids.size() == 3) {
                path.back().second = false;
                find_reads(node.kids[2], path, result);
            }
            path.pop_back();
            return;
        }
        for (const auto& child : node.kids) find_reads(child, path, result);
    }
};

bool barrier(const HNode& node) {
    if (node.kind == K::Call && !builtin(node, HBuiltin::Store) && !builtin(node, HBuiltin::Load)) {
        return true;
    }
    if (node.kind == K::Asm || node.kind == K::While || node.kind == K::Switch ||
        node.kind == K::Break || node.kind == K::Return) return true;
    return std::ranges::any_of(node.kids, barrier);
}

bool available(const HNode& expr, const Definitions& definitions, std::size_t at) {
    if (expr.kind == K::Local) {
        const auto found = definitions.find(expr.name);
        return found != definitions.end() && found->second < at;
    }
    return std::ranges::all_of(expr.kids, [&](const HNode& child) {
        return available(child, definitions, at);
    });
}

HNode unary_not(HNode expr) {
    HNode node;
    node.kind = K::Unary;
    node.span = expr.span;
    node.ty = ty_bool();
    node.un_op = HUnOp::Not;
    node.kids.push_back(std::move(expr));
    return node;
}

HNode join(B op, HNode lhs, HNode rhs) {
    HNode node;
    node.kind = K::Binary;
    node.span = lhs.span;
    node.ty = ty_bool();
    node.bin_op = op;
    node.kids = {std::move(lhs), std::move(rhs)};
    return node;
}

HNode emit_guard(const Formula& formula, const std::vector<const HNode*>& conditions) {
    std::optional<HNode> guard;
    for (const Term& term : formula) {
        std::optional<HNode> both;
        for (const auto& [index, positive] : term) {
            HNode atom = *conditions[index];
            if (!positive) atom = unary_not(std::move(atom));
            both = both ? join(B::LogAnd, std::move(*both), std::move(atom)) : std::move(atom);
        }
        guard = guard ? join(B::LogOr, std::move(*guard), std::move(*both)) : std::move(*both);
    }
    return std::move(*guard);
}

void rewrite_pair(HNode& block, const Division& first, const Division& second, HNode guard,
                  Bindings& bindings) {
    HNode branch;
    branch.kind = K::If;
    branch.span = first.operation->span;
    HNode body;
    body.kind = K::Block;
    body.span = branch.span;
    std::vector<HNode> prefix;
    std::array<HNode, 2> replacements;
    const std::array divisions{&first, &second};
    for (std::size_t i = 0; i < divisions.size(); ++i) {
        const Division& division = *divisions[i];
        HNode op = *division.operation;
        op.kids = {*division.lhs, *division.rhs};
        HNode temp;
        temp.kind = K::VarDecl;
        temp.span = op.span;
        temp.ty = op.ty;
        temp.name = "__division_demand_" + std::to_string(bindings.names.size());
        while (!bindings.names.insert(temp.name).second) temp.name += '_';
        HNode zero;
        zero.span = op.span;
        zero.ty = op.ty;
        temp.kids.push_back(std::move(zero));
        HNode local;
        local.kind = K::Local;
        local.span = op.span;
        local.ty = op.ty;
        local.name = temp.name;
        HNode assign;
        assign.kind = K::Assign;
        assign.span = op.span;
        assign.kids = {local, std::move(op)};
        prefix.push_back(std::move(temp));
        body.kids.push_back(std::move(assign));
        replacements[i] = std::move(local);
    }
    for (std::size_t i = 0; i < divisions.size(); ++i) {
        block.kids[divisions[i]->at].kids[0] = std::move(replacements[i]);
    }
    branch.kids = {std::move(guard), std::move(body)};
    prefix.push_back(std::move(branch));
    block.kids.insert(block.kids.begin() + first.at,
                      std::make_move_iterator(prefix.begin()), std::make_move_iterator(prefix.end()));
}

struct GuardProof {
    Formula demand;
    std::vector<const HNode*> conditions;
};

using GuardDecision = std::variant<GuardProof, std::string_view>;

GuardDecision prove_guard(const HNode& block, std::span<const std::size_t> roots,
                          const Definitions& definitions) {
    ReaderDemand reads;
    Formula demand;
    Term path;
    const std::size_t first = roots.front();
    std::size_t last_read = roots.back();
    for (std::size_t i = first; i < block.kids.size(); ++i) {
        const HNode& statement = block.kids[i];
        if (std::ranges::find(roots, i) != roots.end()) {
            reads.propagated[statement.name] = Formula{Term{}};
            continue;
        }
        Formula found;
        reads.find_reads(statement, path, found);
        if (reads.too_complex) return "reader demand exceeds limit";
        if (found.empty()) continue;
        last_read = std::max(last_read, i);
        if (statement.kind == K::VarDecl && definitions.contains(statement.name) &&
            pure_integer(statement.kids[0])) {
            reads.propagated[statement.name] = std::move(found);
        } else {
            for (Term& term : found) add_term(demand, std::move(term), reads.too_complex);
            if (reads.too_complex) return "reader demand exceeds limit";
            if (demand.size() == 1 && demand[0].empty()) return "unconditional reader";
        }
    }
    if (demand.empty()) return "no observable reader";
    for (std::size_t i = first; i <= last_read; ++i) {
        if (barrier(block.kids[i])) return "unknown effect or control in reader region";
    }
    for (const Term& term : demand) {
        for (const Literal& atom : term) {
            if (!available(*reads.conditions[atom.first], definitions, first)) {
                return "guard lacks a stable reaching version";
            }
        }
    }
    return GuardProof{std::move(demand), std::move(reads.conditions)};
}

void plan_divisions(HNode& node, Bindings& bindings, std::vector<std::string>& report) {

    Definitions definitions;
    std::vector<Division> divisions;
    for (std::size_t i = 0; i < node.kids.size(); ++i) {
        const HNode& st = node.kids[i];
        if (st.kind != K::VarDecl || bindings.unstable.contains(st.name)) continue;
        if (unsigned_width(st, 32) && !st.kids.empty()) {
            const HNode& expr = strip_identity(st.kids[0], 32);
            const bool division = expr.kind == K::Binary && (expr.bin_op == B::Div || expr.bin_op == B::Rem);
            if (division && unsigned_width(expr, 32)) {
                const HNode* lhs = operand_root(expr.kids[0], node, definitions);
                const HNode* rhs = operand_root(expr.kids[1], node, definitions);
                if (lhs && rhs) divisions.push_back({i, &expr, lhs, rhs});
            }
        }
        definitions.emplace(st.name, i);
    }
    for (std::size_t i = 0; i < divisions.size(); ++i) {
        const auto& first = divisions[i];
        for (std::size_t j = i + 1; j < divisions.size(); ++j) {
            const auto& second = divisions[j];
            if (first.operation->bin_op == second.operation->bin_op ||
                !same_operand(*first.lhs, *second.lhs) || !same_operand(*first.rhs, *second.rhs)) continue;
            const std::string location = std::to_string(first.operation->span.line) + "/" +
                                         std::to_string(second.operation->span.line);
            auto decision = prove_guard(node, std::array{first.at, second.at}, definitions);
            if (const auto* proof = std::get_if<GuardProof>(&decision)) {
                rewrite_pair(node, first, second, emit_guard(proof->demand, proof->conditions),
                             bindings);
                report.push_back(location + " gated shared U32 division");
                return;
            }
            report.push_back(location + " rejected: " + std::string(std::get<std::string_view>(decision)));
        }
    }
}

bool u64_product(const HNode& expr) {
    return unsigned_width(expr, 64) && expr.kind == K::Binary && expr.bin_op == B::Mul;
}

bool product_operand(const HNode& expr) {
    if (!integer(expr)) return false;
    if (expr.kind == K::Local) return true;
    if (expr.kind == K::Cast) return product_operand(expr.kids[0]);
    if (!u64_product(expr)) return false;
    return std::ranges::all_of(expr.kids, product_operand);
}

bool reads_names(const HNode& node, const Names& names) {
    if (node.kind == K::Local) return names.contains(node.name);
    return std::ranges::any_of(node.kids, [&](const HNode& child) {
        return reads_names(child, names);
    });
}

bool local_assignment(const HNode& node, const Definitions& locals,
                      const Names& escaped, std::size_t before) {
    if (node.kind != K::Assign || node.kids[0].kind != K::Local ||
        !pure_integer(node.kids[1])) return false;
    const auto& name = node.kids[0].name;
    const auto found = locals.find(name);
    return found != locals.end() && found->second < before && !escaped.contains(name);
}

bool place_product_at_join(HNode& block, std::size_t root, const Definitions& definitions,
                           const Definitions& locals, const Bindings& bindings) {
    Names delayed{block.kids[root].name};
    std::vector<std::size_t> slice{root};
    std::size_t join_at = block.kids.size();
    for (std::size_t i = root + 1; i < block.kids.size(); ++i) {
        const HNode& st = block.kids[i];
        if (!reads_names(st, delayed)) continue;
        // A later reader would lose the delayed binding when the join exits.
        if (join_at != block.kids.size()) return false;
        if (st.kind == K::VarDecl && definitions.contains(st.name) &&
            pure_integer(st.kids[0]) && available(st.kids[0], definitions, i)) {
            delayed.insert(st.name);
            slice.push_back(i);
        } else if (st.kind == K::If && st.kids.size() == 2 && pure_integer(st.kids[0]) &&
                   !reads_names(st.kids[0], delayed) && st.kids[1].kind == K::Block) {
            join_at = i;
        } else {
            return false;
        }
    }
    if (join_at == block.kids.size() || slice.size() < 2) return false;
    HNode& join = block.kids[join_at];
    const HNode& tail = block.kids[slice.back()];
    const HNode& select = tail.kids[0];
    if (select.kind != K::Cond || reads_names(select.kids[0], delayed)) return false;
    const bool selected_true = reads_names(select.kids[1], delayed);
    if (selected_true == reads_names(select.kids[2], delayed)) return false;
    delayed.erase(tail.name);
    const HNode& effects = join.kids[1];
    if (!std::ranges::all_of(effects.kids, [&](const HNode& st) {
            return local_assignment(st, locals, bindings.escaped, join_at) &&
                   !reads_names(st, delayed);
        })) return false;

    // Put the selection at the local assignments. Guarding a temporary alone
    // lets LLVM speculate a cheap multiply and replace its guard with a cmov.
    HNode inner;
    inner.kind = K::If;
    inner.span = select.span;
    inner.kids.push_back(select.kids[0]);
    for (std::size_t arm = 1; arm <= 2; ++arm) {
        HNode body;
        body.kind = K::Block;
        body.span = effects.span;
        if ((arm == 1) == selected_true) {
            for (const std::size_t at : std::span(slice).first(slice.size() - 1)) {
                body.kids.push_back(block.kids[at]);
            }
        }
        HNode chosen = tail;
        chosen.kids[0] = select.kids[arm];
        body.kids.push_back(std::move(chosen));
        body.kids.insert(body.kids.end(), effects.kids.begin(), effects.kids.end());
        inner.kids.push_back(std::move(body));
    }
    join.kids[1].kids = {std::move(inner)};
    for (const std::size_t at : slice | std::views::reverse) {
        block.kids.erase(block.kids.begin() + at);
    }
    return true;
}

void plan_multiplications(HNode& block, Bindings& bindings, std::vector<std::string>& report) {
    Definitions definitions;
    Definitions locals;
    for (std::size_t i = 0; i < block.kids.size(); ++i) {
        const HNode& st = block.kids[i];
        if (st.kind != K::VarDecl) continue;
        locals.emplace(st.name, i);
        if (!bindings.unstable.contains(st.name)) definitions.emplace(st.name, i);
    }
    for (std::size_t i = 0; i < block.kids.size(); ++i) {
        const HNode& st = block.kids[i];
        if (st.kind != K::VarDecl || !definitions.contains(st.name) ||
            !unsigned_width(st, 64) || st.kids.empty()) continue;
        const HNode& init = st.kids[0];
        const HNode& expr = strip_identity(init, 64);
        if (!u64_product(expr) || !product_operand(expr)) continue;
        const auto location = std::to_string(expr.span.line);
        if (!available(expr, definitions, i)) {
            report.push_back(location + " rejected: operand lacks a stable reaching version");
            continue;
        }
        auto decision = prove_guard(block, std::array{i}, definitions);
        if (auto* reason = std::get_if<std::string_view>(&decision)) {
            report.push_back(location + " rejected: " + std::string(*reason));
        } else if (place_product_at_join(block, i, definitions, locals, bindings)) {
            report.push_back(location + " gated U64 multiply");
            return;
        } else {
            report.push_back(location + " rejected: no exclusive local assignment join");
        }
    }
}

using BlockPlanner = void (*)(HNode&, Bindings&, std::vector<std::string>&);

void visit_blocks(HNode& node, Bindings& bindings, std::vector<std::string>& report,
                  BlockPlanner plan) {
    for (auto& child : node.kids) visit_blocks(child, bindings, report, plan);
    if (node.kind == K::Block) plan(node, bindings, report);
}

std::vector<std::string> gate_demand(Hir& hir, BlockPlanner plan) {
    std::vector<std::string> report;
    const auto visit = [&](HNode& body, Bindings bindings) {
        collect_bindings(hir, body, bindings);
        if (!bindings.asm_present) visit_blocks(body, bindings, report, plan);
    };
    visit(hir.main.body, {});
    for (auto& function : hir.funcs) {
        Bindings bindings;
        for (const auto& p : function.params) {
            bindings.names.insert(p.name);
            if (p.by_ref) {
                bindings.unstable.insert(p.name);
                bindings.escaped.insert(p.name);
            }
        }
        for (const auto& capture : function.caps) {
            bindings.names.insert(capture.name);
            bindings.unstable.insert(capture.name);
        }
        visit(function.body, std::move(bindings));
    }
    return report;
}

}  // namespace

std::vector<std::string> gate_shared_division(Hir& hir) {
    return gate_demand(hir, plan_divisions);
}

std::vector<std::string> gate_multiplication(Hir& hir) {
    return gate_demand(hir, plan_multiplications);
}

}  // namespace simplexc::sema
