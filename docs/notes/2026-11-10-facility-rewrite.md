# hook 基础设施：从硬编码 sim_do 到点表 + 能力

日期 2026-11-10。设计见 `docs/specs/2026-11-08-game-hook-control-infrastructure.md`（整体重写版）。

## 一句话

产品只写 handler，`tc_attach(别名, 能力, fn)` 挂上去；别名→地址/序言/签名在生成出来的点表里；
设施不认识任何函数名。

## 冻住的三个头（改它们要重审所有产品）

| 文件 | 合同 |
|---|---|
| `native/agent/facility.h` | 产品唯一依赖面：`tc_facility_start` / `tc_attach` / `tc_call_next` / `tc_arg_*` / `tc_call_new`+`invoke` |
| `native/agent/points.h` | 点表 C 形状：`alias/module/rva/prologue/sig/copy_bytes/thunk` |
| `native/agent/thunk_abi.h` | thunk 与 dispatch 的合同 |

## 三个非显然的决定

1. **thunk 是生成出来的普通 C 函数，不用汇编。** 起因是实测：MinGW 的
   `__attribute__((naked))` + 内联汇编在 `-masm=intel` 与默认 AT&T 之间无法共存（写
   `.intel_syntax`/`.att_syntax` 都救不回来）。而 hook 的 jmp 进入 thunk 时栈上是「被 call」
   的布局，普通 C 函数的序言正好对；窄整型形参（`int` 接 `edx`）由编译器保证，比手写汇编更
   不容易把高位垃圾当值。每个点一份机器码（point_index 内嵌）。
2. **`tc_call_next` 靠「按 Win64 重装实参再调 trampoline」。** thunk 把参数搬进 `param_block`
   之后寄存器就没了，block 是原始实参的唯一副本；dispatch 按 argc 选函数指针类型让编译器
   重装寄存器与栈参数（也避免内联汇编）。17 个 case，不写「永远传 16 个参数」那条 UB 路。
3. **`tc_attach` 在注册期只回 `TC_ATTACH_PENDING`(2)。** 注册发生在装 detour 之前（先注册
   后装，避免「点已被拦但没 handler」的窗口），那一刻不可能知道装没装上；`3`(LIVE) 只能由
   `tc_attached` 在启动完成后给。

## 签名从哪来

`nm`/`objdump` 拿不到类型。`tools/signatures.py` 是**手写表**，生成器校验每个别名都有签名，
缺了退非零且不产出半张表。六个点的 ABI 形状见 `docs/facts/game-hook-points.md`。

## 真机证据（game_build_id 25294874，PID 98364）

- 注入 `probe_product.dll`（一个最小产品：导出同名 `agent_start`，内部构造 cfg 调
  `tc_facility_start`，注册两个 observe handler）→ breadcrumb：
  `attach ...=2` / `points=6 bound=2 installed=2` / `attached_*=3`，loader 退出码 0，游戏存活。
- 直接读进程内存（`tools/check_hooks.py`）：
  `sim.preorder` 首字节 `E9`（detour 真装上）；`frame.tick` 原序言与点表**逐字节一致**
  （证明生成器取序言是对的）。共 `2 HOOKED，4 CLEAN，0 MISMATCH`。
- handler **一次未命中**：菜单界面里 `preorder`/`parse_state` 不执行。不是 bug。

## 这一轮做完的

- `tools/gen_points.py` + `tools/signatures.py` → `points_gen.c` / `thunks_gen.c`
- `native/agent/dispatch.c`：绑定、`tc_dispatch`、`tc_call_next`、enable/disable 位
- `native/agent/facility.c`：启动、点表装配、面包屑、`tc_attach`/`tc_attached`/`tc_point_set_enabled`
- `native/agent/capture.c`：真记录（`note_enter`/`note_exit`，按 `min(copy_bytes, 8*argc)` 拷）
- `native/tests/facility_probe.c`：最小产品，验证用
- `tools/check_hooks.py`：读内存判断每个点是 HOOKED/CLEAN/MISMATCH

## 剩余

1. 系统的帧点接管（`kind = TC_POINT_FRAME`，设施自己装，产品不管 pump）——进行中
2. IPC 状态协议从画像换成点表口径（`targets[]` → `points[]`）
3. 删旧形状：`hooks.c`（四个写死 detour）、`call.c`（`sim_do` 专用）、`profile.c`（运行时画像）
4. 构建身份校验：点表存的是 Steam buildid，进程内拿不到 → 空闸。候选方案是改存 PE 三元组
   （`SizeOfImage`+`TimeDateStamp`+`CheckSum`），待定。
