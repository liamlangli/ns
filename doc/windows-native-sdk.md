# Windows x64 原生 SDK 验证记录

测试版本基于 `v0.1-266-g387819e-dirty`（含 P2/P4 链接器边界修复、C 单元测试与第三方许可补全），基线为 `v0.1-259-gea5f491`。只在隔离副本中执行 dry run，未上传或更改正式版本。构建和执行环境是 Apple Silicon 主机上的 Linux amd64 容器及 Wine。以下时间只用于同环境比较。

## 构建与执行

| 阶段 | SDK ZIP 字节 | 解压字节 | 游戏构建总计 ms | emit_executable ms | 游戏 EXE 字节 |
| --- | ---: | ---: | ---: | ---: | ---: |
| P0 已发布基线 | 81,953,109 | 250,072,093 | 2337 | 1931 | 2,810,368 |
| P1 依赖闭包 | 65,079,303 | 172,627,273 | 2342 | 1905 | 2,810,368 |
| P2 COFF + Clang 驱动 | 未单独打包 | 未单独打包 | 1074 | 652 | 2,798,080 |
| P3 直接调用 LLD | 45,819,268 | 111,796,917 | 822 | 392 | 2,798,080 |
| P4 内置链接器 | 未单独打包 | 未单独打包 | 518 | 106 | 1,922,048 |
| P5 干净发布构建 | 17,539,337 | 34,719,664 | 889 | 109 | 1,923,584 |

P1、P3 使用实验目录的 zip 压缩，P0、P5 使用发布脚本的核心包（P5 含补全后的 MinGW-w64 与 MSYS2 运行库第三方许可）。游戏数据来自同一份《逃离落日港》副本的单次强制构建。总时间取自 `ns build --force --profile native`，emit_executable 包含 AMD64 生成、对象写入和链接。容器负载和文件缓存影响读数。此前 `v0.1-265-g03cff91` 在 P5 干净构建得到 17,387,223 字节 ZIP、34,344,947 字节解压体积，以及 1099 ms / 140 ms / 1,922,048 字节（另一次测试 920 ms / 115 ms / 1,923,584 字节）。

原生探针 EXE 从 143,360 降到 58,368 字节，直接启动和 `ns run --require-native` 均输出预期字符串并返回 37。扩展探针覆盖 SIMD、六参数函数、1500 次连续赋值的大栈帧、线程任务、文件读写、结构体与结构体数组、全局初始化顺序、捕获闭包回调，以及 `compress`、`io`（WIC PNG 编解码往返）、`audio`、`sono` 原生静态链接与 FFI 调用，返回 23。测试项目位于含中文和空格的目录。Windows 窄字符路径在当前代码页无法表示时尝试短路径，未覆盖所有卷配置和 Unicode 参数。

微基准以 7 为初值，循环五百万次，调用六参数函数计算 `((x + i + 3 + 5) * 11 + 13) % 100003`。用 os_time_ms 在进程内计时，新旧 EXE 交替运行五次，校验值均为 16559。旧版 35、34、34、35、35 ms，新版 33、33、36、33、34 ms。该数据不能推断 DX12 帧率。

## 实现范围

- COFF 直接写入指令、符号、字符串、CRT 初始化器、重定位与展开信息。Windows 函数以 RBP 标定动态栈帧，非易失寄存器的保存位置记录在展开表中。
- PE 链接器处理当前 SDK 使用的 AMD64 COFF 子集。它按需抽取 ar 成员，解析具名短导入（大小写不敏感合并同 DLL 描述符），支持 COMMON 符号、任意节 `IMAGE_REL_AMD64_SECREL` 及 `ABSOLUTE` 忽略重定位，构建 IAT、TLS、异常表、ASLR 重定位和 NX 标志，保留 64 MiB 栈，优先使用 `mainCRTStartup` 并在独立链接时回退 `main`。没有实现任意 MSVC 对象、完整 COMDAT 选择、序号导入或任意第三方 DLL 的自动分发。
- 构建 SDK 的容器仍使用 LLVM-MinGW。用户包没有 Clang、LLD、LLVM DLL 或 share/llvm。`lib/win64` 保留预编译的 MinGW CRT、系统导入库、compiler-rt builtins、unwind 以及上游 `LICENSE.TXT`、`COPYING.MinGW-w64.txt`、`COPYING.MinGW-w64-runtime.txt`；`share/licenses/` 携带 bundled DLL 对应的 `dlfcn`、`libffi`、`openssl`、`readline`、`termcap`、`zlib` 许可（`sqlite3` 为公共领域且 MSYS2 包未提供独立许可目录）。移除 builtins 的对照测试报缺少 `___chkstk_ms`。
- P3 测量的是已固定版本的动态 LLD，其导入表直接依赖 libLLVM-19.dll。未另行编译静态 COFF-only LLD。P4 已能独立输出 EXE，因此没有将 LLD 放回默认包。
- 对照实验可在独立 SDK 副本中运行 `python3 scripts/release/windows_sdk.py --stage <llvm-mingw.zip> <sdk>/share/llvm clang`，然后分别设置 NS_WIN_LEGACY_ASM=1、NS_WIN_CLANG=1 或 NS_WIN_LLD=1 并强制重建。默认路径不会下载工具或回退解释执行。

## 复验与发布限制

在独立克隆中运行以下命令。审核脚本默认输出每个 ZIP 成员的压缩字节、原始字节、名称和直接导入，包含延迟导入。verify 检查 SHA-256、十进制 20 MB / 40 MB 上限及 SDK 二进制依赖。

```sh
sh scripts/release.sh --dry-run windows-x86_64
zip=bin/release/$(git describe --tags --always --dirty)/ns-core-windows-x86_64.zip
python3 scripts/release/windows_sdk.py "$zip"
python3 scripts/release/windows_sdk.py --verify "$zip"
python3 test/ns_windows_native_test.py /path/to/unpacked/sdk
python3 test/ns_bundle_safety_test.py bin/ns
```

本次干跑 ZIP（`ns-core-windows-x86_64.zip`）的 SHA-256 为 `7fa1f6985467291e2083eb1eab0419b3aae06ac31dc6392c3365f394b3115d11`。重新打包的时间戳可能不同。

macOS 的 `ns_coff_test`、`ns_pe_link_test`、`ns_compile_test`、`ns_ssa_test`、Wasm 运行时/UI/世界测试及 `ns_bundle_safety_test.py` 通过（注：沙盒内并行执行 `nscode/ns_lens` 套件时 `vcs_test.ns` 因 Git 临时目录权限失败）。Wine 下通过 SDK 版本、帮助、native/wasm 检查、扩展原生探针构建与执行、模块测试、Wasm 构建及本地服务器测试。安装脚本和升级命令已加入旧目录检查，尚未实际覆盖升级 Windows 安装。

游戏的 native/wasm 检查与原生构建通过。严格运行日志确认启动了 native.exe。Wine 注册 windowscodecs.dll 后，LLD 和内置链接器的产物均报告没有 DX12 窗口并在加载 assets/data/interiors/interiors_std.webp 时中止。尚需无开发环境的 Windows x64 真机验收升级、图像解码、地形、首帧、光影、相机、跨区流送和最低 144 FPS。未达到完整发布条件。
