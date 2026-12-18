# 玄铁 (XuanTie) v1.0-rc.6

第六个候选版。本版集中交付 2026-11-20 至 2026-12-18 期间合入的编译器/运行时性能与语义修复、C ABI 导出、字节视图与错误处理增强，以及发布设施收敛；铸造厂 IDE 自本版起迁出至独立仓库 **XuanTie-Foundry**，语言发行包不再内置 IDE 安装器。

**下载**（由 GitHub Actions 多平台流水线自动构建；发行包同时在雨云 ROS 提供国内直链）

- `xuantie_v1.0-rc.6_windows_amd64.tar.gz` — Windows 绿色包（自带 clang/MinGW，解压即可用 `xtc`）
- `xuantie_v1.0-rc.6_linux_x86_64.tar.gz` — Linux 绿色包（需系统 clang；见包内 README）
- `xuantie_v1.0-rc.6_darwin_arm64.tar.gz` — macOS（Apple Silicon）绿色包
- `xuantie_v1.0-rc.6_linux_arm64.tar.gz` / `xuantie_v1.0-rc.6_windows_arm64.tar.gz` — ARM64 绿色包（win-arm64 需自备 clang）
- `xuantie_v1.0-rc.6_windows_amd64_setup.exe` — Windows AMD64 安装器（Inno Setup，含 `xtc`/`tiepm`/`xt_lsp`/VSCode 插件；可选加入 PATH）
- 铸造厂 IDE 已迁至 [XuanTie-Foundry](https://github.com/MARKJY-China/XuanTie-Foundry)，独立发版；**本版语言发行包与 Release 不再附带铸造厂安装器**。

## 升级方式

- 默认通道：`xtc 升级`（读 `latest.json`；预发布阶段本 RC 会更新该清单）
- 明确选择通道：`xtc 升级 --通道 stable` / `xtc 升级 --通道 dev`
- 钉版本 / 回滚：`xtc 升级 --版本 v1.0-rc.6`（或更旧 tag）
- 手动：下载对应平台 tar.gz 解压覆盖；升级后 `xtc -V` 应显示 `版本 + 通道 + 提交`
- 发布后 `latest.json` 的 `channel`/`version`/`commit` 与本 tag 一致

## 变更

### 语言与编译器

- **系统运行时 API 全部内建**：`系统.取环境变量/取当前目录/取程序路径/取临时目录/读标准输入/步进调度/码点转字` 等由 runtime 直接内建（旧 `外 函` 同名声明保持兼容）；配合 #203 的 `系统.参数个数/取参数/取参数值/有参数?`、`文件.信息/是文件?/是目录?`，用户代码与官方库不再需要手写底层 runtime FFI。
- **小数数组与数值快路径**：新增 `小数数组` 连续 double 存储、静态下标 load/store 与追加不装箱；显式 `设 x: 整` 局部/全局变量 raw 化；FFT4096 标准跑分改用 C 内核（约 45µs），另保留纯 XTC 实现作对照；新增 `/benchmark` 性能对比页与 Go/Rust/Vix 对照。
- **`产出` 表达式**：表达式形态的 `尝试`/`捕捉` 块可用 `产出 表达式` 提前返回结果（嵌套函数/语句位置等非法用法编译期报错）。
- **C ABI（#164）**：`公 函 ...: 类型 为 "xt_xxx"` 导出别名，库模式生成 C ABI wrapper；`--emit-header` 生成 `.h`；内部符号改 ASCII `__xt_cabi_*` 并新增 Windows/Linux C ABI CI 门禁。
- **错误处理与诊断**：数值返回注解实际返回空时明确报错；拒绝 `结果` 容器直接参与算术；`设 x.方法` 只报一条可执行诊断；模块别名与变量撞名、字段/方法与内置成员同名（#171）在声明点报错；W006 不再对 POSIX 绝对路径告警；修复浮点表达式循环逐轮对象引用泄漏（#177）；补齐解释器/编译器/渲染/UI 缺漏缺陷批（#181–#185、#197、#199、#201、#202）。
- **LSP**：中文路径下同目录引入误报修复；函数返回类型推断与外部函数成员补全；内置成员同名实时诊断；W006 规则同步。

### 运行时与官方库

- **字节集与字节视图**：新增 `字节预置(n)` 与零拷贝 `字节视图`（`.长度/.字节数`、取/写字节、小端读写；源缓冲 `追加/清空/扩容` 后旧视图访问明确报错）；修复 `字节(0)` 扩容段错误，补齐 `追加字节集`/`清空`/小端读写语义。
- **字符串语义（#172）**：`.长度` 改为按**字符**计数（与 `.字符数` 同值），字节数改用 `.字节数`；数组/字典/字节集 `.长度` 不变。
- **FFT / 渲染**：新增 C 内核 `xt_fft4096_f64`；逐帧截图内存泄漏修复（#204，macOS 隐藏窗口不再启用 4x MSAA 离屏 resolve）；重置字体池/纹理池/截图缓冲修复。
- **官方库随包版本**：渲染 1.3.14、UI 1.8.3、HTTP 1.2.0、字符流 0.1.1、路径 1.0.2、结构 1.0.1、数组 1.1.0、文本 1.0.1（以各 `tiepm.toml` 与包内说明为准）。

### 工具链与发行设施

- **dev 通道**：滚动构建仅编译器/运行时路径触发（`tools/dev-scope.mjs` 为唯一真源）；dev 版本命名统一为 `v<下一个待发布版本>-dev.<N>`；dev Release 自动附「对比 Latest」变更摘要（编译器/运行时入正条，其余归入「其他改动」）；MANIFEST 区分构建期补丁与真实 dirty。
- **发布**：Windows AMD64 安装器（Inno Setup）随 tag 构建；`xt_lsp` 强制入包；`release.yml` 汇总五平台语言包并校验指纹/版本后写 `latest.json`；新增 C ABI、字符流 pty、中文 TEMP `执()` 等门禁。
- **仓库拆分**：铸造厂 IDE 迁出至独立仓库 [XuanTie-Foundry](https://github.com/MARKJY-China/XuanTie-Foundry)，本仓库删除 `ide/` 并在 `.gitignore` 排除；语言发布不再构建/上传 Foundry 产物；dev/rc 发布说明与 CI 同步清理。

### 文档

- 新增 Python 式正式语言参考与版本标注规范；`GUIDE` 统一「帧缓冲像素」术语；新增 C ABI 互操作指南；数组/字典/系统/文件/字节等文档同步新 API 与语义；dev/rc/stable 发布说明随发布流程更新。

## 已知问题

- 本版为候选版（RC），不承诺生产稳定性；升级前请备份当前安装目录。
- 本版语言发行包**不含铸造厂 IDE**；如需 IDE 请从 [XuanTie-Foundry](https://github.com/MARKJY-China/XuanTie-Foundry) 获取独立安装包（当前 dev 版 `v1.0.0-dev.4`），其版本史与发行说明见该仓库 `versionLog.md`。
- Windows 上 `cmd` 内建命令/旧程序的输出编码仍可能跟随系统 ANSI 代码页；需要 UTF-8 时使用会输出 UTF-8 的程序或自行转码。
- Windows 字符流 TUI 的真实交互需在 Windows Terminal 手工验收；CI 只覆盖编译与非交互路径。
- macOS 隐藏窗口/离屏截图的 MSAA 内存修复在 Windows 实测通过，macOS 真机复测仍建议按 #204 记录执行。
- dev 通道包不签名、不公证；本 RC 的安装器签名/公证状态以 Release 附件说明为准。

## 校验

- 构建提交：以本 tag 的 `MANIFEST.txt` 中 `提交:` 行为准（必须等于 tag 指向提交；`release.yml` 发布前硬校验）。
- 包内 `MANIFEST.txt` 记录编译器与自举链各级 md5、对应提交哈希、包内全部文件 md5；`xtc -h` 可打印「编译器自述」段。
- 各平台 sha256 / size 见 `latest.json` 的 `assets.<平台>`。

## 通道说明

- **stable**：默认通道，`latest.json`（`channel=stable`）由 stable/hotfix 独占；低频、只收 soak 过的版本。
- **hotfix**：P0 热修短分支（从 `stable` 切出，修完回合 `stable` 并同步 `master`），发布时复用 stable 通道与 `latest.json`。
- **rc**：`master` 打的候选版；预发布阶段写入 `latest.json`，v1.0.0 起只写 `latest-rc.json`。
- **dev**：`develop` 滚动构建，prerelease tag `dev` + `latest-dev.json`；不签名、不保证稳定。

## 贡献者致谢

- 感谢参与 #164/#171/#172/#173–#177/#181–#185/#197/#199/#201–#204 与 C ABI、字节视图、FFT、字符流、渲染/UI 测试的贡献者；详见提交历史与 GitHub Release 自动差异。

---
<sub><span style="color:#999">最后更新：2026-12-18</span></sub>
