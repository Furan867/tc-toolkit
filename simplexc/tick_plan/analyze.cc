// analyze.cc —— 需求并集、守卫合法性、版本与未知调用检查、拒绝。
//
// 判定顺序不是随手排的：先证明「守卫能成立」，再讨论收益。反过来的话，一个非法守卫会被收益
// 判断掩盖成「无收益」，真正的原因（这条路径上根本读不到 `q`）就丢了，而判据要的正是那个原因。
#include "tick_plan/plan.hh"

#include <algorithm>
#include <string>
#include <vector>

namespace simplexc {
namespace tick {
namespace {

const GuardOrigin* find_origin(const Fixture& fx, const std::string& cond) {
  for (const GuardOrigin& g : fx.guards) {
    if (g.cond == cond) return &g;
  }
  return nullptr;
}

const Source* find_source(const Fixture& fx, const std::string& id) {
  for (const Source& s : fx.sources) {
    if (s.id == id) return &s;
  }
  return nullptr;
}

/* 条件析取：同一条件只出现一次（多读者共享同一开关不是两个需求）。 */
void add_operand(std::vector<std::string>& ops, const std::string& cond) {
  if (std::find(ops.begin(), ops.end(), cond) == ops.end()) ops.push_back(cond);
}

}  // namespace

Plan baseline_plan(const Fixture& fx) {
  Plan plan;
  plan.kind = PlanKind::kEager;
  plan.compute = fx.computes.empty() ? std::string() : fx.computes.front().id;
  plan.reasons.push_back("对照臂：先算再选");
  return plan;
}

Plan analyze(const Fixture& fx, const Options& opt) {
  Plan plan;
  auto reject = [&plan](std::string why) {
    plan.kind = PlanKind::kKeepOriginal;
    plan.reasons.push_back(std::move(why));
    return plan;
  };

  if (fx.computes.empty()) return reject("区域里没有可省的计算");
  if (fx.computes.size() > 1) return reject("本切片只支持一次计算");
  const Compute& comp = fx.computes.front();
  plan.compute = comp.id;

  /* 1) 读者：只有读这次计算的角色贡献需求。别的读者不在这里改。 */
  std::vector<const Reader*> users;
  for (const Reader& r : fx.readers) {
    if (r.value == comp.id) users.push_back(&r);
  }
  if (users.empty()) return reject("这次计算没有读者（不构成收益）");
  /* 必败负例：只按第一个读者守卫 —— 另一个读者会读到未求值的 0。 */
  if (opt.narrow_first && users.size() > 1) users.resize(1);

  bool unconditional = false;
  for (const Reader* r : users) {
    if (r->cond.empty()) {
      unconditional = true;
      plan.unconditional.push_back(r->role);
    } else {
      add_operand(plan.guard_operands, r->cond);
    }
  }

  /* 2) 守卫本身也是使用者：操作数必须在守卫位置可求值。 */
  for (const std::string& c : plan.guard_operands) {
    const GuardOrigin* g = find_origin(fx, c);
    if (g == nullptr) return reject("守卫 " + c + " 的来源未记录");
    if (g->origin == "value") continue;
    if (g->origin == "f_derived") {
      if (!opt.eager_rhs) return reject("守卫 " + c + " 由待省计算得出：前缀必须留在判断前");
      continue;
    }
    if (g->origin == "branch_only") {
      if (!opt.eager_rhs) return reject("守卫 " + c + " 只在另一路分支里定义：守卫位置上读不到");
      continue;
    }
    return reject("守卫 " + c + " 的来源未知：" + g->origin);
  }

  /* 3) 版本：计算读的状态或守卫读的状态在这段里被写过，读到的就是另一个数。
     守卫也是读者 —— 它读的开关同样要求同版本，否则「守卫成立」与「选择成立」不是同一个拍。 */
  std::vector<std::string> read_ids = {comp.a, comp.b};
  for (const std::string& c : plan.guard_operands) read_ids.push_back(c);
  for (const std::string& arg : read_ids) {
    const Source* s = find_source(fx, arg);
    if (s == nullptr) continue; /* 守卫操作数可能不是记录里的状态源；来源检查在第 2 步 */
    if (s->kind != "state") continue;
    const std::string slot = std::to_string(s->arg);
    for (const Step& st : fx.steps) {
      if (st.kind == "read" && st.slot_or_id == slot && !s->version.empty() &&
          st.version != s->version) {
        return reject("读者 " + arg + " 有多个读版本：" + s->version + " / " + st.version);
      }
      if (st.kind == "write" && st.slot_or_id == slot) {
        /* 写之后旧版本失效：夹具必须显式给出新版本，规划器不替它挑。 */
        const bool same_version = !s->version.empty() && st.version == s->version;
        if (!same_version && !opt.reuse_written) {
          return reject("读者 " + arg + " 在读之后被写（版本 " + s->version + " → " + st.version +
                        "）");
        }
      }
    }
  }

  /* 4) 未知调用可能写任何东西：它之前的旧读不能在它之后复用。 */
  for (const Step& st : fx.steps) {
    if (st.kind != "call") continue;
    if (!opt.assuage_calls) {
      return reject("区域里有未知调用 " + st.slot_or_id + "：不能复用它之前的旧版本");
    }
  }

  /* 5) 计划改的是「算几次」，不是「谁读到什么」：每个读者都要有对应的选择臂。 */
  for (const Reader* r : users) {
    bool found = false;
    for (const Select& s : fx.selects) {
      if (s.id == r->role) found = true;
    }
    if (!found) return reject("读者 " + r->role + " 没有对应的选择臂");
  }

  plan.kind = unconditional ? PlanKind::kUnconditional : PlanKind::kSharedGuard;
  if (!unconditional) {
    for (const std::string& c : plan.guard_operands) {
      if (!plan.guard.empty()) plan.guard += "||";
      plan.guard += c;
    }
    plan.reasons.push_back("读者条件并集：" + plan.guard);
  } else {
    plan.reasons.push_back("有无条件读者：守卫恒真，每拍仍恰好一次");
  }
  return plan;
}

}  // namespace tick
}  // namespace simplexc
