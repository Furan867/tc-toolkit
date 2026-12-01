#include "bit_broadcast.hh"
#include "hir_dump.hh"

#include <cstdint>
#include <initializer_list>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>

namespace {
using namespace simplexc::sema;

HNode node(HKind kind, TyRef type = {}) {
    HNode result;
    result.kind = kind;
    result.span = Span{1};
    result.ty = std::move(type);
    return result;
}

HNode constant(const TyRef& type, std::uint64_t value) {
    HNode result = node(HKind::Const, type);
    result.const_bits = value;
    return result;
}

HNode local(const char* name, const TyRef& type) {
    HNode result = node(HKind::Local, type);
    result.name = name;
    return result;
}

HNode decl(const char* name, HNode init) {
    HNode result = node(HKind::VarDecl, init.ty);
    result.name = name;
    result.kids.push_back(std::move(init));
    return result;
}

HNode binary(HBinOp op, HNode lhs, HNode rhs) {
    HNode result = node(HKind::Binary, lhs.ty);
    result.bin_op = op;
    result.kids.push_back(std::move(lhs));
    result.kids.push_back(std::move(rhs));
    return result;
}

HNode cast(HCastKind kind, const TyRef& type, HNode input) {
    HNode result = node(HKind::Cast, type);
    result.cast_kind = kind;
    result.kids.push_back(std::move(input));
    return result;
}

HNode lane(const HNode& source, const TyRef& type, int position, bool mask = false) {
    HNode wide = cast(HCastKind::Zext, type, cast(HCastKind::Trunc, source.ty, source));
    if (mask) {
        wide = binary(HBinOp::BitAnd, std::move(wide), constant(type, mask_of(source.ty->bits)));
    }
    return position != 0 ? binary(HBinOp::Shl, std::move(wide), constant(type, position))
                         : std::move(wide);
}

HNode replicate(const HNode& source, const TyRef& type) {
    HNode tree = lane(source, type, 0);
    for (int pos = source.ty->bits; pos < type->bits; pos += source.ty->bits) {
        tree = binary(HBinOp::BitOr, std::move(tree), lane(source, type, pos, true));
    }
    return tree;
}

HNode assign(HNode target, HNode value) {
    HNode result = node(HKind::Assign);
    result.kids.push_back(std::move(target));
    result.kids.push_back(std::move(value));
    return result;
}

Hir program(std::initializer_list<HNode> statements) {
    Hir hir;
    hir.main.ret = ty_void();
    hir.main.body = node(HKind::Block);
    hir.main.body.kids = statements;
    for (std::size_t i = 0; i < hir.main.body.kids.size(); ++i) {
        hir.main.body.kids[i].span = Span{static_cast<int>(i + 2)};
    }
    return hir;
}

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void valid(const Hir& hir) {
    std::string error;
    if (!check_invariants(hir, &error)) throw std::runtime_error(error);
}

void expect_unchanged(const char* name, Hir hir) {
    valid(hir);
    const std::string before = dump(hir);
    require(fold_bit_broadcasts(hir).empty(), name);
    require(dump(hir) == before, name);
    std::cout << "PASS " << name << '\n';
}

void expect_only_consumer(const char* name, Hir hir, std::size_t consumer, const HNode& bit) {
    valid(hir);
    auto& statement = hir.main.body.kids.at(consumer);
    HNode original = statement.kids.front();
    const std::string before = dump(hir);
    const auto folded = fold_bit_broadcasts(hir);
    require(folded.size() == 1 && folded.front().line == statement.span.line, name);
    valid(hir);
    HNode expected = node(HKind::Unary, statement.ty);
    expected.span = original.span;
    expected.un_op = HUnOp::Neg;
    expected.kids.push_back(cast(HCastKind::Zext, statement.ty, bit));
    expected.kids.front().span = original.span;
    expected.kids.front().kids.front().span = original.span;
    const std::string actual = dump(hir);
    require(fold_bit_broadcasts(hir).empty() && dump(hir) == actual, "pass must be idempotent");
    statement.kids.front() = std::move(expected);
    require(dump(hir) == actual, name);
    statement.kids.front() = std::move(original);
    require(dump(hir) == before, name);
    std::cout << "PASS " << name << '\n';
}

void test_fold_bit_broadcasts() {
    const TyRef u1 = make_int(1, false);
    const TyRef u3 = make_int(3, false);
    const TyRef u8 = make_int(8, false);
    const TyRef u12 = make_int(12, false);
    const TyRef u64 = make_int(64, false);
    const HNode bit = local("bit", u1);
    const HNode other = local("other", u1);
    const HNode byte = local("byte", u8);
    const HNode bit_decl = decl("bit", constant(u1, 0));
    const HNode byte_decl = decl("byte", replicate(bit, u8));
    const HNode word_decl = decl("word", replicate(byte, u64));
    HNode read_byte = node(HKind::ExprStmt);
    read_byte.kids.push_back(byte);
    expect_only_consumer("same U1 with unrelated declaration and another byte reader",
                         program({bit_decl, byte_decl, decl("unrelated", constant(u8, 3)),
                                  word_decl, read_byte}), 3, bit);

    const HNode three = local("three", u3);
    const HNode shuffled = binary(HBinOp::BitOr,
        binary(HBinOp::BitOr, lane(three, u12, 6), lane(three, u12, 0)),
        binary(HBinOp::BitOr, lane(three, u12, 9), lane(three, u12, 3)));
    expect_only_consumer("U1 to U3 to U12 with a permuted balanced OR tree",
                         program({bit_decl, decl("three", replicate(bit, u3)),
                                  decl("word", shuffled)}), 2, bit);

    for (std::uint64_t byte_value = 0; byte_value <= 255; ++byte_value) {
        Hir hir = program({decl("byte", constant(u8, byte_value)), word_decl});
        const std::string before = dump(hir);
        require(fold_bit_broadcasts(hir).empty() && dump(hir) == before,
                "arbitrary byte cannot be rewritten");
    }
    std::cout << "PASS arbitrary byte (all 256 values)\n";

    HNode mixed = replicate(bit, u8);
    mixed.kids[1] = lane(other, u8, 7);
    expect_unchanged("different U1 in one bit position",
                     program({bit_decl, decl("other", constant(u1, 1)),
                              decl("byte", mixed), word_decl}));
    HNode duplicate = replicate(byte, u64);
    duplicate.kids[1] = lane(byte, u64, 48);
    expect_unchanged("duplicate lane and missing last position",
                     program({bit_decl, byte_decl, decl("word", duplicate)}));
    HNode out_of_range = replicate(byte, u64);
    out_of_range.kids[1] = lane(byte, u64, 64);
    expect_unchanged("out of range lane", program({bit_decl, byte_decl, decl("word", out_of_range)}));
    HNode partial_mask = replicate(bit, u8);
    partial_mask.kids[1].kids[0].kids[1].const_bits = 0;
    expect_unchanged("partial lane mask",
                     program({bit_decl, decl("byte", partial_mask), word_decl}));

    expect_unchanged("intervening source assignment",
                     program({bit_decl, byte_decl, assign(bit, constant(u1, 1)), word_decl}));
    expect_unchanged("intervening intermediate assignment",
                     program({bit_decl, byte_decl, assign(byte, constant(u8, 1)), word_decl}));
    expect_unchanged("replication in assignment RHS",
                     program({bit_decl, byte_decl, decl("word", constant(u64, 0)),
                              assign(local("word", u64), replicate(byte, u64))}));
    expect_unchanged("source name rebound to a different definition",
                     program({bit_decl, byte_decl, decl("bit", constant(u1, 1)), word_decl}));
    expect_unchanged("intermediate name rebound to a different definition",
                     program({bit_decl, byte_decl, decl("byte", constant(u8, 1)), word_decl}));

    HNode inner = node(HKind::Block);
    inner.kids = {decl("bit", constant(u1, 1)), word_decl};
    expect_unchanged("nested scope shadows the bit",
                     program({bit_decl, byte_decl, inner}));
    HNode call = node(HKind::Call, u1);
    call.callee = {HCalleeKind::Builtin, 0};
    call.kids.push_back(bit);
    expect_unchanged("unknown call in intervening initializer",
                     program({bit_decl, byte_decl, decl("result", call), word_decl}));
    HNode conditional = node(HKind::If);
    HNode branch = node(HKind::Block);
    branch.kids.push_back(assign(bit, constant(u1, 1)));
    conditional.kids = {constant(ty_bool(), 1), branch};
    expect_unchanged("conditional write prevents reaching-definition proof",
                     program({bit_decl, byte_decl, conditional, word_decl}));
}

}  // namespace

int main() {
    try {
        test_fold_bit_broadcasts();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL " << error.what() << '\n';
        return 1;
    }
}
