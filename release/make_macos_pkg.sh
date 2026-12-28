#!/usr/bin/env bash
# 玄铁 macOS 安装包(.pkg)构建脚本
#
# 用法: bash release/make_macos_pkg.sh
# 前提: 已执行 release/make_pkg.sh,temp/pkg_test/XuanTie 就位
# 产物: out/xuantie_<tag>_darwin_arm64.pkg
#
# 与 Windows 侧 release/xuantie_setup.iss 对应,只是形态不同:pkg 而非 Setup.exe。
# 分四个组件,默认全部勾选,用户可以取消其中三个(编译器与标准库为必需):
#   core  编译器与标准库  xtc / lib / runtime          (必需,不可取消)
#   lsp   语言服务器      xt_lsp
#   tiepm 包管理器        tiepm
#   docs  文档与示例      GUIDE / examples / tools / README / MANIFEST
#
# 不做签名与公证(开源侧载分发)。首次双击会被 Gatekeeper 拦一次,
# 放行方式与卸载说明见 release/macos/readme.txt 与 release/macos/AGENTS.md。

set -euo pipefail

cd "$(dirname "${BASH_SOURCE[0]}")/.."

SRC="temp/pkg_test/XuanTie"
if [ ! -d "$SRC" ]; then
  echo "错误: 缺少 $SRC,请先运行 release/make_pkg.sh" >&2
  exit 1
fi

# 版本取自发行包自述清单,去掉前导 v(pkgbuild --version 接受任意字符串,原样记录)
VER_TAG=$(sed -n 's/^版本: *//p' "$SRC/MANIFEST.txt" | head -1)
VER=${VER_TAG#v}
[ -n "$VER" ] || VER=0.0.0
TAG="${GITHUB_REF_NAME:-快照}"

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

COMP="$WORK/comp"
PKGS="$WORK/pkgs"
mkdir -p "$COMP/core/usr/local/xuantie" \
         "$COMP/lsp/usr/local/xuantie" \
         "$COMP/tiepm/usr/local/xuantie" \
         "$COMP/docs/usr/local/xuantie" \
         "$PKGS" "$WORK/res" "$WORK/scripts"

# --- 拆分 payload ---
# 编译器与标准库(必需):xtc 按可执行文件同级找 lib/,两者不能分开
cp -R "$SRC/xtc" "$SRC/lib" "$SRC/runtime" "$COMP/core/usr/local/xuantie/"
# AGENTS.md 给读得到它的 AI agent,放在必需组件里,取消文档组件也不会丢
cp release/macos/AGENTS.md "$COMP/core/usr/local/xuantie/AGENTS.md"

cp -R "$SRC/xt_lsp" "$COMP/lsp/usr/local/xuantie/"
cp -R "$SRC/tiepm"  "$COMP/tiepm/usr/local/xuantie/"

for f in GUIDE examples tools README.md MANIFEST.txt; do
  if [ -e "$SRC/$f" ]; then
    cp -R "$SRC/$f" "$COMP/docs/usr/local/xuantie/"
  fi
done

find "$COMP" -name '.DS_Store' -delete 2>/dev/null || true

# --- 安装后脚本与说明页 ---
cp release/macos/postinstall "$WORK/scripts/postinstall"
chmod +x "$WORK/scripts/postinstall"
cp release/macos/readme.txt "$WORK/res/readme.txt"

# --- 打四个组件包 ---
pkgbuild --root "$COMP/core"  --identifier com.markjy.xuantie.core  --version "$VER" \
  --install-location / --scripts "$WORK/scripts" "$PKGS/core.pkg"  > /dev/null
pkgbuild --root "$COMP/lsp"   --identifier com.markjy.xuantie.lsp   --version "$VER" \
  --install-location / "$PKGS/lsp.pkg"   > /dev/null
pkgbuild --root "$COMP/tiepm" --identifier com.markjy.xuantie.tiepm --version "$VER" \
  --install-location / "$PKGS/tiepm.pkg" > /dev/null
pkgbuild --root "$COMP/docs"  --identifier com.markjy.xuantie.docs  --version "$VER" \
  --install-location / "$PKGS/docs.pkg"  > /dev/null

# --- 合成可选组件安装包 ---
sed "s/@VER@/$VER/g" release/macos/Distribution.in > "$WORK/Distribution"

mkdir -p out
OUT="out/xuantie_${TAG}_darwin_arm64.pkg"
productbuild --distribution "$WORK/Distribution" \
             --resources "$WORK/res" \
             --package-path "$PKGS" \
             "$OUT" > /dev/null

echo "已生成: $OUT (版本 $VER)"
ls -lh "$OUT"
