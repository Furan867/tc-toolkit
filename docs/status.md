<!-- 整体重写，禁止追加。≤80 行。
     一次性结论 → notes/；被复用过的结论 → facts/。具体事实不在这里复制。 -->
# 状态

在追：**v5 架构已落地并真机验收**（spec §14 十条里九条验过）。下一个缺口是**compiler 路线**
（`simplexc`），hook 设施这边只剩已登记的欠账。

## 架构（v5）

设施是**宿主**，产品是**编译期常量**（`TC_PRODUCTS` 展开产品表 + `DllMain` + 锚点引用）。
产品只依赖 `facility.h`，链 `-ltc_facility`；设施静态库 PUBLIC 传递 `native_hook` /
`native_forward`。产品拿到的唯一句柄是 `tc_product*`（静态令牌，永不释放），点 / verb /
post / invoke 全经它作用域化。

## 已落地

- **公开接口**：`native/facility/include/facility.h`。两条最值钱的不变式：claim 只在启动期、之后只翻
  `active` 位（热路径无锁）；`stop` 分两段（`disable` 立刻返回，产品 `stop` 延迟到在途归零）。
- **启动 14 步**：PE 三元组 → cfg → capture → pump（含 worker）→ 管道 → 产品 start（唯一 claim
  窗口）→ 自绑 `frame.tick` → 关 claim 窗口 → 装 detour → bind → 算点状态 → **冻结点表** →
  READY → 逐产品 `ready(ok)`。
- **每帧**：推进延迟 stop → 拨 pump → 按产品表序调 `tick` → 放行原实现。
- **退出**：`DllMain` 的 `DLL_PROCESS_DETACH` 调 `tc_facility_detach`（先 flush 再 shutdown）。
- **IPC v3**：`points[]` 带 `owner`；`products` / `product.enable|disable` / `capture.flush`。

## 判据（全部真跑过）

```sh
cmake -S native -B <dir> -G Ninja && cmake --build <dir>     # 零警告
thunk_abi_test       → ALL PASS      call_api_test     → ok
tc_ring_test         → ring_test OK  dispatch_disable_test → ok
```

`dispatch_disable_test` 是 §14-4 的判据：真机拿不到稳定触发源（点表里除 `frame.tick` 外
全是编译路径上的函数，不改电路就不调），所以直接验「`set_enabled(0)` → `bypass` →
handler 跳过、原实现照跑」这条确定性链路。

## 真机证据（game_build_id 25294874，`--exe` 注入）

- `installed=3`，产品 `alpha`/`beta` 都 `running`、`points_live=1`、`points_failed=0`
- pump 稳定 1100~1250 次/秒；`Suspended=0/47`
- §14-5：`tick` 先 `alpha` 后 `beta`，同帧同 `now`，同线程（主线程）
- §14-7：`tc_post` 任务跑在 worker 线程，与 tick 的线程 id 不同；run 序 = commit 序
- §14-8：`disable` 即刻返回；`stop` 延后到下一帧；该产品的 tick 行立即停
- §14-6：`tc_invoke` 从 IPC 线程成功（`sim.rotl(1,1)=2`、`(0x8000000000000000,1)=1`、
  `sim.max(7,3)=7`、`max(-1,-2)=-1`），三条拒绝路径全对

## 这轮真机暴露并修掉的 bug

1. `desc.tick` 全仓零调用点 —— 产品声明了从不执行（§14-5 必失败）
2. `agent_capture_shutdown` 无调用者 —— 进程退出不落盘（§10 要求两个时点）
3. `product.disable` 只翻产品 active，不通知 dispatch —— handler 照跑
4. `tc_dispatch_invoke` 把 i64 返回值一律掩到 32 位（`max(-1,-2)` 返回 `4294967295`）
5. `tc_dispatch_freeze` 排在 bind 之前 —— 每个点都在 bind 处回滚成 FAILED
6. loader `CreateProcessA` 的 `lpCurrentDirectory` 传 NULL —— 游戏继承 loader 的 cwd，
   崩在 `initialize.nim(219) Level files not found`
7. `--exe` 注入时 `main_tid=0` 且无人补写 —— `tc_invoke` 永远回 `TC_ERR_PHASE`

## 欠账

- **`--dll`（注入运行中的游戏）仍有 15 秒白等**：全线程暂停期间远程线程退出要拿 loader 锁，
  锁被暂停的线程持有。已改成「15 秒后查面包屑，写了就算成功」，但根治要让设施自己在第
  9/10 步周围暂停/恢复线程 —— 那要改 spec §15-5（现在写的是「loader 保证」）。
- **`frame.tick` 只在编辑器界面被调**：主菜单里 pump 完全不转。spec §15-6 把
  `frame.tick` 当 pump 的唯一驱动源，这个假设不成立，需要再找一个每帧必调的点。
- **§14-9 无适用对象**：只有测试产品（`probe_product` / `dual_product*`），它们按要求就是
  会出现别名。
- **§14-10 后半未构造**：`build_mismatch` 只验了「重新生成成功」，没构造过换点表被拒。
- **没有使用文档**：新写产品只能仿 `native/tests/dual_product.c` + 读 `facility.h`。

## 其它线

- **热点分析工具**：已落地（ETW + suspend、四表、函数级归因、HTML 集中）。
- **simplexc**：暂停；判据入口 `python simplexc/tools/check.py`。
- **旧 decompile 工具**：等 hook 基础设施稳定后再重写。
