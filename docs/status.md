<!-- 整体重写，禁止追加。≤80 行。
     一次性结论 → notes/；被复用过的结论 → facts/。具体事实不在这里复制。 -->
# 状态

在追：**v5 架构（产品 = 编译期常量）代码已全部落地并通过离线判据**，下一步是 **真机验收**。

## 架构（v5）

设施是**宿主**，产品是**一份编译期常量**（`TC_PRODUCTS` 宏展开产品表 + `DllMain` + 锚点引用）。
产品只依赖 `facility.h` 一个头，链 `-ltc_facility` 静态库；设施静态库 PUBLIC 传递
`native_hook` / `native_forward`。

产品拿到的唯一句柄是 `tc_product*`——**静态令牌，永不释放**。点 / verb / post / invoke 全经它
作用域化（owner-scoped claim）。**一个 dll 可以有多个产品**；一个点只能一个产品 claim。

## 已落地

- **公开接口**：`native/agent/facility.h`（132 行）。六条不变式里最值钱的两条：claim 只在启动期、
  之后表冻结（热路径只读不可变数据 + 一个 `active` 位，不用锁）；`stop` 分两段（`disable` 立刻
  返回不阻塞 IPC，产品 `stop` 延迟到在途计数归零）。
- **启动 14 步**（`facility.c`）：PE 三元组 → 复制 cfg → capture_init → pump_init（含 worker）→
  ipc_pipe_open（失败则一个 hook 都不装）→ 逐产品 `start`（唯一 claim 窗口）→ 设施自绑 `frame.tick`
  → 冻结 → 装 detour → bind → 算点状态 → ipc_thread_start → READY → 逐产品 `ready(ok)`。
- **线程模型**：pump 队列（主线程，`tc_invoke` 的执行地）与 worker 队列（后台，`tc_post`）是两个
  独立数组，各 64 有界。handler 与 `tc_post` 任务都计入**每产品**在途计数。
- **每帧**：`frame_handler` 依次做「推进延迟 stop → 拨 pump → 按产品表序调 `tick`（只对 active
  且 `needs` 含 `TC_NEED_FRAME` 的）→ 放行原实现」。
- **退出**：`TC_PRODUCTS` 展开的 `DllMain` 在 `DLL_PROCESS_DETACH` 调 `tc_facility_detach`
  （先 `capture.flush` 再 `capture_shutdown` —— 后者只拆环不写盘）。
- **点表护栏**：`signatures.py` 的 `REQUIRED_ALIASES` 与 `SIGNATURES` 双向校验。
  少一条就报错并拒绝产出；多出只提示（新增点要人确认签名）。
- **IPC 协议 v3**：`points[]` 带 `owner`；新增 `products` / `product.disable` / `product.enable` /
  `capture.flush`；`agent.stop` 移除。`points.enable/disable` 改成翻**产品级** `active`。
- **删除**：`agent.c`（入口并入 `facility.c`）、`g_gate` 与 `agent_pump_gate_enter/leave`、v2 的
  `tc_attach` / `tc_call_new` 系列、画像机制（`agent.profile`）。

## 判据（离线，已过）

```sh
cmake -S native -B <dir> -G Ninja && cmake --build <dir>      # 20/20，零警告
cmake --build <dir> --target thunk_abi_test call_api_test tc_ring_test
thunk_abi_test → ALL PASS     call_api_test → ok     tc_ring_test → ring_test OK
```

产品 dll 的构建形态已验：`probe_product.dll` 与 `dual_product.dll`（一 dll 两个产品，验 §14-4/5/7/8）
都只列自己的源文件 + 链 `-ltc_facility`，导出表恰是 `tc_facility_main` + `tc_products`，
`SendInput`/`SetForegroundWindow`/`ShowWindow`/`PostMessage` 一个都没有。

## 欠账

- **真机验收未做**：v5 全部判据都是离线的。§14 十条里只有第 4~8 条（disable 隔离、双产品 tick 序、
  `tc_invoke` 三条线程路径、`tc_post` 确实非主线程、`stop` 确实延迟）真机能验，
  验证件 `dual_product.dll` 已就绪。
- **loader 线程恢复的修法未真机验**：改成单一 `done:` 出口 + 按 1 次恢复 + `ResumeThread`
  返回值检查。离线只能核路径，真机卡死过一次（80/81 线程停在 Suspended）。
- **spec §14-6 已知缺口**：`tc_invoke` 在 handler 内被调时会自等——启动第 1 步用
  `GetWindowThreadProcessId` 取主线程 id 补上了主要窗口，但「主窗口还没创建」那一刻仍回 `TC_ERR_PHASE`。
- **§15 限制照旧**：一个点一个产品；装失败的点不能事后启用；capture/pump/worker/IPC 是进程级单例；
  装 hook 必须在全线程暂停窗口内；`g_busy` 全进程单飞。
- **没有使用文档**：新写一个产品只能仿 `native/tests/facility_probe.c` + 读 `facility.h`。

## 其它线

- **旧实现已删干净**：`hooks.c`、`profile.c`、`agent.c`。
- **热点分析工具**：已落地（ETW + suspend、四表、函数级归因、HTML 集中）。
- **simplexc**：暂停；判据入口 `python simplexc/tools/check.py`。
- **旧 decompile 工具**：等 hook 基础设施稳定后再重写。
