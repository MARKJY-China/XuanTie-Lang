# 玄铁语言工具链 —— 安装在 /usr/local/xuantie

面向能读到本文件的 AI agent。这里只讲装好之后怎么用、怎么退；发行包结构与各文件指纹见同目录 `MANIFEST.txt` 与 `README.md`。

## 有什么

```
/usr/local/xuantie/xtc        编译器驱动(唯一入口,`xtc -h` 自证版本与提交)
/usr/local/xuantie/xt_lsp     语言服务器(stdio 传输,LSP)
/usr/local/xuantie/tiepm      包管理器(包安装到 ~/.tiepm/已安装,不写本目录)
/usr/local/xuantie/lib        标准库(xtc 按可执行文件同级查找,请勿移动)
/usr/local/xuantie/runtime    运行时资源
/usr/local/xuantie/GUIDE      语言与工具链文档
/usr/local/xuantie/examples   示例工程
```

由于安装器允许取消勾选,上述条目可能不全。`xtc`、`lib`、`runtime` 属"编译器与标准库"组件,始终存在。

## 怎么让它被找到

- **终端(登录 shell)**:`/etc/paths.d/xuantie` 已写入 `/usr/local/xuantie`,`/usr/libexec/path_helper` 会把它拼进 PATH。新开终端即可;已开着的旧终端需重开,或执行 `eval "$(/usr/libexec/path_helper -s)"`。
- **GUI 应用(双击启动)**:**不读** `/etc/paths.d`,也**不读** `~/.zshrc`;其 PATH 是 launchd 默认的 `/usr/bin:/bin:/usr/sbin:/sbin`。任何 GUI 程序调用 `xtc` / `xt_lsp` 必须在自身设置里显式指向 `/usr/local/xuantie/xtc`(如铸造厂的「设置 → 工具链路径」),不要试图靠改 shell 配置解决。
- **脚本 / CI**:直接写绝对路径 `/usr/local/xuantie/xtc`,不要依赖 PATH。

## 确认你用的是哪一份(机器上可能有多份)

若先前通过其他途径装过 `xtc`(例如某个 IDE 自动把发行包下载到 `~/Library/Caches/` 并在 `~/bin` 建了软链),PATH 里会同时存在多份,且**先命中的未必是本包装的这份**:`/etc/paths.d/xuantie` 由 `path_helper` 拼在系统默认路径之后,而 `~/.zshrc` 若把 `~/bin` 前置,则 `~/bin/xtc` 优先。

```sh
type -a xtc                  # 按 PATH 顺序列出全部命中
xtc -h | head -3             # 看版本号与提交号
/usr/local/xuantie/xtc -h    # 用绝对路径确认本包这一份
```

判断是否装好,以 `type -a xtc` 的顺序和绝对路径的输出为准,不要只敲 `xtc`。

## 安装与卸载

安装(推荐,不受 Gatekeeper 交互干扰):

```sh
sudo installer -pkg xuantie_<版本>_darwin_arm64.pkg -target /
```

双击安装也可,但会先被 Gatekeeper 拦一次。实测流程(macOS 27.3.1):

1. 双击后弹出「未打开 "xxx.pkg"」,正文是「Apple 无法验证…是否包含可能危害 Mac 安全或泄漏隐私的恶意软件。」,按钮只有**「完成」与「移到废纸篓」**,没有「仍要打开」;
2. 打开「系统设置 → 隐私与安全」,滚到底部「安全性」区域,会出现一条**「已阻止 "xxx.pkg" 以保护 Mac」**,右侧按钮为**「仍要打开」**。同区域上方的「允许以下来源的应用程序」是全局开关,与单个包无关,不要去改;
3. 点「仍要打开」并完成指纹/密码认证;
4. 重新双击该 pkg,进入安装向导。

判断依据:`pkgutil --check-signature` 显示 `Status: no signature`,`spctl --assess --type install` 返回 `rejected source=no usable signature`。拦下源于缺少签名,不是文件损坏;把这一条与「执行位丢失(Permission denied)」区分开,两者现象不同。

卸载(目录、PATH 项、四个组件的安装回执都要清,否则残留会干扰后续判断):

```sh
sudo rm -rf /usr/local/xuantie
sudo rm -f /etc/paths.d/xuantie
sudo pkgutil --forget com.markjy.xuantie.core
sudo pkgutil --forget com.markjy.xuantie.lsp
sudo pkgutil --forget com.markjy.xuantie.tiepm
sudo pkgutil --forget com.markjy.xuantie.docs
```

## 边界

- 只装 Apple Silicon (arm64)。Intel Mac 由安装器直接拒绝,请改用同版本 `_darwin_amd64_*` 压缩包(若有)或自行构建。
- 不碰 `~/.tiepm`、不写 shell 配置文件、不装 LaunchAgent。
- 升级 = 重装新版 pkg(覆盖 `/usr/local/xuantie`)。`~/.tiepm/已安装` 下的包不受影响。
- 重新运行安装包可补装此前取消的组件;但如果之前装过、后来取消勾选,已装文件不会被自动移除。
