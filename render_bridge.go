package main

// 渲染桥构建辅助（issue #202）：把自举编译器 XTC（xuantie_compiler/玄铁.xt）已有的两项能力
// 补回 Go 版种子编译器 GSC：
//
//	① 预编译渲染桥优先 + 时效检查：桥同目录的 渲染桥.o 不比 渲染桥.c 旧时直接链接，
//	   否则现场编译进 ASCII 缓存目录（稳定命名，可人工清理）；不再每次编译都往源码目录甩
//	   <源>_bridge.o。
//	② 链接输入非 ASCII 路径中转：raylib 静态库 / 渲染桥对象 / 程序目标对象含中文等非 ASCII
//	   字符时，先复制进纯 ASCII 缓存目录，再把副本交给 gcc/ld——MinGW 的 gcc/ld 是窄字符程序，
//	   argv 里的非 ASCII 路径在部分区域设置下会被按 ANSI 码页解成 '?'（与 issue #21 同类）。
//
// 纪律：缓存目录与缓存文件名必须稳定、可人工清理；任何编译/复制/校验失败都显式报错退出，
// 绝不静默把原路径交给链接器——那正是 issue #202 要消灭的“看运气能不能过”的路径。

import (
	"fmt"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
)

const (
	xtCacheDirName = "XuanTie"
	xtCacheSubName = "Cache"
)

// isASCIIPath 报告路径是否由纯 ASCII 字节构成。
// 判据与 XTC 的「字节数 != 字符数」等价：出现 >=0x80 的字节即含非 ASCII（中文/emoji/重音字符）。
func isASCIIPath(path string) bool {
	for i := 0; i < len(path); i++ {
		if path[i] >= 0x80 {
			return false
		}
	}
	return true
}

// fnv1a32 是 FNV-1a 32 位指纹，算法与 XTC 入口的 指纹of 一致；
// 用于生成稳定、确定性、低碰撞的缓存命名后缀（32 位哈希只承担命名职责，不作安全用途）。
func fnv1a32(text string) uint32 {
	var h uint32 = 2166136261
	for i := 0; i < len(text); i++ {
		h = (h ^ uint32(text[i])) * 16777619
	}
	return h
}

// xtLinkCacheDir 返回链接中转/渲染桥对象的缓存目录：<系统临时目录>/XuanTie/Cache（与 XTC 同款布局），
// 不存在则创建。目录自身必须是纯 ASCII，否则中转没有意义（gcc/ld 仍会收到非 ASCII argv），
// 此时显式报错，由调用方终止编译，而不是假装中转成功。
func xtLinkCacheDir() (string, error) {
	tempDir := os.TempDir()
	if tempDir == "" {
		return "", fmt.Errorf("无法获取系统临时目录，无法建立 ASCII 链接缓存目录")
	}
	cacheDir := filepath.Join(tempDir, xtCacheDirName, xtCacheSubName)
	if !isASCIIPath(cacheDir) {
		return "", fmt.Errorf("系统临时目录含非 ASCII 字符，不能作为 ASCII 链接缓存目录: %s\n"+
			"  处理: 把环境变量 TEMP/TMP 指向纯 ASCII 目录（如 C:\\Temp 或 /tmp）后重试", cacheDir)
	}
	if err := os.MkdirAll(cacheDir, 0o755); err != nil {
		return "", fmt.Errorf("创建链接缓存目录失败: %s (%v)", cacheDir, err)
	}
	return cacheDir, nil
}

// precompiledBridgeUsable 判断桥同目录的预编译 渲染桥.o 是否能直接链接。
// 语义与 XTC 对齐（issue #67）：只有 .o 不比 .c 旧时才算数；时间取不到一律当“不可用”，
// 宁可多编一次，也不静默吃旧对象、让只改 .c 的补丁失效。
// 第二个返回值只在“预编译对象存在但不可用”时给出提示文本（不存在属正常开发布局，不提示）。
func precompiledBridgeUsable(bridgeC, bridgeO string) (bool, string) {
	oInfo, oErr := os.Stat(bridgeO)
	if oErr != nil || !oInfo.Mode().IsRegular() {
		return false, ""
	}
	cInfo, cErr := os.Stat(bridgeC)
	if cErr == nil && cInfo.Mode().IsRegular() && oInfo.ModTime().Unix() >= cInfo.ModTime().Unix() {
		return true, ""
	}
	return false, "提示: 渲染桥 .o 比 .c 旧(或时间取不到)，改为现场编译 .c，避免补丁被静默忽略"
}

// prepareBridgeObject 处理“预编译优先 + 时效检查”：
//   - 桥同目录 渲染桥.o 可用 → 直接返回它（不调用 C 编译器）；
//   - 否则用 cc 现场编译 渲染桥.c 到 ASCII 缓存目录（文件名含桥绝对路径指纹，稳定可清理），
//     返回缓存对象路径。
//
// 编译失败或编译成功但产物缺失/为空 → 返回明确错误，由调用方非零退出。
func prepareBridgeObject(renderBridgeC, raylibInclude, cc, targetTriple string) (string, error) {
	precompiled := strings.TrimSuffix(renderBridgeC, ".c") + ".o"
	if usable, hint := precompiledBridgeUsable(renderBridgeC, precompiled); usable {
		fmt.Printf("渲染桥: 复用预编译对象 %s\n", precompiled)
		return precompiled, nil
	} else if hint != "" {
		fmt.Println(hint)
	}

	cacheDir, err := xtLinkCacheDir()
	if err != nil {
		return "", fmt.Errorf("渲染桥对象缓存不可用: %v", err)
	}
	absBridge, err := filepath.Abs(renderBridgeC)
	if err != nil {
		// 取不到绝对路径不影响编译，只是缓存名退化；此时用原始路径参与指纹，保证确定性
		absBridge = renderBridgeC
	}
	bridgeObj := filepath.Join(cacheDir, fmt.Sprintf("xt_gsc_%08x_bridge.o", fnv1a32(absBridge)))
	// 编译到 <最终名>.<pid>.tmp，校验后再原子改名发布，避免并发构建读到半成品缓存。
	bridgeTmp := fmt.Sprintf("%s.%d.tmp", bridgeObj, os.Getpid())
	bridgeArgs := []string{"-target", targetTriple, "-c", renderBridgeC,
		"-o", bridgeTmp, "-I", raylibInclude, "-Og"}
	if out, runErr := exec.Command(cc, bridgeArgs...).CombinedOutput(); runErr != nil {
		os.Remove(bridgeTmp)
		return "", fmt.Errorf("渲染桥编译失败: %v\n错误详情: %s", runErr, string(out))
	}
	info, statErr := os.Stat(bridgeTmp)
	if statErr != nil || info.Size() == 0 {
		os.Remove(bridgeTmp)
		return "", fmt.Errorf("渲染桥编译成功但未找到有效对象文件: %s", bridgeTmp)
	}
	if err := publishCachedFile(bridgeTmp, bridgeObj); err != nil {
		return "", err
	}
	fmt.Printf("渲染桥: 已现场编译并缓存 %s\n", bridgeObj)
	return bridgeObj, nil
}

// asciiBaseName 把文件基名里所有非 ASCII 字符替换为 '_'，仅用于让缓存副本名保持可读。
// 名字的唯一性由路径指纹保证，不依赖这个转换。
func asciiBaseName(name string) string {
	var b strings.Builder
	for _, r := range name {
		if r < 0x80 {
			b.WriteRune(r)
		} else {
			b.WriteByte('_')
		}
	}
	if b.Len() == 0 {
		return "input"
	}
	return b.String()
}

// publishCachedFile 把临时文件原子式发布为缓存最终名（同卷 rename，Windows 上覆盖已存在文件），
// 避免并发编译/链接时读到写了一半的缓存对象；失败时清掉临时文件并返回错误。
func publishCachedFile(tmp, final string) error {
	if err := os.Rename(tmp, final); err != nil {
		os.Remove(tmp)
		return fmt.Errorf("发布缓存文件失败: %s -> %s (%v)", tmp, final, err)
	}
	return nil
}

// copyFileVerified 把 src 覆盖复制为 dst，并以字节数校验复制完整性；
// 先写 <dst>.<pid>.tmp 再原子改名发布，避免链接器读到半成品；
// 失败时删除可能残缺的临时文件并返回错误（绝不留下可被链接器误用的缓存文件）。
func copyFileVerified(src, dst string) error {
	in, err := os.Open(src)
	if err != nil {
		return err
	}
	defer in.Close()
	srcInfo, err := in.Stat()
	if err != nil {
		return err
	}
	tmp := fmt.Sprintf("%s.%d.tmp", dst, os.Getpid())
	out, err := os.Create(tmp)
	if err != nil {
		return err
	}
	written, copyErr := io.Copy(out, in)
	closeErr := out.Close()
	if copyErr != nil || closeErr != nil {
		os.Remove(tmp)
		if copyErr != nil {
			return copyErr
		}
		return closeErr
	}
	if written != srcInfo.Size() || written == 0 {
		os.Remove(tmp)
		return fmt.Errorf("复制字节数不一致: 源 %d 字节，副本 %d 字节", srcInfo.Size(), written)
	}
	return publishCachedFile(tmp, dst)
}

// relayLinkInputForASCII 在链接前把含非 ASCII 字符的链接输入（.a/.o）中转进 ASCII 缓存目录。
// 纯 ASCII 路径原样返回（零拷贝）；非 ASCII 路径则复制为缓存副本并返回副本路径。
// 命名 = 原绝对路径 FNV 指纹 + ASCII 化基名，位置/命名稳定可人工清理；每次覆盖复制，
// 避免库或对象更新后链接到陈旧副本。复制失败/校验失败一律返回错误，由调用方终止编译。
func relayLinkInputForASCII(inputPath, kind string) (string, error) {
	if inputPath == "" || isASCIIPath(inputPath) {
		return inputPath, nil
	}
	if _, err := os.Stat(inputPath); err != nil {
		return "", fmt.Errorf("%s 路径含非 ASCII 字符且无法读取，不能中转: %s (%v)", kind, inputPath, err)
	}
	cacheDir, err := xtLinkCacheDir()
	if err != nil {
		return "", fmt.Errorf("%s 需要 ASCII 中转，但缓存目录不可用: %v", kind, err)
	}
	absPath, err := filepath.Abs(inputPath)
	if err != nil {
		absPath = inputPath
	}
	relayed := filepath.Join(cacheDir,
		fmt.Sprintf("xt_gsc_link_%08x_%s", fnv1a32(absPath), asciiBaseName(filepath.Base(inputPath))))
	if err := copyFileVerified(inputPath, relayed); err != nil {
		return "", fmt.Errorf("%s ASCII 中转失败: %s -> %s (%v)", kind, inputPath, relayed, err)
	}
	fmt.Printf("链接中转: %s -> %s\n", inputPath, relayed)
	return relayed, nil
}
