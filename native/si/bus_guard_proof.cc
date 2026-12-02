#include "../../simplexc/codegen/module_build.hh"
#include "../../simplexc/codegen/module_source.hh"
#include "../../simplexc/frontend/frontend.hh"
#include "../../simplexc/sema/analyze.hh"
#include "../../simplexc/sema/types.hh"

#include <algorithm>
#include <charconv>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using namespace simplexc::sema;

void require(bool condition, std::string message) {
    if (!condition) throw std::runtime_error(std::move(message));
}

void visit(const HNode& node, const auto& consumer) {
    consumer(node);
    for (const auto& child : node.kids) visit(child, consumer);
}

bool local(const HNode& node, std::string_view name) {
    return node.kind == HKind::Local && node.name == name;
}

bool mentions(const HNode& node, std::string_view name) {
    bool found = false;
    visit(node, [&](const HNode& item) { found |= local(item, name); });
    return found;
}

bool assign(const HNode& node, std::string_view name) {
    return node.kind == HKind::Assign && local(node.kids.at(0), name);
}

unsigned width(const HNode& node) {
    require(node.ty && is_int(*node.ty) && node.ty->bits > 0 && node.ty->bits <= 64,
            "non-integer or oversized value at line " + std::to_string(node.span.line));
    return static_cast<unsigned>(node.ty->bits);
}

const HNode& strip_width_preserving_cast(const HNode& node) {
    if (node.kind == HKind::Cast &&
            (node.cast_kind == HCastKind::Raw || node.cast_kind == HCastKind::Trunc) &&
            node.kids.at(0).ty && is_int(*node.kids[0].ty) && width(node) == width(node.kids[0])) {
        return strip_width_preserving_cast(node.kids[0]);
    }
    return node;
}

bool literal(const HNode& node, std::uint64_t value) {
    const auto& stripped = strip_width_preserving_cast(node);
    return stripped.kind == HKind::Const && stripped.const_bits == value;
}

struct LocalInventory {
    std::map<std::string, std::vector<std::size_t>> changes;
    std::map<std::string, unsigned> declarations;
    std::set<std::string> escaped;
    bool has_asm = false;
};

LocalInventory inventory(const Hir& hir, const HirFunc& run, const HNode& block) {
    LocalInventory result;
    for (const auto& function : hir.funcs) {
        for (const auto& capture : function.caps) result.escaped.insert(capture.name);
        visit(function.body, [&](const HNode& node) { result.has_asm |= node.kind == HKind::Asm; });
    }
    for (const auto& param : run.params) result.escaped.insert(param.name);
    visit(run.body, [&](const HNode& node) {
        if (node.kind == HKind::VarDecl) ++result.declarations[node.name];
        if (node.kind != HKind::Call || node.callee.kind != HCalleeKind::Func) return;
        const auto& params = hir.funcs.at(static_cast<std::size_t>(node.callee.index)).params;
        for (std::size_t i = 0; i < node.kids.size() && i < params.size(); ++i) {
            if (!params[i].by_ref) continue;
            visit(node.kids[i], [&](const HNode& argument) {
                if (argument.kind == HKind::Local) result.escaped.insert(argument.name);
            });
        }
    });
    for (std::size_t i = 0; i < block.kids.size(); ++i) {
        std::set<std::string> names;
        visit(block.kids[i], [&](const HNode& node) {
            if (node.kind == HKind::VarDecl) names.insert(node.name);
            if (node.kind == HKind::Assign && node.kids.at(0).kind == HKind::Local) {
                names.insert(node.kids[0].name);
            }
        });
        for (const auto& name : names) result.changes[name].push_back(i);
    }
    return result;
}

void local_in_block(const LocalInventory& inventory, const std::string& name) {
    const auto decl = inventory.declarations.find(name);
    require(decl != inventory.declarations.end() && decl->second == 1 &&
                inventory.changes.contains(name) && !inventory.escaped.contains(name),
            "unbound, shadowed or escaping local " + name);
}

std::string bv(std::uint64_t value, unsigned bits) {
    return "(_ bv" + std::to_string(value & mask_of(static_cast<int>(bits))) + " " +
        std::to_string(bits) + ")";
}

std::string pair(std::string_view op, const std::string& lhs, const std::string& rhs) {
    return "(" + std::string(op) + " " + lhs + " " + rhs + ")";
}

std::string nonzero(const std::string& value, unsigned bits) {
    return pair("distinct", value, bv(0, bits));
}

std::string ite(const std::string& condition, const std::string& yes, const std::string& no) {
    return "(ite " + condition + " " + yes + " " + no + ")";
}

class GuardProof {
public:
    GuardProof(const HNode& block, const LocalInventory& inventory, std::string snapshot)
        : block_(block), inventory_(inventory), snapshot_(std::move(snapshot)) {
        local_in_block(inventory_, snapshot_);
        const auto& writes = inventory_.changes.at(snapshot_);
        const auto& declaration = block_.kids.at(writes.front());
        require(writes.size() == 1 && declaration.kind == HKind::VarDecl &&
                    declaration.name == snapshot_ && declaration.kids.size() == 1,
                "snapshot " + snapshot_ + " has multiple reaching writes or lacks one dominating sample");
        snapshot_index_ = writes.front();
        snapshot_width_ = width(declaration);
        std::cout << "SNAPSHOT " << snapshot_ << ' ' << declaration.span.line << ' '
                  << snapshot_width_ << '\n';
    }

    void emit(const std::vector<std::size_t>& drivers) {
        std::vector<std::string> guards;
        for (const auto index : drivers) {
            const auto& condition = block_.kids[index].kids.at(0);
            guards.push_back(nonzero(expression(condition, index), width(condition)));
        }
        std::cout << "(set-logic QF_BV)\n(set-option :timeout 3000)\n"
                  << "(declare-fun sample () (_ BitVec " << snapshot_width_ << "))\n";
        for (const auto& definition : definitions_) std::cout << definition << '\n';
        std::cout << "(assert (or\n";
        for (std::size_t i = 0; i < guards.size(); ++i) {
            for (std::size_t j = i + 1; j < guards.size(); ++j) {
                std::cout << "  " << pair("and", guards[i], guards[j]) << '\n';
            }
        }
        std::cout << "))\n(check-sat)\n";
    }

private:
    std::string reaching(const HNode& read, std::size_t before) {
        const auto& name = read.name;
        if (name == snapshot_) {
            require(snapshot_index_ < before && width(read) == snapshot_width_, "stale snapshot read");
            return "sample";
        }
        local_in_block(inventory_, name);
        const auto& writes = inventory_.changes.at(name);
        const auto last = std::lower_bound(writes.begin(), writes.end(), before);
        require(last != writes.begin(), "no reaching definition for " + name);
        // An initializer reads the reaching version at its own position.
        const auto index = *std::prev(last);
        const auto key = std::pair{name, index};
        if (const auto memo = versions_.find(key); memo != versions_.end()) return memo->second;
        const auto& statement = block_.kids[index];
        std::string value;
        if (statement.kind == HKind::VarDecl && statement.name == name && statement.kids.size() == 1) {
            value = expression(statement.kids[0], index);
        } else if (assign(statement, name)) {
            value = expression(statement.kids.at(1), index);
        } else {
            require(statement.kind == HKind::If && statement.kids.size() == 2,
                    "unsupported reaching write to " + name + " at line " + std::to_string(statement.span.line));
            const auto& body = statement.kids[1].kids;
            const auto writer = std::ranges::find_if(body, [&](const auto& item) { return assign(item, name); });
            require(writer != body.end() && std::ranges::count_if(body, [&](const auto& item) {
                        return assign(item, name);
                    }) == 1 && std::ranges::all_of(body, [&](const auto& item) {
                        return item.kind == HKind::Assign && item.kids[0].kind == HKind::Local &&
                            (&item == &*writer || !mentions(writer->kids[1], item.kids[0].name));
                    }), "unmodeled guarded write to " + name);
            const auto& condition = statement.kids[0];
            value = ite(nonzero(expression(condition, index), width(condition)),
                        expression(writer->kids[1], index), reaching(read, index));
        }
        const auto id = "v" + std::to_string(definitions_.size());
        definitions_.push_back("; " + name + " at SI line " + std::to_string(statement.span.line) +
                               "\n(define-fun " + id + " () (_ BitVec " + std::to_string(width(read)) +
                               ") " + value + ")");
        versions_.emplace(key, id);
        return id;
    }

    std::string expression(const HNode& node, std::size_t before) {
        require(++visited_ <= 8192, "guard expression budget exceeded");
        const auto bits = width(node);
        const auto arg = [&](std::size_t i) { return expression(node.kids.at(i), before); };
        switch (node.kind) {
        case HKind::Const: return bv(node.const_bits, bits);
        case HKind::Local: return reaching(node, before);
        case HKind::Cast: {
            const auto from = width(node.kids.at(0));
            if ((node.cast_kind == HCastKind::Raw || node.cast_kind == HCastKind::Trunc) && bits == from) {
                return arg(0);
            }
            if (node.cast_kind == HCastKind::Trunc && bits < from) {
                return "((_ extract " + std::to_string(bits - 1) + " 0) " + arg(0) + ")";
            }
            if ((node.cast_kind == HCastKind::Zext || node.cast_kind == HCastKind::Sext) && bits > from) {
                const auto op = node.cast_kind == HCastKind::Zext ? "zero_extend" : "sign_extend";
                return "((_ " + std::string(op) + " " + std::to_string(bits - from) + ") " + arg(0) + ")";
            }
            break;
        }
        case HKind::Unary:
            if (node.un_op == HUnOp::BitNot) return "(bvnot " + arg(0) + ")";
            if (node.un_op == HUnOp::Not) {
                return ite(nonzero(arg(0), width(node.kids.at(0))), bv(0, bits), bv(1, bits));
            }
            break;
        case HKind::Binary:
            switch (node.bin_op) {
            case HBinOp::BitAnd: return pair("bvand", arg(0), arg(1));
            case HBinOp::BitOr: return pair("bvor", arg(0), arg(1));
            case HBinOp::BitXor: return pair("bvxor", arg(0), arg(1));
            case HBinOp::Eq: return ite(pair("=", arg(0), arg(1)), bv(1, bits), bv(0, bits));
            case HBinOp::Ne: return ite(pair("distinct", arg(0), arg(1)), bv(1, bits), bv(0, bits));
            case HBinOp::Shl:
            case HBinOp::Shr: {
                const auto& amount = strip_width_preserving_cast(node.kids.at(1));
                require(!node.kids[0].ty->is_signed && amount.kind == HKind::Const,
                        "signed or variable shift in guard");
                const auto n = amount.const_bits & shift_amount_mask(*node.kids[0].ty, node.span);
                const auto op = node.bin_op == HBinOp::Shl ? "bvshl" : "bvlshr";
                return pair(op, arg(0), bv(n, width(node.kids[0])));
            }
            default: break;
            }
            break;
        case HKind::Cond:
            return ite(nonzero(arg(0), width(node.kids.at(0))), arg(1), arg(2));
        default: break;
        }
        throw std::runtime_error("unsupported guard value at line " + std::to_string(node.span.line) +
                                 " (kind " + std::to_string(static_cast<int>(node.kind)) +
                                 ", cast " + std::to_string(static_cast<int>(node.cast_kind)) +
                                 ", binary " + std::to_string(static_cast<int>(node.bin_op)) + ")");
    }

    const HNode& block_;
    const LocalInventory& inventory_;
    const std::string snapshot_;
    std::size_t snapshot_index_{};
    unsigned snapshot_width_{};
    unsigned visited_{};
    std::map<std::pair<std::string, std::size_t>, std::string> versions_;
    std::vector<std::string> definitions_;
};

bool binary_on(const HNode& node, HBinOp op, std::string_view lhs) {
    const auto& binary = strip_width_preserving_cast(node);
    return binary.kind == HKind::Binary && binary.bin_op == op &&
        local(strip_width_preserving_cast(binary.kids[0]), lhs);
}

bool same_value(const HNode& lhs, const HNode& rhs) {
    const auto& a = strip_width_preserving_cast(lhs);
    const auto& b = strip_width_preserving_cast(rhs);
    if (width(a) != width(b) || a.kind != b.kind) return false;
    switch (a.kind) {
    case HKind::Const: return a.const_bits == b.const_bits;
    case HKind::Local: return a.name == b.name;
    case HKind::Cast:
        return a.cast_kind == b.cast_kind && same_value(a.kids.at(0), b.kids.at(0));
    default: return false;
    }
}

bool halt_call(const Hir& hir, const HNode& node) {
    if (node.kind != HKind::ExprStmt || node.kids.size() != 1) return false;
    const auto& call = node.kids[0];
    return call.kind == HKind::Call && call.kids.empty() && call.callee.kind == HCalleeKind::Func &&
        hir.funcs.at(static_cast<std::size_t>(call.callee.index)).name == "halt";
}

void inspect_bus(const Hir& hir, const HirFunc& run, const HNode& block, unsigned net,
                 const std::string& snapshot) {
    const auto bus = "vid" + std::to_string(net);
    const auto acc = "and_field_id" + std::to_string(net);
    const auto valid = "zid" + std::to_string(net);
    const auto locals = inventory(hir, run, block);
    require(!locals.has_asm, "module contains asm with unknown local effects");
    for (const auto& name : {bus, acc, valid}) local_in_block(locals, name);
    const auto& OR = locals.changes.at(bus);
    const auto& AND = locals.changes.at(acc);
    const auto& Z = locals.changes.at(valid);
    require(OR.size() >= 3 && OR.size() == AND.size() && Z.size() == 1,
            "driver, accumulator or validity write coverage differs");
    const auto& init = block.kids[OR.front()];
    const auto& seed = block.kids[AND.front()];
    require(init.kind == HKind::VarDecl && init.name == bus && literal(init.kids.at(0), 0) &&
            seed.kind == HKind::VarDecl && seed.name == acc && AND.front() == OR.front() + 1 &&
            width(init) == width(seed) && !init.ty->is_signed && !seed.ty->is_signed,
            "noncanonical bus initialization");
    const auto& all_ones = strip_width_preserving_cast(seed.kids.at(0));
    require(all_ones.kind == HKind::Unary && all_ones.un_op == HUnOp::BitNot &&
            local(strip_width_preserving_cast(all_ones.kids.at(0)), bus), "noncanonical accumulator initialization");
    std::set<std::size_t> internal{AND.front(), Z.front()};
    std::vector<std::size_t> drivers;
    for (std::size_t i = 1; i < OR.size(); ++i) {
        const auto index = OR[i];
        const auto& drive = block.kids[index];
        require(index == AND[i] && drive.kind == HKind::If && drive.kids.size() == 2,
                "noncanonical guarded contribution at line " + std::to_string(drive.span.line));
        const auto& body = drive.kids[1].kids;
        require(body.size() == 2 && assign(body[0], bus) && assign(body[1], acc) &&
                binary_on(body[0].kids.at(1), HBinOp::BitOr, bus) &&
                binary_on(body[1].kids.at(1), HBinOp::BitAnd, acc),
                "drive must have only the two accumulation updates");
        const auto& data_or = strip_width_preserving_cast(body[0].kids[1]).kids[1];
        const auto& data_and = strip_width_preserving_cast(body[1].kids[1]).kids[1];
        require(same_value(data_or, data_and) && !mentions(data_or, bus) &&
                !mentions(data_or, acc) && !mentions(drive.kids[0], bus) && !mentions(drive.kids[0], acc),
                "accumulations use different data or read the target bus internally");
        internal.insert(index);
        drivers.push_back(index);
    }
    const auto is_compare = [&](const HNode& node, HBinOp op) {
        if (!binary_on(node, op, bus)) return false;
        const auto& binary = strip_width_preserving_cast(node);
        return !binary.kids[0].ty->is_signed && !binary.kids[1].ty->is_signed &&
            local(strip_width_preserving_cast(binary.kids[1]), acc);
    };
    const auto z = Z.front();
    require(z > OR.back() && z != 0, "settlement precedes final contribution");
    const auto& settlement = block.kids[z - 1];
    const auto& validity = block.kids[z];
    require(settlement.kind == HKind::If && settlement.kids.size() == 2 &&
                is_compare(settlement.kids[0], HBinOp::Gt) && settlement.kids[1].kids.size() == 1 &&
                halt_call(hir, settlement.kids[1].kids[0]) && validity.kind == HKind::VarDecl &&
                validity.name == valid && is_compare(validity.kids.at(0), HBinOp::Ge),
            "noncanonical conflict or validity settlement");
    internal.insert(z - 1);
    std::vector<std::pair<int, bool>> readers;
    for (std::size_t i = 0; i < block.kids.size(); ++i) {
        const auto& statement = block.kids[i];
        if (internal.contains(i)) continue;
        require(!mentions(statement, acc) && !mentions(statement, valid),
                "live accumulator or validity at line " + std::to_string(statement.span.line));
        if (!mentions(statement, bus)) continue;
        require(i > OR.back(), "value read before final contribution at line " + std::to_string(statement.span.line));
        visit(statement, [&](const HNode& read) {
            if (local(read, bus)) readers.emplace_back(read.span.line, i < z);
        });
    }
    for (const auto index : drivers) std::cout << "DRIVER " << block.kids[index].span.line << '\n';
    std::cout << "TAIL " << settlement.span.line << '\n';
    for (const auto& [line, pre_tail] : readers) {
        std::cout << "READER " << line << ' ' << (pre_tail ? "pre-tail" : "settled") << '\n';
    }
    GuardProof(block, locals, snapshot).emit(drivers);
}

void run(const std::string& source, unsigned net, const std::string& snapshot) {
    std::ifstream input(source, std::ios::binary);
    require(input.is_open(), "cannot open SI source");
    const std::string text{std::istreambuf_iterator<char>(input), {}};
    simplexc::Frontend frontend(simplexc::SrcText{text});
    require(frontend.decl_errors.empty(), frontend.decl_errors.empty() ? "" : frontend.decl_errors.front());
    const auto module = simplexc::lower::build_module(frontend, frontend.src_path);
    const auto hir = analyze(simplexc::codegen::module_source_of(module.ast));
    const HirFunc* run_function = nullptr;
    for (const auto& function : hir.funcs) {
        if (function.name != "mode_run") continue;
        require(run_function == nullptr, "mode_run is not unique");
        run_function = &function;
    }
    require(run_function != nullptr, "mode_run missing");
    const HNode* tick = nullptr;
    const auto bus = "vid" + std::to_string(net);
    visit(run_function->body, [&](const HNode& node) {
        if (node.kind != HKind::While) return;
        const auto& body = node.kids.at(1);
        if (!std::ranges::any_of(body.kids, [&](const auto& item) {
                return item.kind == HKind::VarDecl && item.name == bus;
            })) return;
        require(tick == nullptr, "ambiguous tick block");
        tick = &body;
    });
    require(tick != nullptr, "bus declaration not directly inside a loop");
    inspect_bus(hir, *run_function, *tick, net, snapshot);
}
}  // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 4, "usage: bus_guard_proof SOURCE NET SNAPSHOT_LOCAL");
        unsigned net{};
        const std::string_view argument(argv[2]);
        const auto parsed = std::from_chars(argument.begin(), argument.end(), net);
        require(parsed.ec == std::errc{} && parsed.ptr == argument.end(), "invalid net");
        run(argv[1], net, argv[3]);
        return 0;
    } catch (const std::exception& error) {
        std::cout << "REJECT " << error.what() << '\n';
        return 1;
    }
}
