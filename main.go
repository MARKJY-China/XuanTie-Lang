package main

import (
	"fmt"
	"io/ioutil"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strings"
	"xuantie/ast"
	"xuantie/compiler"
	"xuantie/evaluator"
	"xuantie/lexer"
	"xuantie/object"
	"xuantie/parser"
)

var version = "0.17.5"

const (
	colorReset = "\033[0m"
	colorRed   = "\033[31m"
	colorBold  = "\033[1m"
)

func isPowerShell() bool {
	return runtime.GOOS == "windows" || os.Getenv("PSModulePath") != ""
}

func printHelp() {
	fmt.Println("用法:")
	fmt.Println("  xuantie <源文件>          解释执行脚本")
	fmt.Println("  xuantie zao <源文件>      编译为独立可执行文件 (或用 build/造)")
	fmt.Println("  xuantie tie <源文件>      使用 LLVM 编译为原生二进制文件 (里程碑特性)")
	fmt.Println("")
	fmt.Println("选项:")
	fmt.Println("  --pt <os>      目标操作系统 (windows, linux, darwin)")
	fmt.Println("  --jg <arch>    目标指令集架构 (amd64, arm64, 386)")
	fmt.Println("  -V, --version  打印版本号")
	fmt.Println("  -h, --help, -? 打印此帮助信息")
}

func fileExists(path string) bool {
	_, err := os.Stat(path)
	return err == nil
}

func hasImport(prog *ast.Program, target string) bool {
	for _, stmt := range prog.Statements {
		if es, ok := stmt.(*ast.ExpressionStatement); ok {
			if ie, ok := es.Expression.(*ast.ImportExpression); ok {
				if strings.Contains(ie.Path, target) {
					return true
				}
			}
		}
	}
	return false
}

// findCCompiler 探测可用的 C 编译器(LLVM IR → 目标文件):clang → gcc → cc。
// 无 clang 环境(如仅装 gcc 的 Linux)回退 gcc/cc,避免 "exec: clang not found" 直接失败。
func findCCompiler() string {
	for _, name := range []string{"clang", "gcc", "cc"} {
		if p, err := exec.LookPath(name); err == nil {
			return p
		}
	}
	return "clang"
}

func main() {
	enableVirtualTerminalProcessing()
	useColor := isPowerShell()

	if len(os.Args) < 2 {
		printHelp()
		return
	}

	isBuild := false
	isNative := false
	filename := ""
	targetOS := ""
	targetArch := ""

	for i := 1; i < len(os.Args); i++ {
		arg := os.Args[i]
		switch arg {
		case "build", "zao", "造":
			isBuild = true
		case "tie", "铁":
			isNative = true
		case "--平台", "--pt":
			if i+1 < len(os.Args) {
				targetOS = os.Args[i+1]
				i++
			}
		case "--架构", "--jg":
			if i+1 < len(os.Args) {
				targetArch = os.Args[i+1]
				i++
			}
		case "-V", "--version":
			fmt.Printf("玄铁(XuanTie) %s\n", version)
			return
		case "-h", "--help", "-?":
			printHelp()
			return
		default:
			// 明确的编程错误宁可报错退出也不静默跳过:未知旗标(如 -sc——那是 XTC 的参数,
			// GSC 从未支持)与多余位置参数一律显式报错,不给"静默忽略"留温床(issue #75 即由
			// 旧行为"静默吞掉 -sc 并派生源文件名输出"引起,排查者误以为是 XTC 破坏性移除)
			if strings.HasPrefix(arg, "-") {
				fmt.Printf("未知参数: %s(GSC 支持的参数请用 -h 查看;-sc/--输出 是自举编译器 XTC 的参数,GSC 不支持)\n", arg)
				os.Exit(1)
			}
			if filename != "" {
				fmt.Printf("错误: 多余的位置参数 '%s'(已指定源文件 '%s',一次只编译一个源文件)\n", arg, filename)
				os.Exit(1)
			}
			filename = arg
		}
	}

	if filename == "" {
		fmt.Println("未指定源文件")
		return
	}

	data, err := ioutil.ReadFile(filename)
	if err != nil {
		if useColor {
			fmt.Printf("%s%s读取文件失败:%s %s找不到文件或无法打开 (%s)%s\n", colorBold, colorRed, colorReset, colorRed, filename, colorReset)
		} else {
			fmt.Printf("读取文件失败: 找不到文件或无法打开 (%s)\n", filename)
		}
		return
	}

	l := lexer.New(string(data))
	p := parser.New(l)
	program := p.ParseProgram()
	program.FilePath = filename

	if len(p.Errors()) > 0 {
		if useColor {
			fmt.Printf("%s%s解析错误:%s\n", colorBold, colorRed, colorReset)
		} else {
			fmt.Println("解析错误:")
		}
		lines := strings.Split(string(data), "\n")
		for _, msg := range p.Errors() {
			if useColor {
				fmt.Fprintf(os.Stderr, "\t%s%s%s\n", colorRed, msg, colorReset)
			} else {
				fmt.Fprintf(os.Stderr, "\t%s\n", msg)
			}
			var line, col int
			n, _ := fmt.Sscanf(msg, "[行:%d, 列:%d]", &line, &col)
			if n == 2 && line > 0 && line <= len(lines) {
				errorLine := strings.ReplaceAll(lines[line-1], "\t", "    ")
				fmt.Fprintf(os.Stderr, "\t%s\n", errorLine)
				if useColor {
					fmt.Fprintf(os.Stderr, "\t%s%s^%s\n", strings.Repeat(" ", col-1), colorRed, colorReset)
				} else {
					fmt.Fprintf(os.Stderr, "\t%s^\n", strings.Repeat(" ", col-1))
				}
			}
		}
		return
	}

	if isNative {
		if targetOS == "" {
			targetOS = runtime.GOOS
		} else if targetOS != runtime.GOOS {
			// issue #105：GSC 与 XTC 同一纪律——不做交叉编译。
			// 临时目录分隔符/工具链/运行时目标文件都按宿主决定，宿主≠目标只会产出半损坏产物。
			fmt.Printf("错误: -pt %s 与当前宿主平台 %s 不一致\n", targetOS, runtime.GOOS)
			fmt.Println("      本编译器只做本机原生构建，不支持交叉编译。")
			fmt.Printf("      请到 %s 机器上构建，或去掉 -pt 让编译器按宿主自动选择。\n", targetOS)
			os.Exit(1)
		}
		if targetArch == "" {
			targetArch = runtime.GOARCH
		}
		fmt.Printf("正在使用 LLVM 编译 %s -> 原生二进制文件 (平台: %s, 架构: %s) ...\n", filename, targetOS, targetArch)
		c := compiler.NewLLVMCompiler(program)
		c.TargetOS = targetOS
		c.TargetArch = targetArch
		llvmIR := c.Compile()

		if len(c.Errors()) > 0 {
			if useColor {
				fmt.Printf("%s%s编译错误:%s\n", colorBold, colorRed, colorReset)
			} else {
				fmt.Println("编译错误:")
			}
			for _, msg := range c.Errors() {
				if useColor {
					fmt.Printf("\t%s%s%s\n", colorRed, msg, colorReset)
				} else {
					fmt.Printf("\t%s\n", msg)
				}
			}
			return
		}

		irFile := strings.TrimSuffix(filename, ".xt") + ".ll"
		err := ioutil.WriteFile(irFile, []byte(llvmIR), 0644)
		if err != nil {
			fmt.Printf("创建 LLVM IR 文件失败: %v\n", err)
			return
		}

		exePath, _ := os.Executable()
		projectDir := filepath.Dir(exePath)
		runtimeDir := filepath.Join(projectDir, "runtime")
		if strings.Contains(exePath, "go-build") {
			runtimeDir = "runtime"
		} else if !fileExists(filepath.Join(runtimeDir, "xt_runtime.c")) {
			// 向上逐级查找仓库 runtime/(常见布局: build/xtc → 上级是仓库根)
			up := filepath.Dir(projectDir)
			for i := 0; i < 6 && up != "" && up != "/" && up != "."; i++ {
				cand := filepath.Join(up, "runtime")
				if fileExists(filepath.Join(cand, "xt_runtime.c")) {
					runtimeDir = cand
					break
				}
				parent := filepath.Dir(up)
				if parent == up {
					break
				}
				up = parent
			}
		}
		rtC := filepath.Join(runtimeDir, "xt_runtime.c")

		renderBridgeC := filepath.Join(projectDir, "lib", "渲染", "渲染桥.c")
		renderDir := filepath.Join(projectDir, "lib", "渲染")
		if !fileExists(renderBridgeC) {
			// issue #74: 与 runtime 同款向上逐级回退——开发布局(build/xt_gsc,lib/ 在仓库根)
			// 下渲染桥/库找不到会静默降级,链接期才报缺全部 XT_* 符号(误导性报错)。
			up := filepath.Dir(projectDir)
			for i := 0; i < 6 && up != "" && up != "/" && up != "."; i++ {
				cand := filepath.Join(up, "lib", "渲染")
				if fileExists(filepath.Join(cand, "渲染桥.c")) {
					renderDir = cand
					renderBridgeC = filepath.Join(cand, "渲染桥.c")
					break
				}
				parent := filepath.Dir(up)
				if parent == up {
					break
				}
				up = parent
			}
		}
		localRaylib := renderDir
		raylibDir := os.Getenv("RAYLIB_DIR")
		if fileExists(filepath.Join(localRaylib, "libraylib.a")) {
			raylibDir = localRaylib
		} else if raylibDir == "" {
			raylibDir = "C:/raylib/raylib/src"
		}
		raylibA := ""
		linux捆绑库 := false
		// issue #73: 按平台选库(对齐 玄铁.xt 候选逻辑)——darwin/linux 固定吃 Windows COFF 的
		// libraylib.a 必断(ld: archive member '/' not a mach-o file);linux 有捆绑库优先,
		// 没有则保 issue #59 的系统 -lraylib 路径。
		if targetOS == "darwin" {
			if cand := filepath.Join(localRaylib, "libraylib.darwin-"+targetArch+".a"); fileExists(cand) {
				raylibA = cand
			}
		}
		if targetOS == "linux" {
			if cand := filepath.Join(localRaylib, "libraylib.linux-"+targetArch+".a"); fileExists(cand) {
				raylibA = cand
				linux捆绑库 = true
			}
		}
		if raylibA == "" {
			raylibA = filepath.Join(raylibDir, "libraylib.a")
		}
		raylibInclude := raylibDir
		// linux: 发行包 libraylib.a 为 MinGW 版(Windows COFF 重定位,ELF 链接器不认)——不要求静态库存在,渲染链接走系统 -lraylib(issue #59)
		useRender := hasImport(program, "渲染") && fileExists(renderBridgeC) && (fileExists(raylibA) || targetOS == "linux")

		objFile := strings.TrimSuffix(filename, ".xt") + ".o"
		cc := findCCompiler()
		clangArgs := []string{"-target", c.TargetTriple(), "-c", irFile, "-o", objFile, "-Og"}
		if out, err := exec.Command(cc, clangArgs...).CombinedOutput(); err != nil {
			fmt.Printf("LLVM 编译为对象文件失败: %v\n", err)
			fmt.Printf("错误详情: %s\n", string(out))
			// 编译失败必须显式非零退出:旧行为只 return(退出码 0),
			// 下游门禁/脚本按退出码判定时会误判为"编译成功但没产物",掩盖真实原因
			os.Exit(1)
		}

		var bridgeObj string
		if useRender {
			// issue #202: 与 XTC 对齐——桥同目录 渲染桥.o 不比 渲染桥.c 旧就直接链接，
			// 否则现场编译进 ASCII 缓存目录（稳定命名），不再每次往源码目录写 <源>_bridge.o。
			obj, bridgeErr := prepareBridgeObject(renderBridgeC, raylibInclude, cc, c.TargetTriple())
			if bridgeErr != nil {
				fmt.Printf("%v\n", bridgeErr)
				os.Exit(1)
			}
			bridgeObj = obj
		}

		outputName := strings.TrimSuffix(filepath.Base(filename), ".xt")
		if targetOS == "windows" {
			outputName += ".exe"
		}
		// issue #83:macOS 可执行文件名含非 ASCII → GLFW/CoreFoundation 初始化崩(SIGTRAP 133)
		if targetOS == "darwin" {
			for _, r := range outputName {
				if r > 127 {
					fmt.Println("警告: macOS 上可执行文件名含非 ASCII 字符,启动可能在 GLFW 初始化阶段崩溃(SIGTRAP, issue #83)")
					fmt.Println("      规避:给源文件用 ASCII 名,或编译后 cp 成 ASCII 名再运行")
					break
				}
			}
		}

		gccExe := "gcc"
		if targetOS == "windows" && targetArch == "arm64" {
			// llvm-mingw aarch64 包装:argv[0] 决定 clang 目标,复制改名成 gcc.exe 会丢目标信息
			localAarch64Gcc := "tools/mingw/bin/aarch64-w64-mingw32-gcc.exe"
			if fileExists(localAarch64Gcc) {
				gccExe = localAarch64Gcc
			}
		} else {
			// 优先用 TDM-GCC（w64devkit GCC 15.2.0 在此系统上产生无效 exe）
			tdmGcc := "C:/TDM-GCC-64/bin/gcc.exe"
			if fileExists(tdmGcc) {
				gccExe = tdmGcc
			}
		}
		threadpoolC := filepath.Join(runtimeDir, "xt_threadpool.c")
		netC := filepath.Join(runtimeDir, "xt_net.c")
		tlsC := filepath.Join(runtimeDir, "xt_tls.c")
		processC := filepath.Join(runtimeDir, "xt_process.c")
		// issue #202: 链接输入里的非 ASCII 路径（程序目标文件 .o / 渲染桥 .o / raylib .a）
		// 先中转进 ASCII 缓存目录。gcc/ld 是窄字符程序，argv 中的中文路径在部分区域设置下会
		// 被按 ANSI 码页解成 '?'；中转失败即明确报错退出，绝不把含非 ASCII 的原路径交给链接器。
		linkObjFile, err := relayLinkInputForASCII(objFile, "程序目标文件")
		if err != nil {
			fmt.Printf("错误: %v\n", err)
			os.Exit(1)
		}
		linkBridgeObj := ""
		linkRaylibA := ""
		if useRender {
			linkBridgeObj, err = relayLinkInputForASCII(bridgeObj, "渲染桥对象")
			if err != nil {
				fmt.Printf("错误: %v\n", err)
				os.Exit(1)
			}
			if fileExists(raylibA) {
				linkRaylibA, err = relayLinkInputForASCII(raylibA, "raylib 静态库")
				if err != nil {
					fmt.Printf("错误: %v\n", err)
					os.Exit(1)
				}
			}
		}
		gccArgs := []string{linkObjFile, rtC, threadpoolC, netC, tlsC, processC, "-o", outputName}
		if targetOS == "windows" {
			// Windows: TLS(Schannel 实现在 xt_tls.c) + WinSock + 安全库
			gccArgs = append(gccArgs, "-lshell32", "-lws2_32", "-lsecur32")
		}
		if targetOS == "linux" {
			gccArgs = append(gccArgs, "-lpthread", "-ldl", "-lm")
		}
		if useRender {
			switch targetOS {
			case "windows":
				gccArgs = append(gccArgs, linkBridgeObj, linkRaylibA, "-lopengl32", "-lgdi32", "-lwinmm", "-limm32")
			case "darwin":
				gccArgs = append(gccArgs, linkBridgeObj, linkRaylibA, "-framework", "Cocoa", "-framework", "OpenGL", "-framework", "IOKit", "-framework", "CoreVideo")
			case "linux":
				if linux捆绑库 {
					// 捆绑 libraylib.linux-<arch>.a(GLFW Wayland+X11 双后端,issue #60)——优先于系统库
					gccArgs = append(gccArgs, linkBridgeObj, linkRaylibA, "-lGL", "-lm", "-lpthread", "-ldl", "-lrt", "-lX11")
				} else {
					// 无捆绑库:链系统 raylib(需已安装 raylib 包,如 pacman -S raylib;issue #59)
					gccArgs = append(gccArgs, linkBridgeObj, "-lraylib", "-lGL", "-lm", "-lpthread", "-ldl", "-lrt", "-lX11")
				}
			}
		}
		gccCmd := exec.Command(gccExe, gccArgs...)
		out, err := gccCmd.CombinedOutput()
		fmt.Printf("生成的 LLVM IR 已保存至: %s\n", irFile)

		if err != nil {
			fmt.Printf("MinGW 链接失败 (请确保已安装 GCC/MinGW): %v\n", err)
			fmt.Printf("错误详情: %s\n", string(out))
			// 链接失败同样必须非零退出(与上方 clang 失败同理,旧行为 return 出 0)
			os.Exit(1)
		}

		os.Remove(objFile)
		// 注意: 渲染桥对象不再删除——它要么是发行包/铁铺包里的预编译 渲染桥.o（删除会破坏安装），
		// 要么是临时缓存目录里的稳定缓存对象（issue #202）。旧行为每次编译后删除现场编的 _bridge.o；
		// 现在桥对象由“预编译优先 + 缓存”持有，删除它会同时毁掉预编译产物与缓存复用语义。

		fmt.Printf("原生编译完成: %s\n", outputName)
		return
	}

	if isBuild {
		c := compiler.New(program)
		c.TargetWindows = (targetOS == "" && runtime.GOOS == "windows") || targetOS == "windows"
		goCode := c.Compile()

		if len(c.Errors()) > 0 {
			if useColor {
				fmt.Printf("%s%s编译转译错误:%s\n", colorBold, colorRed, colorReset)
			} else {
				fmt.Println("编译转译错误:")
			}
			for _, msg := range c.Errors() {
				if useColor {
					fmt.Printf("\t%s%s%s\n", colorRed, msg, colorReset)
				} else {
					fmt.Printf("\t%s\n", msg)
				}
			}
			return
		}

		tmpDir := os.TempDir()
		tmpFile := filepath.Join(tmpDir, fmt.Sprintf("xt_boot_%d.go", os.Getpid()))
		err := ioutil.WriteFile(tmpFile, []byte(goCode), 0644)
		if err != nil {
			fmt.Printf("创建临时编译文件失败: %v\n", err)
			return
		}
		defer os.Remove(tmpFile)

		outputName := strings.TrimSuffix(filepath.Base(filename), ".xt")
		actualOS := runtime.GOOS
		if targetOS != "" {
			actualOS = targetOS
		}
		if actualOS == "windows" {
			outputName += ".exe"
		}

		fmt.Printf("正在编译 %s -> %s (平台: %s, 架构: %s) ...\n", filename, outputName, actualOS, targetArch)
		cmd := exec.Command("go", "build", "-a", "-o", outputName, tmpFile)
		cmd.Env = os.Environ()
		if targetOS != "" {
			cmd.Env = append(cmd.Env, "GOOS="+targetOS)
		}
		if targetArch != "" {
			cmd.Env = append(cmd.Env, "GOARCH="+targetArch)
		}
		cmd.Stdout = os.Stdout
		cmd.Stderr = os.Stderr
		err = cmd.Run()
		if err != nil {
			fmt.Printf("编译失败: %v\n", err)
			return
		}
		fmt.Printf("编译完成: %s\n", outputName)
		return
	}

	env := make(map[string]object.Object)
	evaluator.RegisterStdLib(env)

	absPath, _ := filepath.Abs(filename)
	env["__FILE__"] = &object.String{Value: absPath}
	env["__DIR__"] = &object.String{Value: filepath.Dir(absPath)}

	result := evaluator.Eval(program, env)
	if result != nil && result.Type() == object.ERROR_OBJ {
		if useColor {
			fmt.Fprintf(os.Stderr, "%s%s运行时错误:%s %s\n", colorBold, colorRed, colorReset, result.Inspect())
		} else {
			fmt.Fprintf(os.Stderr, "运行时错误: %s\n", result.Inspect())
		}
	}
}
