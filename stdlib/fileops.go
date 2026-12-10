package stdlib

// 解释器通道的 文件 命名空间真实现(issue #181)。
//
// 命名与语义以编译通道为准：
//   · 公开名见 xuantie_compiler/编译.xt 的符号注册(文件.读/写/存在?/删/信息/是文件?/是目录?/
//     建目录/删目录/改目录/复制/移动/尺寸/修改时间/打开)；
//   · 流式句柄方法与 runtime/xt_runtime.c 的 xt_file_* 一一对应
//     (读一行/读全部/读字节/写文本/写行/移动位置/到文件尾/取位置/取长度/尾?/刷新/关闭)；
//   · 旧名 开/关/添/建/拷/移 保留为兼容别名(占位实现已删除——旧实现恒返 真 且无任何效果，
//     违反“明确的编程错误宁可报错也不静默跳过”)。拷/移 与 复制/移动 同义。
//
// 句柄用 object.Dict 承载：隐藏键 __HANDLE__ 标记类型，其余键为方法闭包。
// evaluator 对 __HANDLE__=="FILE" 的字典拒绝落到“字典内置方法/属性”，未知成员显式报错，
// 避免 h.长度 之类的调用被静默解释成字典尺寸。

import (
	"fmt"
	"io"
	"os"
	"path/filepath"
	"syscall"

	"xuantie/object"
)

// xtFileHandle 是解释器侧的文件句柄，能力位与 runtime 的 XTFile(readable/writable) 对齐。
// eof 对应 C 的 feof 指示位：读操作撞到 EOF 后置位，fseek 类操作清除。
type xtFileHandle struct {
	f        *os.File
	readable bool
	writable bool
	closed   bool
	eof      bool
}

func fileOK(v object.Object) *object.Result {
	return &object.Result{IsSuccess: true, Value: v}
}

// fileFail 失败 结果：.错误 用字符串承载（与编译通道 runtime 的 Result.Error 同为文本）。
// 不用 object.Error：解释器把 Error 对象当"异常传播载体"，一旦参与表达式（拼接/传参）就
// 中止程序；而文档承诺 文件.* 失败不炸程序、调用方可以拼错误文本。字符串错误可正常
// 参与 &、.包含?、.字节数 等操作。
func fileFail(format string, a ...interface{}) *object.Result {
	return &object.Result{IsSuccess: false, Error: &object.String{Value: fmt.Sprintf(format, a...)}}
}

// fileHandleOf 取出 __HANDLE__=="FILE" 的句柄字典；不是句柄返回 false。
func fileHandleOf(obj object.Object) (*object.Dict, bool) {
	dict, ok := obj.(*object.Dict)
	if !ok {
		return nil, false
	}
	h, ok := dict.Pairs["__HANDLE__"]
	if !ok {
		return nil, false
	}
	hs, ok := h.(*object.String)
	return dict, ok && hs.Value == "FILE"
}

// fileCloseBuiltin 取句柄字典里的 关闭 方法（文件.关闭 兼容名复用同一实现）。
func fileCloseBuiltin(dict *object.Dict) object.Object {
	fn, ok := dict.Pairs["关闭"].(*object.Builtin)
	if !ok {
		return fileFail("不是文件句柄")
	}
	return fn.Fn()
}

func (fh *xtFileHandle) closedFail() *object.Result {
	return fileFail("句柄无效或已关闭")
}

func fileReadLine(fh *xtFileHandle) object.Object {
	if fh.closed {
		return fh.closedFail()
	}
	if !fh.readable {
		return fileFail("句柄不可读")
	}
	var buf []byte
	one := make([]byte, 1)
	for {
		n, err := fh.f.Read(one)
		if n > 0 {
			if one[0] == '\n' {
				break
			}
			buf = append(buf, one[0])
			continue
		}
		if err == io.EOF {
			fh.eof = true
			if len(buf) == 0 {
				return fileFail("已到文件尾")
			}
			break
		}
		if err != nil {
			return fileFail("读取失败: %s", err.Error())
		}
	}
	if n := len(buf); n > 0 && buf[n-1] == '\r' {
		buf = buf[:n-1]
	}
	return fileOK(&object.String{Value: string(buf)})
}

func fileReadAll(fh *xtFileHandle) object.Object {
	if fh.closed {
		return fh.closedFail()
	}
	if !fh.readable {
		return fileFail("句柄不可读")
	}
	data, err := io.ReadAll(fh.f)
	fh.eof = true
	if err != nil {
		return fileFail("读取失败: %s", err.Error())
	}
	return fileOK(&object.String{Value: string(data)})
}

func fileReadN(fh *xtFileHandle, want int64) object.Object {
	if fh.closed {
		return fh.closedFail()
	}
	if !fh.readable {
		return fileFail("句柄不可读")
	}
	if want < 0 {
		want = 0
	}
	// 与 runtime 的 malloc 失败路径对齐：超大请求显式报错，不让 Go make 直接 panic。
	if want > 1<<30 {
		return fileFail("读字节失败: 请求长度过大 (%d)", want)
	}
	buf := make([]byte, want)
	got := 0
	for got < len(buf) {
		n, err := fh.f.Read(buf[got:])
		got += n
		if err == io.EOF {
			fh.eof = true
			break
		}
		if err != nil {
			return fileFail("读取失败: %s", err.Error())
		}
		if n == 0 {
			break
		}
	}
	return fileOK(&object.String{Value: string(buf[:got])})
}

// fileWriteCommon 对应 runtime _xt_file_write_common：内容必须是字符串；
// 写行在内容后补一个 \n（二进制语义，不翻译 \r\n）。
func fileWriteCommon(fh *xtFileHandle, content object.Object, withLF bool) object.Object {
	if fh.closed {
		return fh.closedFail()
	}
	if !fh.writable {
		return fileFail("句柄不可写")
	}
	s, ok := content.(*object.String)
	if !ok {
		return fileFail("内容必须是字符串")
	}
	data := []byte(s.Value)
	for len(data) > 0 {
		n, err := fh.f.Write(data)
		data = data[n:]
		if err != nil {
			return fileFail("写入失败: %s", err.Error())
		}
		if n == 0 {
			return fileFail("写入失败: 短写")
		}
	}
	if withLF {
		if _, err := fh.f.Write([]byte{'\n'}); err != nil {
			return fileFail("写入失败: %s", err.Error())
		}
	}
	return fileOK(&object.Boolean{Value: true})
}

func fileSeek(fh *xtFileHandle, offset int64) object.Object {
	if fh.closed {
		return fh.closedFail()
	}
	if offset < 0 {
		return fileFail("偏移不能为负")
	}
	if _, err := fh.f.Seek(offset, io.SeekStart); err != nil {
		return fileFail("移动读写位置失败: %s", err.Error())
	}
	fh.eof = false
	return fileOK(&object.Boolean{Value: true})
}

func fileSeekEnd(fh *xtFileHandle) object.Object {
	if fh.closed {
		return fh.closedFail()
	}
	if _, err := fh.f.Seek(0, io.SeekEnd); err != nil {
		return fileFail("移动读写位置失败: %s", err.Error())
	}
	fh.eof = false
	return fileOK(&object.Boolean{Value: true})
}

func fileTell(fh *xtFileHandle) object.Object {
	if fh.closed {
		return fh.closedFail()
	}
	pos, err := fh.f.Seek(0, io.SeekCurrent)
	if err != nil {
		return fileFail("取读写位置失败: %s", err.Error())
	}
	return fileOK(&object.Integer{Value: pos})
}

func fileLength(fh *xtFileHandle) object.Object {
	if fh.closed {
		return fh.closedFail()
	}
	cur, err := fh.f.Seek(0, io.SeekCurrent)
	if err != nil {
		return fileFail("取文件长度失败: %s", err.Error())
	}
	end, err := fh.f.Seek(0, io.SeekEnd)
	if err != nil {
		return fileFail("取文件长度失败: %s", err.Error())
	}
	if _, err := fh.f.Seek(cur, io.SeekStart); err != nil {
		return fileFail("取文件长度失败: %s", err.Error())
	}
	return fileOK(&object.Integer{Value: end})
}

func fileEOF(fh *xtFileHandle) object.Object {
	// 与 runtime xt_file_eof 一致：非法/已关闭句柄返回 真（该接口没有错误通道）。
	if fh.closed || fh.f == nil {
		return &object.Boolean{Value: true}
	}
	return &object.Boolean{Value: fh.eof}
}

func fileFlush(fh *xtFileHandle) object.Object {
	if fh.closed {
		return fh.closedFail()
	}
	// 只读句柄无写缓冲，fflush 为空操作——与 runtime 一致。
	if !fh.writable {
		return fileOK(&object.Boolean{Value: true})
	}
	if err := fh.f.Sync(); err != nil {
		return fileFail("刷新失败: %s", err.Error())
	}
	return fileOK(&object.Boolean{Value: true})
}

func fileClose(fh *xtFileHandle) object.Object {
	// 关闭幂等；与 runtime 一致，关闭动作本身恒返成功（错误无处上报也不改变状态）。
	if fh.closed {
		return fileOK(&object.Boolean{Value: true})
	}
	fh.closed = true
	if fh.f != nil {
		_ = fh.f.Close()
		fh.f = nil
	}
	return fileOK(&object.Boolean{Value: true})
}

// newFileHandleDict 造句柄字典。方法闭包捕获 fh；GC 回收字典时 fh 一并不可达，
// 进程退出由操作系统回收文件描述符（解释器没有编译通道的 ARC 析构链）。
func newFileHandleDict(fh *xtFileHandle) *object.Dict {
	d := &object.Dict{Pairs: make(map[string]object.Object)}
	d.Pairs["__HANDLE__"] = &object.String{Value: "FILE"}
	d.Pairs["读一行"] = &object.Builtin{Fn: func(args ...object.Object) object.Object {
		if len(args) != 0 {
			return fileFail("读一行 期望 0 个参数")
		}
		return fileReadLine(fh)
	}}
	d.Pairs["读全部"] = &object.Builtin{Fn: func(args ...object.Object) object.Object {
		if len(args) != 0 {
			return fileFail("读全部 期望 0 个参数")
		}
		return fileReadAll(fh)
	}}
	d.Pairs["读字节"] = &object.Builtin{Fn: func(args ...object.Object) object.Object {
		if len(args) != 1 {
			return fileFail("读字节 期望 1 个参数 (n)")
		}
		n, ok := args[0].(*object.Integer)
		if !ok {
			return fileFail("读字节 的参数必须是整数")
		}
		return fileReadN(fh, n.Value)
	}}
	d.Pairs["写文本"] = &object.Builtin{Fn: func(args ...object.Object) object.Object {
		if len(args) != 1 {
			return fileFail("写文本 期望 1 个参数 (内容)")
		}
		return fileWriteCommon(fh, args[0], false)
	}}
	d.Pairs["写行"] = &object.Builtin{Fn: func(args ...object.Object) object.Object {
		if len(args) != 1 {
			return fileFail("写行 期望 1 个参数 (内容)")
		}
		return fileWriteCommon(fh, args[0], true)
	}}
	d.Pairs["移动位置"] = &object.Builtin{Fn: func(args ...object.Object) object.Object {
		if len(args) != 1 {
			return fileFail("移动位置 期望 1 个参数 (偏移)")
		}
		off, ok := args[0].(*object.Integer)
		if !ok {
			return fileFail("移动位置 的参数必须是整数")
		}
		return fileSeek(fh, off.Value)
	}}
	d.Pairs["到文件尾"] = &object.Builtin{Fn: func(args ...object.Object) object.Object {
		if len(args) != 0 {
			return fileFail("到文件尾 期望 0 个参数")
		}
		return fileSeekEnd(fh)
	}}
	d.Pairs["取位置"] = &object.Builtin{Fn: func(args ...object.Object) object.Object {
		if len(args) != 0 {
			return fileFail("取位置 期望 0 个参数")
		}
		return fileTell(fh)
	}}
	d.Pairs["取长度"] = &object.Builtin{Fn: func(args ...object.Object) object.Object {
		if len(args) != 0 {
			return fileFail("取长度 期望 0 个参数")
		}
		return fileLength(fh)
	}}
	d.Pairs["尾?"] = &object.Builtin{Fn: func(args ...object.Object) object.Object {
		if len(args) != 0 {
			return fileFail("尾? 期望 0 个参数")
		}
		return fileEOF(fh)
	}}
	d.Pairs["刷新"] = &object.Builtin{Fn: func(args ...object.Object) object.Object {
		if len(args) != 0 {
			return fileFail("刷新 期望 0 个参数")
		}
		return fileFlush(fh)
	}}
	d.Pairs["关闭"] = &object.Builtin{Fn: func(args ...object.Object) object.Object {
		if len(args) != 0 {
			return fileFail("关闭 期望 0 个参数")
		}
		return fileClose(fh)
	}}
	return d
}

// fileOpenHandle 按编译通道的 5 种模式打开文件。
// 模式语义与 runtime xt_file_open 完全一致：
//
//	"读"   rb  只读，文件须存在
//	"写"   wb  只写，截断/新建
//	"追加" ab  只写追加，文件不存在则新建
//	"读写" r+b 可读可写，文件须存在
//	"写读" w+b 可读写，截断/新建
func fileOpenHandle(path, mode string) *object.Result {
	var f *os.File
	var err error
	var readable, writable bool
	switch mode {
	case "读":
		readable = true
		f, err = os.Open(path)
	case "写":
		writable = true
		f, err = os.OpenFile(path, os.O_WRONLY|os.O_CREATE|os.O_TRUNC, 0644)
	case "追加":
		writable = true
		f, err = os.OpenFile(path, os.O_WRONLY|os.O_CREATE|os.O_APPEND, 0644)
	case "读写":
		readable = true
		writable = true
		f, err = os.OpenFile(path, os.O_RDWR, 0)
	case "写读":
		readable = true
		writable = true
		f, err = os.OpenFile(path, os.O_RDWR|os.O_CREATE|os.O_TRUNC, 0644)
	default:
		return fileFail("模式无效(可用: 读/写/追加/读写/写读)")
	}
	if err != nil {
		return fileFail("无法打开文件: %s", err.Error())
	}
	fh := &xtFileHandle{f: f, readable: readable, writable: writable}
	return fileOK(newFileHandleDict(fh))
}

// ---- 命名空间函数 ----

func fileRead(args ...object.Object) object.Object {
	if len(args) != 1 {
		return fileFail("读 期望 1 个参数 (路径)")
	}
	p, ok := args[0].(*object.String)
	if !ok {
		return fileFail("参数必须是字符串路径")
	}
	content, err := os.ReadFile(p.Value)
	if err != nil {
		return fileFail("读取文件失败: 找不到文件或无法读取 (%s)", p.Value)
	}
	return fileOK(&object.String{Value: string(content)})
}

// fileContentBytes 取写入内容：字符串按 UTF-8 原文；字节按二进制原文（issue #122 同口径）。
func fileContentBytes(obj object.Object) ([]byte, string) {
	switch v := obj.(type) {
	case *object.String:
		return []byte(v.Value), ""
	case *object.Bytes:
		return v.Value, ""
	default:
		return nil, "内容必须是字符串或字节"
	}
}

func fileWrite(args ...object.Object) object.Object {
	if len(args) != 2 {
		return fileFail("写 期望 2 个参数 (路径, 内容)")
	}
	p, ok := args[0].(*object.String)
	if !ok {
		return fileFail("参数 1 必须是字符串路径")
	}
	data, msg := fileContentBytes(args[1])
	if msg != "" {
		return fileFail("%s", msg)
	}
	if err := os.WriteFile(p.Value, data, 0644); err != nil {
		return fileFail("写入文件失败: 路径无效或无权限 (%s)", p.Value)
	}
	return fileOK(&object.Boolean{Value: true})
}

func fileAppend(args ...object.Object) object.Object {
	if len(args) != 2 {
		return fileFail("追加 期望 2 个参数 (路径, 内容)")
	}
	p, ok := args[0].(*object.String)
	if !ok {
		return fileFail("参数 1 必须是字符串路径")
	}
	data, msg := fileContentBytes(args[1])
	if msg != "" {
		return fileFail("%s", msg)
	}
	f, err := os.OpenFile(p.Value, os.O_WRONLY|os.O_CREATE|os.O_APPEND, 0644)
	if err != nil {
		return fileFail("追加文件失败: 无法打开 (%s)", p.Value)
	}
	for len(data) > 0 {
		n, werr := f.Write(data)
		data = data[n:]
		if werr != nil {
			_ = f.Close()
			return fileFail("追加文件失败: %s", werr.Error())
		}
		if n == 0 {
			_ = f.Close()
			return fileFail("追加文件失败: 短写")
		}
	}
	if err := f.Close(); err != nil {
		return fileFail("追加文件失败: %s", err.Error())
	}
	return fileOK(&object.Boolean{Value: true})
}

func fileDelete(args ...object.Object) object.Object {
	if len(args) != 1 {
		return fileFail("删 期望 1 个参数 (路径)")
	}
	p, ok := args[0].(*object.String)
	if !ok {
		return fileFail("参数必须是字符串路径")
	}
	if _, err := os.Stat(p.Value); err != nil {
		if os.IsNotExist(err) {
			return fileFail("文件不存在，无法删除 (%s)", p.Value)
		}
		return fileFail("无法访问文件 (%s)", p.Value)
	}
	if err := os.Remove(p.Value); err != nil {
		return fileFail("删除文件失败: %v", err)
	}
	return fileOK(&object.Boolean{Value: true})
}

func fileExists(args ...object.Object) object.Object {
	if len(args) != 1 {
		return fileFail("存在? 期望 1 个参数 (路径)")
	}
	p, ok := args[0].(*object.String)
	if !ok {
		return fileFail("参数必须是字符串路径")
	}
	_, err := os.Stat(p.Value)
	return &object.Boolean{Value: err == nil}
}

// fileErrno 从 Go 错误里取系统 errno（与 runtime 文件.信息 的 错误码 同源）。
func fileErrno(err error) int {
	switch e := err.(type) {
	case *os.PathError:
		if ne, ok := e.Err.(syscall.Errno); ok {
			return int(ne)
		}
	case *os.LinkError:
		if ne, ok := e.Err.(syscall.Errno); ok {
			return int(ne)
		}
	case syscall.Errno:
		return int(e)
	}
	return 0
}

func fileParentExists(path string) bool {
	dir := filepath.Dir(path)
	if dir == "." || dir == string(filepath.Separator) || dir == path {
		return true
	}
	st, err := os.Stat(dir)
	return err == nil && st.IsDir()
}

func fileInfo(args ...object.Object) object.Object {
	pairs := make(map[string]object.Object)
	put := func(path string, isFile, isDir, exists bool, typ string, code int, msg string) object.Object {
		pairs["存在"] = &object.Boolean{Value: exists}
		pairs["是文件"] = &object.Boolean{Value: isFile}
		pairs["是目录"] = &object.Boolean{Value: isDir}
		pairs["类型"] = &object.String{Value: typ}
		pairs["错误码"] = &object.Integer{Value: int64(code)}
		pairs["错误"] = &object.String{Value: msg}
		return &object.Dict{Pairs: pairs}
	}
	if len(args) != 1 {
		return put("", false, false, false, "不存在", 22, "路径无效")
	}
	p, ok := args[0].(*object.String)
	if !ok {
		return put("", false, false, false, "不存在", 22, "路径无效")
	}
	st, err := os.Stat(p.Value)
	if err == nil {
		typ := "其他"
		isfile := st.Mode().IsRegular()
		isdir := st.IsDir()
		if isfile {
			typ = "文件"
		} else if isdir {
			typ = "目录"
		}
		return put(p.Value, isfile, isdir, true, typ, 0, "")
	}
	code := fileErrno(err)
	reason := "目标不存在"
	if !fileParentExists(p.Value) {
		reason = "父目录不存在"
	}
	sysMsg := ""
	if code != 0 {
		sysMsg = syscall.Errno(code).Error()
	}
	msg := fmt.Sprintf("%s (错误码 %d: %s)", reason, code, sysMsg)
	return put(p.Value, false, false, false, "不存在", code, msg)
}

func fileIsFile(args ...object.Object) object.Object {
	// 与 runtime xt_file_is_file 一致：只做精确类型判定，非字符串/不存在均返 假。
	if len(args) != 1 {
		return &object.Boolean{Value: false}
	}
	p, ok := args[0].(*object.String)
	if !ok {
		return &object.Boolean{Value: false}
	}
	st, err := os.Stat(p.Value)
	return &object.Boolean{Value: err == nil && st.Mode().IsRegular()}
}

func fileIsDir(args ...object.Object) object.Object {
	if len(args) != 1 {
		return &object.Boolean{Value: false}
	}
	p, ok := args[0].(*object.String)
	if !ok {
		return &object.Boolean{Value: false}
	}
	st, err := os.Stat(p.Value)
	return &object.Boolean{Value: err == nil && st.IsDir()}
}

func fileMakeDir(args ...object.Object) object.Object {
	if len(args) != 1 {
		return fileFail("建目录 期望 1 个参数 (路径)")
	}
	p, ok := args[0].(*object.String)
	if !ok {
		return fileFail("参数必须是字符串路径")
	}
	// 与 runtime xt_dir_make 一致：单层 mkdir，已存在/无权即失败。
	if err := os.Mkdir(p.Value, 0755); err != nil {
		return fileFail("创建目录失败(已存在或无权): %s", p.Value)
	}
	return fileOK(&object.Boolean{Value: true})
}

func fileRemoveDir(args ...object.Object) object.Object {
	if len(args) != 1 {
		return fileFail("删目录 期望 1 个参数 (路径)")
	}
	p, ok := args[0].(*object.String)
	if !ok {
		return fileFail("参数必须是字符串路径")
	}
	st, err := os.Stat(p.Value)
	if err != nil || !st.IsDir() {
		return fileFail("删除目录失败(非空或不存在): %s", p.Value)
	}
	if err := os.Remove(p.Value); err != nil {
		return fileFail("删除目录失败(非空或不存在): %s", p.Value)
	}
	return fileOK(&object.Boolean{Value: true})
}

func fileCopy(args ...object.Object) object.Object {
	if len(args) != 2 {
		return fileFail("复制 期望 2 个参数 (源, 目标)")
	}
	sp, ok1 := args[0].(*object.String)
	dp, ok2 := args[1].(*object.String)
	if !ok1 || !ok2 {
		return fileFail("参数必须是字符串路径")
	}
	in, err := os.Open(sp.Value)
	if err != nil {
		return fileFail("无法打开源文件: %s", sp.Value)
	}
	out, err := os.Create(dp.Value)
	if err != nil {
		_ = in.Close()
		return fileFail("无法创建目标文件: %s", dp.Value)
	}
	ioerr := false
	buf := make([]byte, 8192) // 与 runtime 同款 8KB 流式缓冲
	for {
		n, rerr := in.Read(buf)
		if n > 0 {
			if _, werr := out.Write(buf[:n]); werr != nil {
				ioerr = true
				break
			}
		}
		if rerr == io.EOF {
			break
		}
		if rerr != nil {
			ioerr = true
			break
		}
		if n == 0 {
			break
		}
	}
	if err := in.Close(); err != nil {
		ioerr = true
	}
	if err := out.Close(); err != nil {
		ioerr = true
	}
	if ioerr {
		return fileFail("复制过程读写错误")
	}
	return fileOK(&object.Boolean{Value: true})
}

func fileMove(args ...object.Object) object.Object {
	if len(args) != 2 {
		return fileFail("移动 期望 2 个参数 (源, 目标)")
	}
	sp, ok1 := args[0].(*object.String)
	dp, ok2 := args[1].(*object.String)
	if !ok1 || !ok2 {
		return fileFail("参数必须是字符串路径")
	}
	if err := os.Rename(sp.Value, dp.Value); err != nil {
		return fileFail("移动/更名失败(跨盘移动请用 复制+删除)")
	}
	return fileOK(&object.Boolean{Value: true})
}

func fileSize(args ...object.Object) object.Object {
	if len(args) != 1 {
		return fileFail("尺寸 期望 1 个参数 (路径)")
	}
	p, ok := args[0].(*object.String)
	if !ok {
		return fileFail("参数必须是字符串路径")
	}
	st, err := os.Stat(p.Value)
	if err != nil {
		return fileFail("无法获取文件信息")
	}
	return fileOK(&object.Integer{Value: st.Size()})
}

func fileMTime(args ...object.Object) object.Object {
	if len(args) != 1 {
		return fileFail("修改时间 期望 1 个参数 (路径)")
	}
	p, ok := args[0].(*object.String)
	if !ok {
		return fileFail("参数必须是字符串路径")
	}
	st, err := os.Stat(p.Value)
	if err != nil {
		return fileFail("无法获取文件信息")
	}
	return fileOK(&object.Integer{Value: st.ModTime().Unix()}) // 秒，与 runtime xt_file_mtime 一致
}

func fileChangeDir(args ...object.Object) object.Object {
	if len(args) != 1 {
		return fileFail("改目录 期望 1 个参数 (路径)")
	}
	p, ok := args[0].(*object.String)
	if !ok {
		return fileFail("参数必须是字符串路径")
	}
	if err := os.Chdir(p.Value); err != nil {
		return fileFail("改变目录失败: %s", p.Value)
	}
	return fileOK(&object.Boolean{Value: true})
}

// fileOpenNamed 是 文件.打开(2 参)；旧名 开 允许省略模式（缺省 "读"）。
func fileOpenNamed(args ...object.Object) object.Object {
	if len(args) != 2 {
		return fileFail("打开 期望 2 个参数 (路径, 模式)")
	}
	p, ok1 := args[0].(*object.String)
	m, ok2 := args[1].(*object.String)
	if !ok1 {
		return fileFail("参数 1 必须是字符串路径")
	}
	if !ok2 {
		return fileFail("参数 2 必须是字符串模式(读/写/追加/读写/写读)")
	}
	return fileOpenHandle(p.Value, m.Value)
}

func fileOpenLegacy(args ...object.Object) object.Object {
	if len(args) < 1 || len(args) > 2 {
		return fileFail("开 期望 1~2 个参数 (路径, 模式?)")
	}
	p, ok := args[0].(*object.String)
	if !ok {
		return fileFail("参数 1 必须是字符串路径")
	}
	mode := "读"
	if len(args) == 2 {
		m, ok := args[1].(*object.String)
		if !ok {
			return fileFail("参数 2 必须是字符串模式(读/写/追加/读写/写读)")
		}
		mode = m.Value
	}
	return fileOpenHandle(p.Value, mode)
}

func fileCloseNamed(args ...object.Object) object.Object {
	if len(args) != 1 {
		return fileFail("关闭 期望 1 个参数 (文件句柄)")
	}
	dict, ok := fileHandleOf(args[0])
	if !ok {
		return fileFail("不是文件句柄")
	}
	return fileCloseBuiltin(dict)
}

// fileCreateLegacy 旧名 建：新建空文件；已存在/父目录缺失即失败（旧占位实现恒返真）。
func fileCreateLegacy(args ...object.Object) object.Object {
	if len(args) != 1 {
		return fileFail("建 期望 1 个参数 (路径)")
	}
	p, ok := args[0].(*object.String)
	if !ok {
		return fileFail("参数必须是字符串路径")
	}
	f, err := os.OpenFile(p.Value, os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0644)
	if err != nil {
		return fileFail("创建文件失败(已存在或父目录不存在): %s", p.Value)
	}
	if err := f.Close(); err != nil {
		return fileFail("创建文件失败: %s", err.Error())
	}
	return fileOK(&object.Boolean{Value: true})
}

func fileBuiltin(fn object.BuiltinFunction) *object.Builtin {
	return &object.Builtin{Fn: fn}
}

// fileNamespace 构造解释器通道的 文件 命名空间（编译通道公开名 + 旧兼容别名）。
func fileNamespace() *object.Dict {
	return &object.Dict{Pairs: map[string]object.Object{
		// 编译通道公开名（xuantie_compiler/编译.xt 注册 + GUIDE/关键字/文件.md）
		"打开":   fileBuiltin(fileOpenNamed),
		"关闭":   fileBuiltin(fileCloseNamed),
		"读":    fileBuiltin(fileRead),
		"写":    fileBuiltin(fileWrite),
		"追加":   fileBuiltin(fileAppend),
		"删":    fileBuiltin(fileDelete),
		"存在?":  fileBuiltin(fileExists),
		"信息":   fileBuiltin(fileInfo),
		"是文件?": fileBuiltin(fileIsFile),
		"是目录?": fileBuiltin(fileIsDir),
		"建目录":  fileBuiltin(fileMakeDir),
		"删目录":  fileBuiltin(fileRemoveDir),
		"复制":   fileBuiltin(fileCopy),
		"移动":   fileBuiltin(fileMove),
		"尺寸":   fileBuiltin(fileSize),
		"修改时间": fileBuiltin(fileMTime),
		"改目录":  fileBuiltin(fileChangeDir),
		// 旧名兼容别名（占位实现已删除，语义与编译通道同名项一致）
		"开": fileBuiltin(fileOpenLegacy),
		"关": fileBuiltin(fileCloseNamed),
		"添": fileBuiltin(fileAppend),
		"建": fileBuiltin(fileCreateLegacy),
		"拷": fileBuiltin(fileCopy),
		"移": fileBuiltin(fileMove),
	}}
}
