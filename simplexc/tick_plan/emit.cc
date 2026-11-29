// emit.cc —— 计划 → `.si` 区域；以及一份**独立**的参考语义（先算再选）。
//
// 两条约束决定了这里的形状：
//   1. **拒绝路径必须返原稿字节**：所以 `kKeepOriginal` 直接返回片段文件内容，不做任何重新格式化
//      —— 格式化后再比对，比对的是我们的格式器，不是等价性。
//   2. 多出来的东西只能是「守卫 + 一次赋值」：守卫是各读者条件的析取，不新增内存写、不改效果顺序；
//      `halt` 只设置停机条件，因此它之后的效果仍按原顺序发射。
#include "tick_plan/plan.hh"

#include <fstream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace simplexc {
namespace tick {
namespace {

constexpr const char* kPlaceholder = "__TICK_PLAN_BODY__";
constexpr const char* kIndent = "            "; /* 区域内语句缩进：与外壳里同一层 */

std::string read_text(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) throw std::runtime_error("读不了 " + path);
  std::ostringstream buf;
  buf << in.rdbuf();
  return buf.str();
}

/* 值编号 → `.si` 求值表达式。只有字面量写类型：值编号本身已带绑定位宽，再套一层转换等于让
   宽度由上下文重新猜一次（猜错就是另一个数）。`cycle` 是外壳里的拍号，判据用它当**拍标记**：
   一次 run 之后该槽的值就是最后一次真正执行的拍，能直接区分「停机生效」与「停机没生效」。 */
std::string value_expr(const std::string& ty, const std::string& id) {
  if (id.rfind("const:", 0) == 0) return ty + " " + id.substr(6);
  return id;
}

/* `.si` 的运算符拼写；夹具里写 `div` 是为了让记录与「这确实是一次除法」同名。 */
const char* op_text(const std::string& op) {
  if (op == "div") return "/";
  if (op == "rem") return "%";
  if (op == "mul") return "*";
  if (op == "add") return "+";
  if (op == "sub") return "-";
  throw std::runtime_error("发射器不认识的运算 " + op);
}

std::string binary_expr(const Compute& comp) {
  return value_expr(comp.ty, comp.a) + " " + op_text(comp.op) + " " + value_expr(comp.ty, comp.b);
}

/* 各读者条件的析取。空 = 有无条件读者（守卫恒真）。 */
std::string guard_expr(const Plan& plan) {
  std::string cond;
  for (const std::string& op : plan.guard_operands) {
    if (!cond.empty()) cond += " || ";
    cond += "(U1 " + op + ") != 0";
  }
  return cond;
}

}  // namespace

std::string emit_region(const Fixture& fx, const Plan& plan) {
  if (plan.kind == PlanKind::kKeepOriginal) return read_text(fx.fragment);
  if (fx.computes.size() != 1) throw std::runtime_error("发射器只支持一次计算");
  const Compute& comp = fx.computes.front();

  std::ostringstream out;
  /* 区域自带首换行：外壳的占位符紧跟在 `{` 之后，否则第一条语句会粘到括号行上。 */
  out << "\n";
  /* 输入：常量与状态读各取一次。位置与取值都不是本切片要动的对象 —— 只要求「同版本、可见」。 */
  for (const Source& s : fx.sources) {
    if (s.kind == "state") {
      out << kIndent << "let " << s.id << " = load(<" << s.ty << ">, #SIMULATION_STATE + " << s.arg
          << ")\n";
    } else {
      out << kIndent << "let " << s.id << " = " << s.ty << " " << s.arg << "\n";
    }
  }

  if (plan.kind == PlanKind::kEager || plan.kind == PlanKind::kUnconditional) {
    /* 无条件读者：守卫恒真，直接求值一次 —— 与「先算再选」同形，只是不再有分支。 */
    out << kIndent << "let " << comp.id << " = " << binary_expr(comp) << "\n";
  } else if (plan.kind == PlanKind::kSharedGuard) {
    const std::string cond = guard_expr(plan);
    if (cond.empty()) throw std::runtime_error("kSharedGuard 却没有守卫操作数");
    out << kIndent << "var " << comp.id << " = " << comp.ty << " 0\n";
    out << kIndent << "if " << cond << " {\n";
    out << kIndent << "    " << comp.id << " = " << binary_expr(comp) << "\n";
    out << kIndent << "}\n";
  } else {
    throw std::runtime_error("发射器不接受未知计划种类");
  }

  /* 选择臂：先算再选的部分原样保留（它本来就要执行）。 */
  for (const Select& s : fx.selects) {
    out << kIndent << "var " << s.id << " = " << s.ty << " (U1 " << s.cond << ") != 0 ? "
        << value_expr(s.ty, s.then_id) << " : " << value_expr(s.ty, s.else_id) << "\n";
  }

  /* 效果：顺序照夹具。`halt` 只设置停机条件，其后的效果同拍仍要提交 ——
     所以 `halt` 不能改成 `return`，它只是把一个批次级 flag 置上。 */
  const std::string halt_cond =
      fx.halt_tick < 0 ? std::string() : "cycle == " + std::to_string(fx.halt_tick);
  for (const Effect& e : fx.effects) {
    if (e.kind == "halt") {
      if (halt_cond.empty()) {
        out << kIndent << "halt()\n";
      } else {
        out << kIndent << "if " << halt_cond << " {\n";
        out << kIndent << "    halt()\n";
        out << kIndent << "}\n";
      }
      continue;
    }
    /* `diag` 记录**这一拍的拍号**：它落在 `cycle += 1` 之前，所以停在 halt 拍时读到的就是
       那一拍。用它证明「同拍的 diag 确实提交了」，不靠计划摘要。 */
    out << kIndent << "store(#SIMULATION_STATE + " << e.slot << ", U64 " << e.value << ")\n";
  }

  /* 执行计数：每执行一次单拍体就加一。这是停机判据的**独立不变量** ——
     「halt 生效」意味着它停在 `halt_tick + 1`，「halt 不可达」意味着一路跑到 target。
     它排在全部效果之后，所以顺便证明效果没有被提前的返回截断。 */
  if (fx.run_counter >= 0) {
    const std::string slot = "#SIMULATION_STATE + " + std::to_string(fx.run_counter);
    out << kIndent << "store(" << slot << ", U64 load(<U64>, " << slot << ") + 1)\n";
  }
  return out.str();
}

std::string splice(const std::string& scaffold, const std::string& region) {
  const std::size_t at = scaffold.find(kPlaceholder);
  if (at == std::string::npos) throw std::runtime_error("外壳里没有 " + std::string(kPlaceholder));
  if (scaffold.find(kPlaceholder, at + 1) != std::string::npos) {
    throw std::runtime_error("外壳里有多个 " + std::string(kPlaceholder));
  }
  return scaffold.substr(0, at) + region + scaffold.substr(at + std::string(kPlaceholder).size());
}

int compute_line(const std::string& program, const std::string& compute_id) {
  std::istringstream in(program);
  std::string line;
  const std::string needle = " " + compute_id + " =";
  int no = 0;
  while (std::getline(in, line)) {
    ++no;
    if (line.find(needle) != std::string::npos && line.find("store(") == std::string::npos) return no;
  }
  return -1;
}

// ---------------------------------------------------------------- 参考语义

long long lookup(const std::string& id, const std::map<std::string, long long>& values) {
  if (id.rfind("const:", 0) == 0) return std::stoll(id.substr(6));
  const auto it = values.find(id);
  if (it == values.end()) throw std::runtime_error("参考语义里没有值 " + id);
  return it->second;
}

std::vector<std::pair<long long, long long>> reference_outputs(
    const Fixture& fx, const std::vector<std::pair<long long, long long>>& pq) {
  if (fx.computes.size() != 1) throw std::runtime_error("参考实现只支持一次计算");
  const Compute& comp = fx.computes.front();

  /* 判定输入就是 `p` / `q` 两个开关；其余状态读（固定输入）从 `seed` 取。 */
  const Source* p_src = nullptr;
  const Source* q_src = nullptr;
  for (const Source& s : fx.sources) {
    if (s.kind != "state") continue;
    if (s.id == "p") p_src = &s;
    if (s.id == "q") q_src = &s;
  }
  if (p_src == nullptr || q_src == nullptr) {
    throw std::runtime_error("参考实现要求状态源 p 与 q");
  }

  std::vector<std::pair<long long, long long>> out;
  for (const auto& [first, second] : pq) {
    std::map<std::string, long long> values;
    values[p_src->id] = first;
    values[q_src->id] = second;
    for (const Source& s : fx.sources) {
      if (s.kind == "const") {
        values[s.id] = s.arg;
        continue;
      }
      for (const auto& [slot, value] : fx.seeds) {
        if (s.arg == slot) values[s.id] = value;
      }
    }
    /* 先算：无论读者要不要，这次计算都执行一次。 */
    const long long a = lookup(comp.a, values);
    const long long b = lookup(comp.b, values);
    if (comp.op == "div") {
      values[comp.id] = (b == 0) ? 0 : a / b;
    } else if (comp.op == "mul") {
      values[comp.id] = a * b;
    } else {
      throw std::runtime_error("参考实现不认识的运算 " + comp.op);
    }
    /* 再选。 */
    for (const Select& s : fx.selects) {
      values[s.id] =
          lookup(s.cond, values) != 0 ? lookup(s.then_id, values) : lookup(s.else_id, values);
    }
    long long y = 0;
    long long z = 0;
    for (const Effect& e : fx.effects) {
      if (e.kind != "store") continue;
      const long long v = lookup(e.value, values);
      if (e.slot == fx.output_slots.first) y = v;
      if (e.slot == fx.output_slots.second) z = v;
    }
    out.emplace_back(y, z);
  }
  return out;
}

}  // namespace tick
}  // namespace simplexc
