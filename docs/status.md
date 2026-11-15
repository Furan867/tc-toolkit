<!-- 整体重写，禁止追加。≤80 行。
     一次性结论 → notes/；被复用过的结论 → facts/。具体事实不在这里复制。 -->
# 状态

在追：**设施 v6 重组已落地**（八步全提交，`check.py` 六步全绿）。下一步是**真机验收**
这一轮的改动，之后再回 compiler 路线（`simplexc`）。

## 架构（v6）

设施是**宿主**，产品是**编译期常量**（`TC_PRODUCTS` 展开产品表 + `DllMain` + 锚点）。
对外头按读者分四个：`facility.h`（产品 C）、`facility.hh`（产品 C++）、
`facility_host.h`（宿主/loader）、`facility_wire.h`（外部程序）。
产品拿到的唯一句柄是 `tc_product*`（静态令牌，永不释放）。

设计：`docs/specs/2026-11-15-facility-v6-design.md`。架构结论：
`docs/notes/2026-11-15-architecture-conclusions.md`（旧 spec 与之冲突处以结论为准）。

## 已落地

- **目录按功能分组**：`native/facility/{include,core,attach,invoke,worker,capture,control,lifecycle}`。
  依赖方向由 `tools/check_deps.py` 判定，违规非 0 退出。
- **产品可用 C++ 写**：`facility.hh` 提供 `std::function` 回调、类型安全的 `arg_ptr`、
  闭包式 `post`、`Desc` 工厂。回调靠 64 个预生成 thunk 分派（不能运行期造函数指针）。
- **设施内部 C++23**；`hook/` `forward/` `loader/` 与生成物保持 C。
- **语言标准**：C17 / C++23，`-Wall -Werror` 全局。
- **调用游戏函数只走外部协议**：产品侧的 `tc_invoke` 已删，内部改走 `tc_call_submit`。
- **每帧驱动点**：`frame.pump`（`deallocate_textures`，exe RVA 0x27bf70）取代只在编辑器
  触发的 `frame.tick`，两者并存且加同帧守卫。
- **退出**：`DllMain` 的 `DLL_PROCESS_DETACH` 调 `tc_facility_detach`（先 flush）。

## 判据（一条命令）

```sh
python native/tools/check.py          # build/test/gen/deps/opt/lint，六步
python native/tools/check.py --self-test
```

实测：6 PASS / 0 FAIL / 0 SKIP；7 个测试全绿；34 文件 lint 0 失败；
`check_deps` 37 条目录边无违规；两个独立构建目录产物逐字节相同。

`opt` 步单独验 `-O2` 下导出符号不消失 —— C++ 转写引入过的静默失败，常规构建查不出来。

## 待真机验收（本轮改动全部只验过离线）

- 注入 `dual_product.dll`：两产品 `claim=0` + `ready ok=1`
- 主菜单里 `pump.ticks` 增长（`frame.pump` 的核心价值）
- 外部 `call sim.rotl --args 1,1` 返回 `2`
- `tc_loader --exe` 的路径**必须用反斜杠**：正斜杠会让工作目录静默降级为 NULL，
  游戏启动即 fatal 而 loader 退出码仍是 0（本轮踩过）

## 欠账

- **worker 线程无人收尾**：`agent_worker_shutdown` 零调用者。`tc_facility_detach` 有意
  只做 capture flush（DETACH 路径上等线程会死锁）。拆 `pump.c` 前就是这样。
- **四个零调用者函数**：`agent_pump_queued`、`agent_worker_queued`、
  `tc_facility_point_count`、`tc_facility_config`。
- **`--dll`（注入运行中的游戏）有 15 秒白等**：全线程暂停期间远程线程退出要拿 loader 锁。
- **协议版本不匹配时响应读不到**：`ipc.c` 发完 `protocol_mismatch` 帧就断管道，
  未读字节被丢。
- **`build_mismatch` 没构造过**：只验了「重跑生成器成功」。
- **`repos/tc-modloader` 的对照没落地**：链式拦截、运行期加载产品都撤回了，
  但它的 `mod.json` 清单与崩溃署名机制没吸收。

## 其它线

- **热点分析工具**：已落地（ETW + suspend、四表、函数级归因、HTML 集中）。
- **simplexc**：暂停；判据入口 `python simplexc/tools/check.py`。
- **旧 decompile 工具**：等 hook 基础设施稳定后再重写。
