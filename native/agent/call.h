/* 主线程调用通道：按别名向点表里的任意点发起一次调用。
 *
 * 为什么要绕：原函数是游戏代码，碰的是关卡/仿真状态，那些状态只在主线程被读改写
 * （dispatch.h 里 `tc_call_invoke 只能在游戏主线程调`）。所以发起方（IPC 线程）只把
 * 任务 post 给 pump，真正执行发生在 pump tick 里；本文件负责排队、等待与错误归因。
 */
#ifndef AGENT_CALL_H
#define AGENT_CALL_H

#include <stdint.h>

/* 错误码要能回答「是谁不对」，所以不合并：别名不存在与别名存在但调不了是两件事，而
 * pump 没装与 pump 停摆对调用方的含义也不同（前者没人执行，后者执行到一半不动了）。 */
typedef enum {
    AGENT_CALL_OK = 0,
    AGENT_CALL_BAD_ALIAS,    /* 点表里没这个别名，或 nargs 超过签名 argc */
    AGENT_CALL_NOT_CALLABLE, /* 有别名但没有原入口：模块没加载 / 序言不符 / 没绑上 */
    AGENT_CALL_PUMP_MISSING, /* 帧点没装上：任务投出去也没人执行 */
    AGENT_CALL_PUMP_STALLED, /* 投出去之后帧停了 */
    AGENT_CALL_BUSY,         /* 已有一次在途 */
    AGENT_CALL_TIMEOUT,      /* 超时 */
} agent_call_err;

/* 发起一次调用并等结果。args/nargs 是实参，按别名签名逐槽填（nargs <= argc，少的槽按 0
 * 传）；timeout_ms 是整个等待的总预算，0 = 默认 10 s。ret 可为 NULL；非 NULL 时写回返回值
 * （void 点恒 0）。
 *
 * 一次只允许一个在途调用：第二次立刻回 AGENT_CALL_BUSY，不排队 —— 排队会让「谁在等它」
 * 变成两个人都以为对方会收结果。
 *
 * 超时/停摆之后那条任务可能还在队列里，之后某一帧照样会执行（并释放它自己的 tc_call）。
 * 这里不撤销它：运行期没有「从队列里摘一条」的机制，而撤销了也不知道原函数是不是已经
 * 进去了一半。调用方要做的是一旦拿到非 OK 就不要再假定游戏状态。 */
agent_call_err agent_call_submit(const char* alias, const uint64_t* args, unsigned nargs,
                                 unsigned timeout_ms, uint64_t* ret);

#endif /* AGENT_CALL_H */
