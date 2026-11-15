#!python3
"""点表的手写签名表（设计 §4）—— 纯数据，不是逻辑。

必须手写：`nm` 只有名字，`objdump` 只有指令，类型信息两边都没有。签名错一个参数，thunk
就把错的寄存器/栈槽当参数搬进 param_block，游戏侧看到的是内存损坏，不是报错。

字段见 `native/facility/attach/points.h`，只有两条容易读错：

    widths      不是栈槽大小（x64 每槽 8 字节），只喂 tc_sig.width —— capture 默认拷多少
    todo        带它就不进点表；既缺 args/ret 又不带 todo 是表写漏了，生成器点名后退 1

键是**稳定别名**（跨版本不变）：Nim 的 `_u<编号>` 后缀会随游戏更新变，所以在 `symbol`
正则里，不在别名里。

签名出处（真机跑通过的 typedef，别凭记忆改）：sim.* 见 点表生成物 `native/facility/attach/points_gen.c` 与
`call.c` 的同名 `*_fn`；frame.tick 是 game_engine.dll 导出 `igInvisibleButton`，
返回 bool 只写 al；frame.pump 是 EXE 主循环里的一个 void(void) 收尾调用。
"""
from __future__ import annotations

# 与 native/facility/include/facility.h 的 tc_kind / points.h 的 tc_sig.ret 同值
TC_INT = 1
TC_PTR = 2
TC_VOID = 0

# 与 native/facility/attach/points.h 的 tc_module 同值
MODULE_EXE = 1
MODULE_GAME_ENGINE = 2
MODULE_COMPILE = 3

# 与 native/facility/attach/points.h 的 tc_point_kind 同值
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
    # 下面两条是 `call` 成功路径的测试目标（不是业务需求）：序言无 call、无内存、无栈帧，
    # 注入后调它们只可能坏在 thunk 自己身上，不会被被调函数的副作用盖住。
    "sim.rotl": {
        # ROL64(x, n & 63)：`mov %rcx,%rax; mov %edx,%ecx; rol %cl,%rax`（9 字节）——
        # 计数取自 edx，是 4 字节，不是 8。
        "module": MODULE_EXE,
        "symbol": r"^rotl__pureZrandom_u24$",
        "args": [TC_INT, TC_INT],
        "widths": [8, 4],
        "ret": TC_INT,
        "ret_width": 8,
        "copy_bytes": 16,
    },
    "sim.max": {
        # 两个 int64 取大者（11 字节），同样无 call、无内存。
        "module": MODULE_EXE,
        "symbol": r"^max__modelZsave95mongerZcommon_u226$",
        "args": [TC_INT, TC_INT],
        "widths": [8, 8],
        "ret": TC_INT,
        "ret_width": 8,
        "copy_bytes": 16,
    },
    "frame.pump": {
        # void(void)：游戏唯一主循环 `main__main_u1036` 里的一次收尾调用（exe 0x27bf70，
        # 调用点 0x4828a0 在场景分支汇合之后），主菜单与编辑器每帧都到。
        # 它是**唯一每帧必到**的帧来源：frame.tick 挂在编辑器 UI 构建代码上，不进编辑器不触发，
        # 于是主菜单里 pump 不转 —— 产品 tick、跨线程 tc_invoke、退出落盘全停摆。
        "module": MODULE_EXE,
        "kind": POINT_FRAME,
        "symbol": r"^deallocate_textures__presenterZrendererZtextureZtexture(_u\d+)?$",
        "args": [],
        "ret": TC_VOID,
    },
    "frame.tick": {
        # (const char* id, const void* size, int flags) -> bool；返回是 1 字节，只在 al。
        # 帧点：设施自己接管，靠它每帧拨一次 pump（产品不需要、也不该登记它）。
        # 它的 76 个调用点全在 UI 构建代码里、不在帧循环直线上，所以它只是备份来源。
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

# 点是从 SIGNATURES 的键推导出来的：整条删掉一个别名，生成器照样 exit 0，只是少产出一个
# 点，没有任何环节会喊；签名表的其余校验只看得见「还在的那些」。这份清单是唯一记着
# 「这个点该在」的地方 —— 生成器逐条对照，少一条就报错，多出来的（新点）只提示，
# 等人工核实签名后补进来。
REQUIRED_ALIASES: tuple[str, ...] = (
    "frame.pump",
    "frame.tick",
    "sim.do",
    "sim.gen_source",
    "sim.jit",
    "sim.max",
    "sim.parse_state",
    "sim.preorder",
    "sim.rotl",
)
