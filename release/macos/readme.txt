安装位置:/usr/local/xuantie
装完新开一个终端,即可使用 xtc(编译器)、xt_lsp(语言服务器)、tiepm(包管理器)。
本次未勾选的组件,重新运行本安装包即可补装。

本包无签名、无公证:双击被拦时,在「系统设置 → 隐私与安全性」里点"仍要打开";
也可改用命令行安装:sudo installer -pkg <本文件> -target /

仅支持 Apple Silicon (arm64),Intel 机器无法安装。

GUI 应用(如铸造厂)不读 /etc/paths.d,需在其设置里把工具链路径指向 /usr/local/xuantie/xtc。

卸载方式、新旧版本 PATH 冲突的排查、以及给 AI agent 的使用说明,见安装目录下的 AGENTS.md。
