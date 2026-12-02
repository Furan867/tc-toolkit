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

部署把根 `opt.ini` 的 `[opt] compiler` 设为 `ref`，保留已有的其他设置。到主菜单后可以把它改为 `ours_with_fallback`，并按需将 `exclusive_buses`、`fold_bit_broadcasts`、`division_demand`、`multiply_demand` 设为 `on`。更改在下次编译时读取。下次启动前建议把 `compiler` 改回 `ref`。若 CMake 通过 `LLVMC_ROOT` 等覆盖项选了另一份 LLVM，用 `deploy --llvm <同一构建所用的 LLVM-C.dll> --backup $backup`。

恢复会还原本次部署前的 DLL、LLVM 和根配置。部署前若已有转发层，会恢复到该版本。部署后手动编辑的配置另存在同一备份目录。若 DLL 已被 Steam 或其他工具替换，恢复会报出不匹配的路径。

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
