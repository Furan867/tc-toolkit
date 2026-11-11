<!-- 整体重写，禁止追加。≤80 行。
     一次性结论 → notes/；被复用过的结论 → facts/。具体事实不在这里复制。 -->
# 状态

在追：**hook 基础设施已落地并真机验收**（spec §11 八条全过）。下一个缺口是 **`call` 能力只
有代码、没真机跑过**。

## 架构

一个进程一个产品 dll：产品 handler + 设施（`native/agent`）+ 机制（`native/hook`），编译期静态
链接。设施不认识任何游戏函数名，别名只存在于点表。同一进程只允许一个设施——第二个 dll 会被
loader 在注入前拒掉（实测二次注入后 pump 从 1800 次/秒飙到 24 万次/秒、UI 失去响应）。

## 已落地

- **点表**：八个点。六个业务点（`sim.parse_state` / `preorder` / `jit` / `do` / `gen_source` / `frame.tick`）
  加两个纯函数点（`sim.rotl` / `sim.max`，专作 `call` 的安全目标）。生成器从符号表/导出表 + 手写签名表
  出 `points_gen.c` / `thunks_gen.c`，带 PE 三元组做构建身份。
- **设施**：`facility.c` 装配与状态、`dispatch.c` 三能力通路、`capture.c` 记录、`call.c` 按别名
  发起、`ipc.c` 协议 v2（`points[]`，`points.enable/disable`）。
- **能力**：observe / replace / call；运行期只翻转用位；`tc_point_status_at` 查逐点状态。
- **工具**：`tools/check_hooks.py` 读进程内存判 `HOOKED`/`CLEAN`/`MISMATCH`。
- **旧实现已删**：`hooks.c`（四个写死 detour）、`profile.c`（运行时画像）、`call.c` 的
  `sim_do` 专用路径。

## 真机证据（game_build_id 25294874）

- 注入 `probe_product.dll`：`points=6 bound=3 installed=3 names=frame.tick,sim.parse_state,sim.preorder`
- 六个点的 `check_hooks` 状态：`3 HOOKED，3 CLEAN，0 MISMATCH`
- `frame.tick` 每帧拨 pump：`pump.ticks=26737 stalled=false`
- 两个 replace 点真的被调用：`sim.preorder hits=2`、`sim.parse_state hits=1`
- capture 落盘记录（`capture.jsonl`）：`parse_state` 四个参数 `["0x4b03790a60","0x0","0x0","0x4b03790ac0"]`
  与签名 `1p_2i4_1p` 一致；`preorder` 八个指针；`truncated:false`、`dropped=0`
- 单实例防护：第二次注入被拒（退出码 2、进程内存无变化、面包屑不增行）

## 欠账

- **`call` 已全部真机验**：拒绝路径（`unsupported_target` / `not_callable` / `bad_alias`）+
  成功路径（拿 `sim.rotl`/`sim.max` 两个纯函数点做安全目标，断言 1 rol 1 = 2、max(7,3) = 7、
  `0x8000000000000000,1` → 1、`-1` 解析成 `0xFFFFFFFFFFFFFFFF`）。
  沿途修了两个 bug：`ipc.c` 把 `nargs` 写死成 3、参数用 `strtoll` 解析导致大数饱和。
- 构建身份不匹配被拒（§11-8 后半）只验了「重新生成成功」，没构造过「换一份点表」被拒的场景。
- 面包屑写失败 disarm、单点装不上其余照常：代码有，未构造失败场景。
- spec §12 三条仍未定：无符号表模块的非导出点定位、一个 dll 里多产品的隔离、输出缓冲参数的
  `copy_bytes`（拿不到缓冲长度）。
- **没有使用文档**：新写一个产品只能仿 `native/tests/facility_probe.c` + 读 `facility.h`。

## 其它线

- **热点分析工具**：已落地（ETW + suspend、四表、函数级归因、HTML 集中）。
- **simplexc**：暂停；判据入口 `python simplexc/tools/check.py`。
- **旧 decompile 工具**：等 hook 基础设施稳定后再重写。
