#!python3
"""点表的手写签名表（设计 §4）—— 纯数据，不是逻辑。

为什么必须手写：`nm` 只有名字，`objdump` 只有指令，类型信息两边都没有。签名错一个
参数，thunk 就会把错的寄存器/栈槽当参数搬进 param_block，游戏侧看到的是内存损坏，不是报错。

键是**稳定别名**（点的身份，跨版本不变），COFF 名在 `symbol` 正则里 —— 游戏更新后
Nim 的 `_u<编号>` 后缀会变，别名不变。

字段
----
module      `native/agent/points.h` 的 tc_module 值。
kind        谁接这个点：TC_POINT_USER（缺省）= 产品用 tc_attach 登记；TC_POINT_FRAME = 设施
            自己接管（帧来源）。帧点装 detour 时不等产品注册，产品也不该登记它。
symbol      EXE 的 COFF 名正则（对 `data/symbols/exe_nm.txt` 匹配）。**必须恰好命中一个**：
            命中 0 个或 2 个都是「更新后这张表要重核」，不模糊匹配。
export      DLL 的导出名（`symbol` 的另一种定位方式，二选一）。DLL 没有 COFF 符号表，
            导出目录是唯一能按名字拿到 RVA 的地方。
args        tc_kind 序列（TC_PTR / TC_INT），顺序即实参顺序。
ret         TC_VOID 或 tc_kind。整条签名还没核实时写 `None`。
widths      可选：每个参数的 C 级字节数，缺省按 kind 推（PTR→8、INT→4）。它**不是**栈槽
            大小（x64 每槽 8 字节），只喂 tc_sig.width —— capture 默认拷贝多少。
ret_width   可选：返回值宽度，缺省同上（PTR→8、INT→4）。thunk 按它决定回写宽度：
            <8 必须先零扩展到 eax 再放进 rax，否则高 56 位留的是 tc_dispatch 的残留。
copy_bytes  写进点表的 capture 拷贝字节数（设计 §8）；缺省 8*argc（整块 param_block）。
todo        条目还没核实的原因。带 `todo` 的条目**不进点表**，生成器打印它并继续 ——
            它与「签名缺失」是两件事：前者是已知待办，后者是表写漏了。没有 `todo`
            又缺 `args`/`ret`/`symbol` 的条目是**错误**，生成器点名后退 1，不产出半张表。

签名出处（都是真机跑通过的 typedef，别凭记忆改）
-----------------------------------------------
sim.parse_state  `native/agent/hooks.c: parse_state_fn`
sim.preorder     `native/agent/hooks.c: preorder_fn`
sim.jit          `native/agent/hooks.c: jit_fn`
sim.do           `native/agent/call.c: sim_do_fn`（call.h 的 `agent_call_sim_do` 少一个
                 model 参数，因为模型指针由设施自己给）
frame.tick       当前 pump 挂在 game_engine.dll 导出的 `igInvisibleButton`
                 （`native/agent/hooks.c: pump_fn`），返回 bool 只写 al
"""
from __future__ import annotations

# 与 native/agent/facility.h 的 tc_kind / points.h 的 tc_sig.ret 同值
TC_INT = 1
TC_PTR = 2
TC_VOID = 0

# 与 native/agent/points.h 的 tc_module 同值
MODULE_EXE = 1
MODULE_GAME_ENGINE = 2
MODULE_COMPILE = 3

# 与 native/agent/points.h 的 tc_point_kind 同值
POINT_USER = 0
POINT_FRAME = 1

KIND_LABELS = {
    POINT_USER: "user",
    POINT_FRAME: "frame",
}

# 打印用短名；模块的文件名来自 libs/tc_common.py，这里不重复
MODULE_LABELS = {
    MODULE_EXE: "exe",
    MODULE_GAME_ENGINE: "game_engine",
    MODULE_COMPILE: "compile",
}

SIGNATURES: dict[str, dict] = {
    "sim.parse_state": {
        "module": MODULE_EXE,
        "symbol": r"^parse_state__modelZsave95mongerZsave95monger(_u\d+)?$",
        "args": [TC_PTR, TC_INT, TC_INT, TC_PTR],
        "ret": TC_VOID,
        "copy_bytes": 64,
    },
    "sim.preorder": {
        "module": MODULE_EXE,
        "symbol": r"^preorder__modelZsimulationZpreorder_u8749$",
        "args": [TC_PTR] * 8,
        "ret": TC_VOID,
        "copy_bytes": 64,
    },
    "sim.jit": {
        "module": MODULE_EXE,
        "symbol": r"^jit__modelZsimulationZjitZjit(_u\d+)?$",
        "args": [TC_PTR, TC_INT],
        "ret": TC_VOID,
        "copy_bytes": 32,
    },
    "sim.do": {
        "module": MODULE_EXE,
        "symbol": r"^sim_do__modelZsimulationZcompile95thread(_u\d+)?$",
        "args": [TC_PTR, TC_INT, TC_INT],
        "widths": [8, 1, 8],  # (void* model, u8 command, i64 target)
        "ret": TC_VOID,
        "copy_bytes": 32,
    },
    "sim.gen_source": {
        # 第 1 参是 **sret 输出指针**：函数向 *rcx 写 16 字节，不是入参。
        # copy_bytes=16 指的是这个输出块的字节数，不是参数字节数。
        "module": MODULE_EXE,
        "symbol": r"^generate_source$",
        "args": [TC_PTR] * 10,
        "ret": TC_VOID,
        "copy_bytes": 16,
    },
    "frame.tick": {
        # (const char* id, const void* size, int flags) -> bool；返回是 1 字节，只在 al。
        # 帧点：设施自己接管，靠它每帧拨一次 pump（产品不需要、也不该登记它）。
        "module": MODULE_GAME_ENGINE,
        "kind": POINT_FRAME,
        "export": "igInvisibleButton",
        "args": [TC_PTR, TC_PTR, TC_INT],
        "widths": [8, 8, 4],
        "ret": TC_INT,
        "ret_width": 1,
        "copy_bytes": 64,
    },
}
