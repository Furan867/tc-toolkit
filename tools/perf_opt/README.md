# tools/perf_opt/

转发层的构建、部署、配置、编译后优化入口。

## 正式 Steam 部署

在运行正式转发层的工具树根目录用 PowerShell 执行。入口从 Steam 登记的库定位 build `25294874`，忽略供私有副本使用的 `TC_GAME_DIR`。请保留备份目录及其 `deployment.json`。

```powershell
py simplexc/tools/build.py hook
if ($LASTEXITCODE -ne 0) { throw 'hook build failed' }
$backup = "tmp/steam-deploy/$(Get-Date -Format yyyyMMdd-HHmmss)"
py tools/perf_opt/steam_deploy.py close
if ($LASTEXITCODE -ne 0) { throw 'Steam game is still running' }
py tools/perf_opt/steam_deploy.py deploy --backup $backup
if ($LASTEXITCODE -ne 0) { throw 'Steam deployment failed' }
py tools/perf_opt/steam_deploy.py start
```

到主菜单后核验。输出会列出游戏 PID、三个已加载 DLL 的路径和各自磁盘文件的 SHA-256。

```powershell
py tools/perf_opt/steam_deploy.py verify "$backup/deployment.json"
```

部署将根 `opt.ini` 的 `[opt] compiler` 设为 `ref`，并关闭 `decoder_dispatch`。若 CMake 通过 `LLVMC_ROOT` 等覆盖项选了另一份 LLVM，用 `deploy --llvm <同一构建所用的 LLVM-C.dll> --backup $backup`。

### 日常切换

建议用 `ref` 进入主菜单。交接记录验证了这条启动流程。归档的 `tmp/real-game-hir/tmp/hook/hook.log` 有 `ours_with_fallback` 成功的编译请求，但缺少冷启动和主菜单标记，无法用它判定当前构建能否直接以自研模式启动。见 [Steam 安装交接](../../docs/notes/2026-12-02-steam-deployment-handoff.md)。

到主菜单后，运行所需的一条命令。新配置在下次编译时生效，可用正常的开板或编辑触发。`four-decoder` 需要先部署包含 `decoder_dispatch` 的普通 hook，启用由部署操作者显式执行。

```powershell
py tools/perf_opt/steam_deploy.py configure four          # 四开基线
py tools/perf_opt/steam_deploy.py configure four-decoder  # 四开 + decoder_dispatch
py tools/perf_opt/steam_deploy.py configure decoder-selection  # 增加选择网络
py tools/perf_opt/steam_deploy.py configure clustered-selection  # 七项基线，关闭本轮两项
py tools/perf_opt/steam_deploy.py configure host-bmi  # 日常档，使用本机支持的 BMI 指令
py tools/perf_opt/steam_deploy.py configure general  # 同时尝试逐位表达式的整字还原
py tools/perf_opt/steam_deploy.py configure ref           # 回原厂编译器
```

两个四开配置都用 `ours_with_fallback` 和 `stdlib=on`。三个配置都关闭旧的机器码改写器 `rewrite`。`configure` 原子更新根 `opt.ini`，保留其他配置和用户注释。受管理键后面的行内注释移到独立一行，因为 Win32 会把行内注释当成配置值的一部分。

`opt.ini` 总是从构建 hook 的工具树读取。`[opt] toolkit_root` 为空时，运行资源也从该工具树读取。已有非空的 `toolkit_root` 时，使用绝对路径，并确保该目录下有与当前构建匹配的 `simplexc/corpus/stdlib_prefix.si`。可以把 `toolkit_root` 清空来使用工具树自带的文件，或在 PowerShell 中把 `$runtimeRoot` 设为 `toolkit_root` 的绝对路径后执行：

```powershell
New-Item -ItemType Directory -Force "$runtimeRoot/simplexc/corpus" | Out-Null
Copy-Item ./simplexc/corpus/stdlib_prefix.si "$runtimeRoot/simplexc/corpus/stdlib_prefix.si"
```

转发层在加载时解析 `toolkit_root`。改动该键后需重启游戏。日志从该目录的 `tmp/hook/hook.log` 读取。`entry_shim.o` 和 `rt_min.o` 在构建时嵌入正式 hook，`assemble.o` 在构建时链接，运行目录无需准备 `simplexc/build/objs`。

### 恢复部署前的文件

恢复会还原本次部署前的 DLL、LLVM 和根配置。部署前若已有转发层，会恢复到该版本。部署后经 `configure` 或手动改动的配置另存在同一备份目录。若 DLL 已被 Steam 或其他工具替换，恢复会报出不匹配的路径。

```powershell
py tools/perf_opt/steam_deploy.py close
if ($LASTEXITCODE -ne 0) { throw 'Steam game is still running' }
py tools/perf_opt/steam_deploy.py restore "$backup/deployment.json"
```

在 Windows 上用 `py -m unittest -v tools.perf_opt.test_steam_deploy` 复跑模拟 Steam 库和 Win32 进程测试。测试进程从本工具树 `tmp/` 启动，需要 PATH 中有 MinGW GCC。

## 原有入口

原有命令行入口为 `python tools/perf_opt/cli.py`。

| 模块 | 职责 |
|---|---|
| `cli.py` | 五个子命令：`status` / `build` / `deploy` / `build-deploy` / `restore` |
| `build.py` | 转调 `simplexc/tools/build.py`（构建定义只有 CMakeLists 一处） |
| `deploy.py` | 拷贝 dll、备份/还原游戏目录的 `compile.dll`、状态查询 |
| `config.py` | `opt.ini` 的模板与部署侧读写（**不改** `tools/freq/` 那一半） |
| `rewrite.py` | 编译后优化的**唯一入口**（C 壳的 `OPT_SCRIPT` 指向它） |
| `optimizer/` | 改写器本体：`core.py`（解析/规则/重定位）、`analyze.py`（冗余统计） |
| `format_si.py` | 离线格式化捕获的 `.si`（**编译路径不调用**：捕获产物必须保真） |

**依赖规则**：

- `optimizer/*` 只 import 标准库与 `libs.hook_log`；**不许** import `tools.*`，也不许回头 import `rewrite`/`cli`。
- 编译后优化是**可删单元**：移走 `rewrite.py` + `optimizer/` + 去掉 `native/compile/processor_rewrite.c` 的注册，编译仍能过。
