package main

// render_bridge.go 的单元测试：覆盖非 ASCII 判据、FNV-1a 指纹、预编译桥时效判据、
// 链接输入 ASCII 中转（复制完整性/命名稳定性/失败显式报错）。
// 真实 clang/gcc 链路验证不放这里，由仓库外 temp/ 下的无窗口端到端编译验证覆盖。

import (
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

func TestIsASCIIPath(t *testing.T) {
	cases := []struct {
		path string
		want bool
	}{
		{"", true},
		{`C:\XuanTie\lib\raylib.a`, true},
		{"/tmp/xt/probe.o", true},
		{`D:\玄铁编程\demo\probe.o`, false},
		{`lib/渲染/渲染桥.o`, false},
		{"café/libraylib.a", false},
		{"🎮/probe.o", false},
	}
	for _, c := range cases {
		if got := isASCIIPath(c.path); got != c.want {
			t.Errorf("isASCIIPath(%q) = %v, want %v", c.path, got, c.want)
		}
	}
}

func TestFNV1a32KnownVectors(t *testing.T) {
	// FNV-1a 32 位标准测试向量（offset basis 0x811c9dc5 / prime 0x01000193），
	// 与 XTC 入口 指纹of 的算法一致（32 位回绕乘法）。
	cases := []struct {
		text string
		want uint32
	}{
		{"", 0x811c9dc5},
		{"a", 0xe40c292c},
		{"foobar", 0xbf9cf968},
	}
	for _, c := range cases {
		if got := fnv1a32(c.text); got != c.want {
			t.Errorf("fnv1a32(%q) = %#08x, want %#08x", c.text, got, c.want)
		}
	}
	if fnv1a32("渲染桥") == fnv1a32("渲染.xt") {
		t.Errorf("不同输入的指纹不应相同")
	}
}

func writeFileAt(t *testing.T, path string, data []byte, mtime time.Time) {
	t.Helper()
	if err := os.WriteFile(path, data, 0o644); err != nil {
		t.Fatalf("写测试文件失败 %s: %v", path, err)
	}
	if err := os.Chtimes(path, mtime, mtime); err != nil {
		t.Fatalf("设置测试文件时间失败 %s: %v", path, err)
	}
}

func TestPrecompiledBridgeUsable(t *testing.T) {
	dir := t.TempDir()
	bridgeC := filepath.Join(dir, "渲染桥.c")
	bridgeO := filepath.Join(dir, "渲染桥.o")
	base := time.Unix(1700000000, 0)

	writeFileAt(t, bridgeC, []byte("/* bridge */"), base)

	// 1) 没有预编译 .o：不可用，且不产生“陈旧”提示（正常开发布局）
	if usable, hint := precompiledBridgeUsable(bridgeC, bridgeO); usable || hint != "" {
		t.Errorf("无 .o 时应不可用且无提示，got usable=%v hint=%q", usable, hint)
	}

	// 2) .o 与 .c 同一秒：视为可用（.o 不比 .c 旧）
	writeFileAt(t, bridgeO, []byte("obj"), base)
	if usable, hint := precompiledBridgeUsable(bridgeC, bridgeO); !usable || hint != "" {
		t.Errorf(".o 与 .c 同时刻应可用，got usable=%v hint=%q", usable, hint)
	}

	// 3) .o 比 .c 新：可用
	writeFileAt(t, bridgeO, []byte("obj"), base.Add(30*time.Second))
	if usable, hint := precompiledBridgeUsable(bridgeC, bridgeO); !usable || hint != "" {
		t.Errorf(".o 更新时应可用，got usable=%v hint=%q", usable, hint)
	}

	// 4) .o 比 .c 旧：不可用，且必须给出“改为现场编译”的提示（issue #67 语义）
	writeFileAt(t, bridgeO, []byte("obj"), base.Add(-30*time.Second))
	usable, hint := precompiledBridgeUsable(bridgeC, bridgeO)
	if usable {
		t.Errorf(".o 较旧时应不可用")
	}
	if !strings.Contains(hint, "现场编译") {
		t.Errorf(".o 较旧时应给出提示，got %q", hint)
	}
}

func TestCopyFileVerified(t *testing.T) {
	dir := t.TempDir()
	src := filepath.Join(dir, "src.o")
	dst := filepath.Join(dir, "dst.o")
	content := []byte("object-bytes-中文内容")
	if err := os.WriteFile(src, content, 0o644); err != nil {
		t.Fatal(err)
	}
	if err := copyFileVerified(src, dst); err != nil {
		t.Fatalf("复制失败: %v", err)
	}
	got, err := os.ReadFile(dst)
	if err != nil {
		t.Fatal(err)
	}
	if string(got) != string(content) {
		t.Errorf("副本内容不一致: %q != %q", got, content)
	}

	if err := copyFileVerified(filepath.Join(dir, "不存在.o"), filepath.Join(dir, "x.o")); err == nil {
		t.Errorf("源文件不存在时应返回错误")
	}

	empty := filepath.Join(dir, "empty.o")
	if err := os.WriteFile(empty, nil, 0o644); err != nil {
		t.Fatal(err)
	}
	if err := copyFileVerified(empty, filepath.Join(dir, "empty_copy.o")); err == nil {
		t.Errorf("0 字节对象应判为无效并返回错误")
	}
}

func TestAsciiBaseName(t *testing.T) {
	cases := map[string]string{
		"libraylib.a": "libraylib.a",
		"渲染桥.o":       "___.o",
		"probe.o":     "probe.o",
		"中文":          "__",
	}
	for in, want := range cases {
		if got := asciiBaseName(in); got != want {
			t.Errorf("asciiBaseName(%q) = %q, want %q", in, got, want)
		}
	}
	if got := asciiBaseName("渲染"); got == "" {
		t.Errorf("asciiBaseName 不应返回空串")
	}
}

func TestRelayLinkInputForASCII(t *testing.T) {
	dir := t.TempDir()

	// 纯 ASCII 路径：原样返回，不复制、不建缓存
	ascii := filepath.Join(dir, "probe.o")
	if err := os.WriteFile(ascii, []byte("ascii-obj"), 0o644); err != nil {
		t.Fatal(err)
	}
	got, err := relayLinkInputForASCII(ascii, "程序目标文件")
	if err != nil {
		t.Fatalf("ASCII 路径不应报错: %v", err)
	}
	if got != ascii {
		t.Errorf("ASCII 路径应原样返回，got %q want %q", got, ascii)
	}

	// 非 ASCII 路径：复制进 ASCII 缓存，返回 ASCII 副本；命名稳定、内容每次刷新
	cnDir := filepath.Join(dir, "中文目录")
	if err := os.MkdirAll(cnDir, 0o755); err != nil {
		t.Fatal(err)
	}
	cnSrc := filepath.Join(cnDir, "渲染桥.o")
	if err := os.WriteFile(cnSrc, []byte("bridge-v1"), 0o644); err != nil {
		t.Fatal(err)
	}
	relayed, err := relayLinkInputForASCII(cnSrc, "渲染桥对象")
	if err != nil {
		t.Fatalf("非 ASCII 路径中转失败: %v", err)
	}
	if !isASCIIPath(relayed) {
		t.Errorf("中转后路径仍含非 ASCII: %q", relayed)
	}
	if filepath.Dir(relayed) != mustCacheDir(t) {
		t.Errorf("中转副本应落在缓存目录 %q，实际 %q", mustCacheDir(t), filepath.Dir(relayed))
	}
	data, err := os.ReadFile(relayed)
	if err != nil {
		t.Fatal(err)
	}
	if string(data) != "bridge-v1" {
		t.Errorf("中转副本内容不一致: %q", data)
	}

	// 同一源路径再次中转：命名必须稳定（同一路径），内容覆盖为最新
	if err := os.WriteFile(cnSrc, []byte("bridge-v2"), 0o644); err != nil {
		t.Fatal(err)
	}
	relayed2, err := relayLinkInputForASCII(cnSrc, "渲染桥对象")
	if err != nil {
		t.Fatalf("第二次中转失败: %v", err)
	}
	if relayed2 != relayed {
		t.Errorf("同一源路径的缓存命名应稳定: %q != %q", relayed2, relayed)
	}
	data, err = os.ReadFile(relayed2)
	if err != nil {
		t.Fatal(err)
	}
	if string(data) != "bridge-v2" {
		t.Errorf("缓存副本未刷新: %q", data)
	}

	// 源不存在且路径非 ASCII：必须显式报错（不能把坏路径静默交给链接器）
	if _, err := relayLinkInputForASCII(filepath.Join(cnDir, "缺失.o"), "程序目标文件"); err == nil {
		t.Errorf("非 ASCII 源不存在时应返回错误")
	}
}

func mustCacheDir(t *testing.T) string {
	t.Helper()
	if !isASCIIPath(os.TempDir()) {
		t.Skip("系统临时目录含非 ASCII，跳过缓存目录断言")
	}
	cacheDir, err := xtLinkCacheDir()
	if err != nil {
		t.Fatalf("获取缓存目录失败: %v", err)
	}
	if !isASCIIPath(cacheDir) {
		t.Errorf("缓存目录必须纯 ASCII: %q", cacheDir)
	}
	info, err := os.Stat(cacheDir)
	if err != nil || !info.IsDir() {
		t.Errorf("缓存目录未创建: %q (%v)", cacheDir, err)
	}
	return cacheDir
}

func TestXTLinkCacheDirIsASCIIAndStable(t *testing.T) {
	if !isASCIIPath(os.TempDir()) {
		t.Skip("系统临时目录含非 ASCII，跳过缓存目录测试")
	}
	a, err := xtLinkCacheDir()
	if err != nil {
		t.Fatalf("获取缓存目录失败: %v", err)
	}
	b, err := xtLinkCacheDir()
	if err != nil {
		t.Fatalf("第二次获取缓存目录失败: %v", err)
	}
	if a != b {
		t.Errorf("缓存目录应稳定: %q != %q", a, b)
	}
	if !strings.HasSuffix(filepath.ToSlash(a), "XuanTie/Cache") {
		t.Errorf("缓存目录布局应为 <临时目录>/XuanTie/Cache，got %q", a)
	}
}
