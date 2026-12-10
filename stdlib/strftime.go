package stdlib

// 时间格式串工具（issue #182）。
//
// 编译通道的 时.格式 走 C strftime（runtime xt_time_format），格式串是 "%Y-%m-%d %H:%M:%S"
// 这一套。解释器的旧接口 时.解析/时.格式化 用的是 Go 时间布局（"2006-01-02"），二者
// 同名近似、语义不同，是最容易静默错值的接缝。
//
// 本文件按以下规则收敛：
//   · 格式串含 '%' → 按 C strftime 指令集解释（格式化逐指令展开；解析先转成等价 Go 布局）；
//   · 格式串不含 '%' → 保持旧的 Go 布局语义，旧脚本行为不变；
//   · 遇到本实现不支持的 strftime 指令 → 显式报错，绝不原样吐出格式串充当结果。

import (
	"fmt"
	"strconv"
	"strings"
	"time"

	"xuantie/object"
)

// timeArgs 统一取 (时间戳, 格式串) 两参，返回明确的错误对象。
func timeArgs(args []object.Object, name string) (int64, string, *object.Error) {
	if len(args) != 2 {
		return 0, "", &object.Error{Message: fmt.Sprintf("%s 期望 2 个参数 (时间戳, 格式串)", name)}
	}
	ts, ok := args[0].(*object.Integer)
	if !ok {
		return 0, "", &object.Error{Message: "参数 1 必须是整数时间戳（秒）"}
	}
	f, ok := args[1].(*object.String)
	if !ok {
		return 0, "", &object.Error{Message: "参数 2 必须是字符串格式串"}
	}
	return ts.Value, f.Value, nil
}

// xtTimeFormatValue 把秒级时间戳按格式串格式化为文本。
func xtTimeFormatValue(ts int64, format string) (string, error) {
	t := time.Unix(ts, 0)
	if strings.ContainsRune(format, '%') {
		return xtTimeFormatStrftime(t, format)
	}
	return t.Format(format), nil
}

// xtTimeParseValue 把文本按格式串解析为时间；含 '%' 走 strftime 口径，否则走 Go 布局。
func xtTimeParseValue(text, format string) (time.Time, error) {
	if strings.ContainsRune(format, '%') {
		layout, err := xtStrftimeToGoLayout(format)
		if err != nil {
			return time.Time{}, err
		}
		return time.ParseInLocation(layout, text, time.Local)
	}
	return time.ParseInLocation(format, text, time.Local)
}

// xtTimeFormatStrftime 逐指令展开 C strftime 格式串（注释里列出的常用指令集）。
// 未知指令返回错误，调用方转成显式失败 结果。
func xtTimeFormatStrftime(t time.Time, format string) (string, error) {
	var b strings.Builder
	for i := 0; i < len(format); {
		if format[i] != '%' {
			j := i
			for j < len(format) && format[j] != '%' {
				j++
			}
			b.WriteString(format[i:j])
			i = j
			continue
		}
		if i+1 >= len(format) {
			return "", fmt.Errorf("格式串以 %% 结尾，缺少指令字符")
		}
		text, err := xtStrftimeDirective(t, format[i+1])
		if err != nil {
			return "", err
		}
		b.WriteString(text)
		i += 2
	}
	return b.String(), nil
}

func xtStrftimeDirective(t time.Time, c byte) (string, error) {
	switch c {
	case '%':
		return "%", nil
	case 'Y':
		return t.Format("2006"), nil
	case 'y':
		return t.Format("06"), nil
	case 'C':
		return fmt.Sprintf("%02d", t.Year()/100), nil
	case 'm':
		return t.Format("01"), nil
	case 'd':
		return t.Format("02"), nil
	case 'e':
		return t.Format("_2"), nil
	case 'H':
		return t.Format("15"), nil
	case 'k':
		return fmt.Sprintf("%2d", t.Hour()), nil
	case 'I':
		return t.Format("03"), nil
	case 'l':
		h := t.Hour() % 12
		if h == 0 {
			h = 12
		}
		return fmt.Sprintf("%2d", h), nil
	case 'M':
		return t.Format("04"), nil
	case 'S':
		return t.Format("05"), nil
	case 'p':
		return t.Format("PM"), nil
	case 'P':
		return t.Format("pm"), nil
	case 'a':
		return t.Format("Mon"), nil
	case 'A':
		return t.Format("Monday"), nil
	case 'b', 'h':
		return t.Format("Jan"), nil
	case 'B':
		return t.Format("January"), nil
	case 'j':
		return t.Format("002"), nil
	case 'w':
		return strconv.Itoa(int(t.Weekday())), nil
	case 'u':
		wd := int(t.Weekday())
		if wd == 0 {
			wd = 7
		}
		return strconv.Itoa(wd), nil
	case 'U':
		yday := t.YearDay() - 1
		return fmt.Sprintf("%02d", (yday+7-int(t.Weekday()))/7), nil
	case 'W':
		yday := t.YearDay() - 1
		mondayOffset := (int(t.Weekday()) + 6) % 7
		return fmt.Sprintf("%02d", (yday+7-mondayOffset)/7), nil
	case 'V':
		_, week := t.ISOWeek()
		return fmt.Sprintf("%02d", week), nil
	case 's':
		return strconv.FormatInt(t.Unix(), 10), nil
	case 'z':
		return t.Format("-0700"), nil
	case 'Z':
		return t.Format("MST"), nil
	case 'F':
		return t.Format("2006-01-02"), nil
	case 'T':
		return t.Format("15:04:05"), nil
	case 'R':
		return t.Format("15:04"), nil
	case 'D':
		return t.Format("01/02/06"), nil
	case 'r':
		return t.Format("03:04:05 PM"), nil
	case 'c':
		return t.Format("Mon Jan _2 15:04:05 2006"), nil
	case 'x':
		return t.Format("01/02/06"), nil
	case 'X':
		return t.Format("15:04:05"), nil
	case 'n':
		return "\n", nil
	case 't':
		return "\t", nil
	default:
		return "", fmt.Errorf("不支持 strftime 指令 %%%c（可用：%%Y %%y %%m %%d %%e %%H %%I %%M %%S %%p %%a %%A %%b %%B %%j %%w %%u %%U %%W %%V %%s %%z %%Z %%F %%T %%R %%D %%r %%c %%x %%X %%n %%t %%%%）", c)
	}
}

// xtStrftimeToGoLayout 把 C strftime 格式串转成等价 Go 时间布局，供 time.Parse 使用。
// 只在 时.解析 的 strftime 分支使用；格式化走逐指令展开（不经过布局串，字面数字不会被
// Go 布局误当指令）。
func xtStrftimeToGoLayout(format string) (string, error) {
	var b strings.Builder
	for i := 0; i < len(format); {
		if format[i] != '%' {
			j := i
			for j < len(format) && format[j] != '%' {
				j++
			}
			lit := format[i:j]
			if xtLayoutLiteralRisky(lit) {
				return "", fmt.Errorf("格式串字面段 %q 含 Go 布局保留记号，无法安全转换；请把该字面部分移出格式串", lit)
			}
			b.WriteString(lit)
			i = j
			continue
		}
		if i+1 >= len(format) {
			return "", fmt.Errorf("格式串以 %% 结尾，缺少指令字符")
		}
		conv, ok := xtStrftimeParseLayout(format[i+1])
		if !ok {
			return "", fmt.Errorf("时.解析 不支持 strftime 指令 %%%c（%s）", format[i+1],
				"可解析指令：%Y %y %m %d %e %H %I %M %S %p %a %A %b %B %j %z %Z %F %T %R %D %r %c %x %X %n %t %%")
		}
		b.WriteString(conv)
		i += 2
	}
	return b.String(), nil
}

// xtStrftimeParseLayout 返回可被 time.Parse 识别的等价布局片段。
func xtStrftimeParseLayout(c byte) (string, bool) {
	switch c {
	case '%':
		return "%", true
	case 'Y':
		return "2006", true
	case 'y':
		return "06", true
	case 'm':
		return "01", true
	case 'd':
		return "02", true
	case 'e':
		return "_2", true
	case 'H':
		return "15", true
	case 'I':
		return "03", true
	case 'M':
		return "04", true
	case 'S':
		return "05", true
	case 'p':
		return "PM", true
	case 'a':
		return "Mon", true
	case 'A':
		return "Monday", true
	case 'b', 'h':
		return "Jan", true
	case 'B':
		return "January", true
	case 'j':
		return "002", true
	case 'z':
		return "-0700", true
	case 'Z':
		return "MST", true
	case 'F':
		return "2006-01-02", true
	case 'T':
		return "15:04:05", true
	case 'R':
		return "15:04", true
	case 'D':
		return "01/02/06", true
	case 'r':
		return "03:04:05 PM", true
	case 'c':
		return "Mon Jan _2 15:04:05 2006", true
	case 'x':
		return "01/02/06", true
	case 'X':
		return "15:04:05", true
	case 'n':
		return "\n", true
	case 't':
		return "\t", true
	default:
		return "", false
	}
}

// xtLayoutLiteralRisky 判断字面段是否含 Go 布局保留记号。
// Go 布局没有转义机制：字面串里出现 "2006"/"01"/"2"/"Jan" 等记号会被 time.Parse 当指令，
// 解析结果会静默错位。此类格式串明确报错，而不是给出错值。
func xtLayoutLiteralRisky(lit string) bool {
	for _, r := range lit {
		if r >= '0' && r <= '9' {
			return true
		}
	}
	for _, token := range []string{"Jan", "January", "Mon", "Monday", "MST", "PM", "pm", "-0700", "Z07"} {
		if strings.Contains(lit, token) {
			return true
		}
	}
	return false
}
