# 游戏侧可 hook 的点与签名

别名是稳定身份。RVA / 序言字节由 `tools/gen_points.py` 从当前构建生成，落在
`native/agent/points_gen.c`，**不作为事实入档**——游戏一更新就变。这里只记长期为真的
ABI 形状。

## 签名

| 别名 | 参数（rcx/rdx/r8/r9 + 栈） | 返回 | 备注 |
|---|---|---|---|
| `sim.parse_state` | ptr, int(4), int(4), ptr | void | |
| `sim.preorder` | 8 × ptr | void | 前 4 个在寄存器，后 4 个在栈 |
| `sim.jit` | ptr, int(4) | void | 函数尾跳进产物，永不返回 |
| `frame.tick` | ptr, ptr, int(4) | bool | `game_engine!igInvisibleButton`；ABI 上只有 al 有定义，回写时按宽度掩码（见文末「待验证」） |
| `sim.do` | ptr, u8, i64 | void | 第 2 参占 `dl`、第 3 参占 `rdx`（窄整型仍占满一个槽） |
| `sim.gen_source` | 10 × ptr | void | 第 1 参是 **sret 输出指针**，向 `*rcx` 写 16 字节 |

验证：
- 前五个：`native/agent/hooks.c` 的 typedef（逐行注释了寄存器分配）+ `native/agent/call.c:12`，
  且真机装过 hook 并跑通过（静态核对 + 实跑）
- `sim.gen_source`：`objdump -d --start-address=0x140251e10 --stop-address=0x14025e2c0` 的逐参指令证据。
  sret 由出口 `mov 0x7d0(%rsp),%rax` → `movups %xmm6,(%rax)` 证实；10 个实参由唯一调用点
  `0x140260f1e`（`process_request__modelZsimulationZcompile95thread` 内）的 6 个栈槽 + 4 个寄存器证实。
最后验证：2026-11-10（game_build_id 25294874）

## 六个点的签名两两不同

按「唯一签名去重」省不到东西；能省的是**ABI 族**：五个是「整型槽 + void 返回」，
`frame.tick` 因为返回 1 字节 bool 必须单独处理。但每个点仍要一份 thunk——`point_index`
是内嵌在机器码里的常量，同族不能共用同一份码。

验证：`python tools/gen_points.py --check` 输出「6 个点，6 个唯一签名」。
最后验证：2026-11-10

## 没有浮点参数

六个点的序言都不溢出传入的 `xmm0-3`（`sim.gen_source` 只保存 `xmm6/8/10/12`，是 callee-saved）。
所以设施第一版只支持整型与指针参数是够的，不是妥协。

验证：`objdump -d` 各点序言段；`sim.gen_source` 的 `0x140251e10-0x140251e44` 只有 push + `sub $0x788` + 存 xmm6/8/10/12。
最后验证：2026-11-10

## `igInvisibleButton` 的调用点全部读 `al`

`game_engine!igInvisibleButton`（RVA `0x21800`）是 24 字节的转发壳，实体在 `0x1800fd060`。
`game_engine.dll` 内部没有调用点；全部 **76 个调用点在 `Turing Complete.exe`** 里，经 IAT 跳板
`0x140498a18` 进来，**全部读 `al`**（`test %al,%al`，有一处 `mov %al,0x70(%rsp)`），
没有一个读 `eax`。

所以「thunk 返回脏高位会让 bool 判断出错」这个假设**不成立** —— 游戏的消费方式只看 al。
thunk 仍然按 `ret_width` 掩码，理由改成无偿硬化（让「整 64 位干净」成为语言保证），
不再声称它修了某个真机 bug。

验证：`objdump -d` 扫 `Turing Complete.exe` 里所有 `call 0x140498a18`，逐条看 call 之后的指令；
同时确认 `game_engine.dll` 内零调用点。
最后验证：2026-11-11

## 相关

- 点表怎么生成：`tools/gen_points.py`；签名手写表：`tools/signatures.py`
- 设施接口面：`native/agent/facility.h`；thunk 合同：`native/agent/thunk_abi.h`
