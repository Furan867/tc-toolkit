// tick_plan —— 单拍区域计划切片：从**已绑定的类型化记录**出发，判定一次纯计算的多个条件读者
// 能否被合并的需求守卫住，再把它落成可编译的 `.si` 区域。
//
// 为什么输入不是 `.si` 文本：本切片判的是「每个读者在自己的路径上拿到的定义是否同版本、
// 求值是否合法」。从文本反推只能看见形状与行号 —— 行号可用于出证，不能授权换行；同名遮蔽与
// 同名重载会让文本匹配静默挑错一份（设计稿 §3、§5）。所以夹具是记录：谁定义、读哪个版本、
// 读者在什么条件下生效、效果按什么顺序提交、哪一段不可证明。规划器不认名字宏、不认行文本。
//
// 覆盖面**故意很小**：纯定宽运算、两个条件读者的需求并集、一个合并守卫、守卫内只放该计算、
// 边界内调度与拒绝回退。其他语义走原稿。
#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace simplexc {
namespace tick {

// ---------------------------------------------------------------- 记录

/* 值来源。`state` 带**版本**：同一槽被写之后，旧版本不再是这份记录认可的值。 */
struct Source {
  std::string id;
  std::string ty;           /* U1 / U8 / U64 / …（已绑定位宽） */
  std::string kind;         /* const | state */
  long long arg = 0;        /* const 的值 / state 的槽位 `#SIMULATION_STATE + slot` */
  std::string version;      /* state 的版本标签；空 = 未标注 */
};

/* 一次昂贵纯计算：`id = a op b`。参数是值编号。 */
struct Compute {
  std::string id;
  std::string ty;
  std::string op;
  std::string a;
  std::string b;
};

/* `id = cond != 0 ? then : else`（两臂是值编号或 `const:<n>`）。 */
struct Select {
  std::string id;
  std::string ty;
  std::string cond;
  std::string then_id;
  std::string else_id;
};

/* 读者。`cond` 为空 = 无条件：每拍都必须拿到值。 */
struct Reader {
  std::string role;
  std::string value;
  std::string cond;
};

/* 可观察效果，按夹具给出的顺序提交。`halt` 只设置停机条件 —— 同拍后续效果仍要提交。 */
struct Effect {
  std::string kind; /* store | halt */
  long long slot = 0;
  std::string value;
};

/* 守卫条件从哪来：`value`（前面的普通值）/ `f_derived`（靠待省的这次计算才算得出）/
   `branch_only`（只在另一路分支里定义）。后两种不能当现成守卫操作数。 */
struct GuardOrigin {
  std::string cond;
  std::string origin;
};

/* 时序记录（按夹具给出的出现顺序），只用于版本与未知调用检查。 */
struct Step {
  std::string kind;      /* read | write | call */
  std::string slot_or_id; /* read/write: 槽位 / call: 调用名 */
  std::string version;   /* read: 版本 / write: 新版本 */
};

struct Fixture {
  std::string name;
  std::string scaffold; /* 区域外壳：其中唯一的 `__TICK_PLAN_BODY__` 行被替换 */
  std::string fragment; /* 原稿区域片段：拒绝时要求逐字节返回它 */
  int ticks = 4;
  int halt_tick = -1;
  std::pair<long long, long long> output_slots{2000, 2008}; /* y / z 的落点 */
  /* 「本次 run 到底执行了几次单拍体」的独立计数槽：正例必须等于 halt_tick+1，
     不可达 halt 的改写版会一路跑到 target。停机判据靠它，不靠计划自己的摘要。 */
  long long run_counter = -1;
  std::vector<std::pair<long long, long long>> inputs;      /* 每拍 `(p, q)` 的种子值 */
  /* 固定输入的**初始内存值**：`(槽位, 值)`。对编译器必须是动态读（否则常量折叠把计算消掉），
     对判据是固定输入（宿主按它播种）。 */
  std::vector<std::pair<long long, long long>> seeds;
  std::vector<Source> sources;
  std::vector<Compute> computes;
  std::vector<Select> selects;
  std::vector<Reader> readers;
  std::vector<Effect> effects;
  std::vector<GuardOrigin> guards;
  std::vector<Step> steps;
};

// ---------------------------------------------------------------- 计划

enum class PlanKind {
  kKeepOriginal, /* 拒绝：返原稿字节 */
  kEager,        /* 对照臂：先算再选（原稿语义，每拍无条件算一次） */
  kSharedGuard,  /* 合并成一个守卫，守卫里只放这一次计算 */
  kUnconditional /* 无条件读者：守卫恒真，直接求值一次（仍是每拍恰好一次） */
};

struct Plan {
  PlanKind kind = PlanKind::kKeepOriginal;
  std::vector<std::string> reasons;
  std::string guard;                       /* 生效守卫（各读者条件的析取），kSharedGuard 时非空 */
  std::vector<std::string> unconditional;  /* 每拍都必须求值的读者角色 */
  std::string compute;                     /* 被守卫的计算 id */
  std::vector<std::string> guard_operands; /* 守卫操作数（值编号，去重后按出现顺序） */
};

/* 判据造错误变换用的开关。生产判定一律用默认值。 */
struct Options {
  bool narrow_first = false;  /* 只按第一个读者守卫（必败负例） */
  bool eager_rhs = false;     /* 允许不可用的守卫操作数（必败负例） */
  bool assuage_calls = false; /* 允许跨未知调用复用旧版本（必败负例） */
  bool reuse_written = false; /* 写后仍消费旧版本（必败负例） */
};

/* 判定。不抛异常：夹具自相矛盾也走拒绝（`kKeepOriginal` + 具体原因）——「宁可原样」是默认行为，
   不该由异常改写控制流。 */
Plan analyze(const Fixture& fx, const Options& opt = {});

/* 对照臂（先算再选）：无论读者是否需要，这次计算每拍都执行一次。判据拿它当真值来源，
   所以它不经过 `analyze`。 */
Plan baseline_plan(const Fixture& fx);

// ---------------------------------------------------------------- 发射

/* 落成 `.si` 区域。`kKeepOriginal` 时返回片段文件内容（逐字节原样）。 */
std::string emit_region(const Fixture& fx, const Plan& plan);

/* 区域文本 → 完整 `.si`（外壳里必须有且只有一个 `__TICK_PLAN_BODY__`）。 */
std::string splice(const std::string& scaffold, const std::string& region);

/* 发射区域里「被守卫的计算」所在的行号（1 基，相对整份 `.si`）。判据用它定位机器码。 */
int compute_line(const std::string& program, const std::string& compute_id);

/* 夹具解析。失败抛 `std::runtime_error`（带行号与字段名，不做静默默认）。 */
Fixture load_fixture(const std::string& path);

/* 独立参考：按原稿语义（先算再选）算每拍 `(y, z)`。判据拿它当真值，所以它不调用 `analyze`。 */
std::vector<std::pair<long long, long long>> reference_outputs(const Fixture& fx,
                                                               const std::vector<std::pair<long long,
                                                                                          long long>>& pq);

}  // namespace tick
}  // namespace simplexc
