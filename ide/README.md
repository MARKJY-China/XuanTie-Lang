# 玄铁铸造厂(ide/)

玄铁语言官方 IDE。Tauri 2 壳 + Monaco + xt_lsp + xterm.js。
终态(见根 readme「大致计划」v2.0.0)是用玄铁自己的渲染/UI 库自写 IDE;本目录是
那条路成熟之前用成熟技术栈先落地的"壳"。

对标库版本说明:本子工程当前 **v1.0.0-dev.3**,对标玄铁 v1.0-rc.6 线工具链(NUI v0.2.0 / LVGL v9.6.0)。

**安装包更新/覆盖模式**:自定义安装包模板为 `src-tauri/nsis/installer.nsi`。检测到本机已装更旧版本时进入更新模式,只询问「是否立即更新到 vX」;已装相同/更新版本时进入覆盖模式(不卸载、直接覆盖同一目录),只询问「是否用当前安装包 vX 覆盖安装到同一目录」;两种模式都不再展示卸载/重装/安装目录/开始菜单/完成页。确认后若铸造厂正在运行,会先弹「未保存内容可能丢失」提示,确认后自动关闭铸造厂并等待退出再安装;取消则退出安装并保留运行中的铸造厂。`/UPDATE`、`/P`、`/S` 不弹确认窗(兼容 updater/静默部署)。

## v0.4.0 功能

- **智器对话(AI)**:官方通道(社区代理)/ 自定义提供商直连双通道,SSE 流式、思考折叠、
  引用徽章、用量统计(缓存命中)、会话按工程持久化;**图片/视频多模态**(两种模式均支持);
  流中断三层恢复(适配器非流式降级补全、「继续」按钮、反馈链路与作者联系方式);
  上下文自动压缩(阈值按模型上下文配置,`/compact` 手动触发)、玄铁基础认知注入
  (社区后台可编辑,离线回退内置)、工程指令(AGENTS.md)自动携带。
- **Agent 模式(DSH 内核)**:读写工程文件、执行命令(审批三模式 + 命令白名单)、
  web_search / web_fetch / web_render(隐藏 WebView2 无头渲染)、docs_search(块返回)、
  example_search(文档代码块示例)、check_code(临时文件编译校验,不落工程根)、
  write_file 落盘后自动 `xtc -jc` 检查;AI 文件访问三态权限(禁止/询问/允许)。
- **环境自检**:打开工程后台校验本地工具链与基础语义,状态栏徽标(橙/红/绿,通过后
  5 分钟自动隐藏)、双击开 CI 式控制台(逐行实时日志);结果注入 AI 环境快照。
- **玄铁语言服务**:补全(拼音筛选,含多音字)、悬停、Ctrl+点击 / F12 跳定义、大纲
  (含静态兜底)、实时诊断 + 保存级语义诊断;Monaco 全中文界面(nls shim)。
- **文件树**:眼睛三态显示(build 目录豁免)、Ctrl/Shift 多选与框选、右键复制路径 /
  「添加到对话」(多选批量)、空白区新建。
- **编辑器与交互**:选中浮层(编辑 Ctrl+I / 添加到对话 Ctrl+U)、终端/构建输出/问题面板
  一键「添加到对话」、亮暗主题、字号与整窗缩放、文件编码探测与转换保存。
- **界面设计器(.xtui)**:界面是类 JSON 数据文件(`ui/<窗口名>.xtui`),激活即进入设计器——控件盘 12 种控件、画布绝对定位拖放/缩放、组件树、属性区、右键菜单、双击实现信号(`函 窗口.组件.信号名`);规范见 [docs/铸造厂界面设计器-规范.md](../docs/铸造厂界面设计器-规范.md)。
- **编译与运行**:编译当前文件(Ctrl+Shift+B)/ 整个工程,产物入 工程build(可自定义);
  一键运行(`xtc pao` 探测、旧编译器回退 tie+运行)。
- **菜单栏**:文件(打开/新建工程/**打开最近工程**/保存/刷新/**以管理员身份重启**)、
  编辑、查看、编译、终端、帮助(官方文档 / **反馈问题** / 关于)。
- **工具与账号**:内嵌终端(ConPTY + xterm 多会话)、铁铺(安装/搜索/列出/清理/更新检查)、
  新建工程模板、账号(社区统一账号 / AI 用量与订阅)。

禁令(调试器 UI / 插件系统 / Git 界面 / 控件设计器)见 [AGENTS.md](AGENTS.md);
实现细节与踩坑记录见 [NOTES.md](NOTES.md);版本史见 [versionLog.md](versionLog.md)。

## 构建

前置:

- Node ≥ 18;WebView2 Runtime(Win10/11 一般自带)。
- Rust:Windows 上 **不需要 Visual Studio / MSVC**。用 `stable-x86_64-pc-windows-gnu`
  (`rustup default stable-x86_64-pc-windows-gnu`),链接器用 **MSYS2 的 ucrt64 GCC**
  (`D:\MSYS2\ucrt64\bin` 进 PATH 即可;实测 GCC 15.2 链接通过)。Linux / macOS 用系统 gcc / clang。

```bash
cd ide
npm install
npm run tauri dev     # 开发(先起 vite,再起 Tauri 窗口)
npm run build:app     # 发行包(NSIS 安装包 + updater 签名)
```

Windows 上还有一键脚本 **`build.cmd`**(双击或在 cmd/PowerShell 里跑):它会把
`D:\MSYS2\ucrt64\bin` 前置到 PATH(可用 `MSYS2_UCRT64` 改)、自动找
`%USERPROFILE%\.tauri\xuantie-foundry.key` 当签名私钥,然后调 `npm run build:app`——
省掉"PATH 顺序"和"忘了设签名变量"这两个坑。加 `-DryRun` 可以只看它打算用什么、不构建。

**签名密码**:现有私钥是**空密码**。Windows 存不了"空值"环境变量(`set X=` 是删除),
所以 `build.cmd` 构建时把 stdin 重定向到 `nul`,让 CLI 走"按空密码处理"而不是弹
`Password:` 卡住等人回车。若你以后给私钥设了密码,就别用 `build.cmd`,直接
`npm run build:app` 手动输入。

仅构建前端做类型检查:`npm run build`(tsc --noEmit + vite build)。

**发行必须带 `custom-protocol`**(`build:app` 已经带):它是"把前端资源打进 exe"的开关。
漏掉的产物是**开发壳**——窗口里 WebView 去连 `localhost:5173`,显示浏览器的
`ERR_CONNECTION_REFUSED` 错误页。裸 `cargo build --release` 同理,禁止当发行物分发。

签名(updater 用):打包前设 `TAURI_SIGNING_PRIVATE_KEY=<私钥路径>` 与
`TAURI_SIGNING_PRIVATE_KEY_PASSWORD=`(空),产出 `*_setup.exe` **与同名 `.sig`**,
两个都要上传(签名填进社区后台「铸造厂 → 版本与更新」)。私钥丢了 = 自动更新永久失效。

**报 `cannot find -lgcc_eh` 怎么办**:这是链接时挑到了 TDM-GCC(10.3 缺该库),不是代码问题。
两个原因各占一半——(1) 终端是改 PATH 之前开的,开个新终端再跑;
(2) PATH 里 `C:\TDM-GCC-64\bin` 排在 `D:\MSYS2\ucrt64\bin` 前面,调换顺序或把 TDM 从 PATH 移除
(打包脚本 `release/make_pkg.sh` 用绝对路径找 TDM,不依赖 PATH)。急用时的兜底:
`RUSTFLAGS="-C link-self-contained=yes" npm run build:app`(改用 rust-lld 自带 libgcc_eh)。

## 工具链配置

「⚙ 设置」里可指定三个 exe(留空则按 PATH 自动探测,顺序:设置 → PATH → 工作区约定位置):

- `xt_lsp.exe` —— LSP 服务器(本仓库开发布局在 `lsp/xt_lsp.exe`)
- `xtc.exe` —— 编译器(建议指向含预编译 runtime `.o` 的目录:无 `.o` 时每次编译现场编 C,慢约 7 秒)
- `tiepm.exe` —— 铁铺

保存级语义诊断依赖 xtc:xt_lsp 在 didSave 时会调 `xtc 铁 <文件> --检查` 并把
语义错误合并进诊断。打字时的实时波浪线来自 xt_lsp 自带解析器,与该设置无关。

## 目录

```
src/          前端(TS + Vite,零框架)
  lang/xt.ts        Monarch 语法 + 主题
  lsp/              JSON-RPC 客户端 + Monaco 功能挂接
  term/             xterm 多会话终端
  run/  tiepm/      运行器 / 铁铺入口
  ai/               智器对话面板 / 会话持久化 / 文档体系
    dsh/            Agent 内核接线(agent-mode / adapter-openai / tools / runtime)
  ui/               布局 / 标签页 / 文件树 / 问题面板 / 弹层 / 校验控制台
src-tauri/    Rust 后端:fsops / lsp / pty / tools / scaffold / http(流式) /
              docs(文档库) / preflight(环境自检) / ailog(链路日志)
vendor/dsh/   DeepSeek Harness 内核(MIT,随附 LICENSE 与 THIRD_PARTY_NOTICES)
```
