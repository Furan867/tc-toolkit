#include "bit_broadcast.hh"

#include <cstdint>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace simplexc::sema {
namespace {

int unsigned_width(const HNode& node) {
    const TyRef& ty = node.ty;
    if (!ty || ty->kind != TyKind::Int || ty->is_signed || ty->is_bool ||
        ty->bits < 1 || ty->bits > 64) {
        return 0;
    }
    return ty->bits;
}

const HNode& strip_identity_casts(const HNode& node) {
    const HNode* value = &node;
    while (value->kind == HKind::Cast && value->kids.size() == 1 &&
           (value->cast_kind == HCastKind::Raw || value->cast_kind == HCastKind::Trunc) &&
           unsigned_width(*value) != 0 && unsigned_width(*value) == unsigned_width(value->kids[0])) {
        value = &value->kids[0];
    }
    return *value;
}

bool binary(const HNode& node, HBinOp op) {
    return node.kind == HKind::Binary && node.bin_op == op && node.kids.size() == 2;
}

struct LocalRead {
    const HNode* local = nullptr;
    const HNode* definition = nullptr;
};

struct Definition {
    const HNode* declaration;
    LocalRead broadcast_bit;
};

using Definitions = std::unordered_map<std::string_view, Definition>;

const HNode* reaching_definition(const Definitions& definitions, const HNode& local) {
    const auto found = definitions.find(local.name);
    // An untracked name denotes the value on entry to this straight-line region.
    return found == definitions.end() ? nullptr : found->second.declaration;
}

struct Replication {
    LocalRead source;
    std::uint64_t occupied = 0;
};

bool collect_lanes(const HNode& expr, int width, const Definitions& definitions,
                   Replication& replication) {
    const HNode& node = strip_identity_casts(expr);
    if (unsigned_width(node) != width) return false;
    if (binary(node, HBinOp::BitOr)) {
        return collect_lanes(node.kids[0], width, definitions, replication) &&
               collect_lanes(node.kids[1], width, definitions, replication);
    }

    const HNode* lane = &node;
    std::uint64_t position = 0;
    if (binary(node, HBinOp::Shl)) {
        const HNode& amount = strip_identity_casts(node.kids[1]);
        if (amount.kind != HKind::Const || unsigned_width(amount) != width) return false;
        position = amount.const_bits;
        lane = &strip_identity_casts(node.kids[0]);
    }
    const HNode* mask = nullptr;
    if (unsigned_width(*lane) == width && binary(*lane, HBinOp::BitAnd)) {
        mask = &strip_identity_casts(lane->kids[1]);
        lane = &strip_identity_casts(lane->kids[0]);
    }
    if (unsigned_width(*lane) != width || lane->kind != HKind::Cast ||
        lane->cast_kind != HCastKind::Zext || lane->kids.size() != 1) {
        return false;
    }
    const HNode& local = strip_identity_casts(lane->kids[0]);
    const int lane_width = unsigned_width(local);
    if (local.kind != HKind::Local || lane_width == 0 || lane_width >= width ||
        position > static_cast<std::uint64_t>(width - lane_width) || position % lane_width != 0) {
        return false;
    }
    const std::uint64_t lane_mask = mask_of(lane_width);
    if (mask && (mask->kind != HKind::Const || unsigned_width(*mask) != width ||
                 mask->const_bits != lane_mask)) {
        return false;
    }
    const HNode* definition = reaching_definition(definitions, local);
    const HNode* first = replication.source.local;
    if (first && (first->name != local.name || unsigned_width(*first) != lane_width ||
                  replication.source.definition != definition)) {
        return false;
    }
    const std::uint64_t positions = lane_mask << position;
    if ((replication.occupied & positions) != 0) return false;
    replication.occupied |= positions;
    replication.source = {&local, definition};
    return true;
}

bool pure_initializer(const HNode& node) {
    switch (node.kind) {
        case HKind::Const:
        case HKind::Local:
        case HKind::Global:
        case HKind::Capture:
            return true;
        case HKind::Unary:
        case HKind::Binary:
        case HKind::Cast:
        case HKind::Cond:
            for (const HNode& kid : node.kids) {
                if (!pure_initializer(kid)) return false;
            }
            return true;
        default:
            return false;
    }
}

HNode negated_bit(const HNode& source, const TyRef& ty, const Span& span) {
    HNode local = source;
    local.span = span;
    HNode wide;
    wide.kind = HKind::Cast;
    wide.cast_kind = HCastKind::Zext;
    wide.ty = ty;
    wide.span = span;
    wide.kids.push_back(std::move(local));
    HNode neg;
    neg.kind = HKind::Unary;
    neg.un_op = HUnOp::Neg;
    neg.ty = ty;
    neg.span = span;
    neg.kids.push_back(std::move(wide));
    return neg;
}

void fold_blocks(HNode& node, std::vector<Span>& folded) {
    if (node.kind != HKind::Block) {
        if (!is_expr(node.kind)) {
            for (HNode& kid : node.kids) fold_blocks(kid, folded);
        }
        return;
    }

    Definitions definitions;
    for (HNode& statement : node.kids) {
        if (statement.kind != HKind::VarDecl || statement.kids.size() != 1) {
            // Calls, writes and control flow may change a value read by an earlier initializer.
            definitions.clear();
            fold_blocks(statement, folded);
            continue;
        }

        HNode& init = statement.kids[0];
        const int width = unsigned_width(statement);
        Replication replication;
        LocalRead bit;
        if (width > 1 && collect_lanes(init, width, definitions, replication) &&
            replication.occupied == mask_of(width)) {
            const LocalRead source = replication.source;
            if (unsigned_width(*source.local) == 1) {
                bit = source;
            } else if (source.definition) {
                const Definition& intermediate = definitions.at(source.local->name);
                const LocalRead original = intermediate.broadcast_bit;
                if (original.local && unsigned_width(*intermediate.declaration) == unsigned_width(*source.local) &&
                    reaching_definition(definitions, *original.local) == original.definition) {
                    // Only the consumer is replaced. The intermediate may have other readers.
                    init = negated_bit(*original.local, statement.ty, init.span);
                    folded.push_back(statement.span);
                }
            }
        } else if (!pure_initializer(init)) {
            definitions.clear();
        }
        // The new name is visible only after its initializer, including when it shadows a source.
        definitions.insert_or_assign(statement.name, Definition{&statement, bit});
    }
}

}  // namespace

std::vector<Span> fold_bit_broadcasts(Hir& hir) {
    std::vector<Span> folded;
    fold_blocks(hir.main.body, folded);
    for (HirFunc& fn : hir.funcs) fold_blocks(fn.body, folded);
    return folded;
}

}  // namespace simplexc::sema
