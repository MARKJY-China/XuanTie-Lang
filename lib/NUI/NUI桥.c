// NUI桥.c — 玄铁 NUI 库 C 桥接层 v0.4.0
// 将 XuanTie 的 i64 标记值与 LVGL v9.6.0 互调。
// 对标:LVGL v9.6.0(配置见同目录 lv_conf.h;静态库 liblvgl.a 由 构建-lvgl.py 产出)
//
// 约定(与 渲染桥.c / SQLite桥.c 同款标记值模型):
//   整数: tagged = (raw << 1) | 1
//   布尔: 真 = 0x4,假 = 0x2(也接受标记整数 1/0)
//   字符串: XTString 对象指针(type_id = 3)
//   浮点: XTFloat 对象指针(type_id = 2)
//   函数: XTFunction 对象指针(type_id = 9)
//
// 返回值编码(沿 issue #44 的约定):只返回标记整数、玄铁对象或 真/假/空,绝不返回裸 C 指针。
//   控件句柄 = 标记整数,内含「槽位号 + 代数」。控件被删除(含被父控件连带删除)时槽位置空、
//   代数加一,旧句柄随即失效:拿已删除控件的句柄继续操作会明确报错退出,而不是崩溃。
//
// 编译(Windows 必须用 TDM-GCC 10.3,与玄铁链接器同 ABI,见契约 rendering-bridge-abi):
//   C:\TDM-GCC-64\bin\gcc.exe -c -O2 -std=gnu11 -DLV_CONF_INCLUDE_SIMPLE -DLV_DISABLE_API_MAPPING ^
//       -Ilib/NUI -Itemp/lvgl-src -Itemp/lvgl-src/src -Ilib/渲染 -o lib/NUI/NUI桥.o lib/NUI/NUI桥.c
// 链接:经 tiepm.toml 的 [原生] 对象 并入;NUI桥.o 必须排在 liblvgl.a 之前,也排在 渲染桥.o 与
// libraylib.a 之前(窗口宿主用 raylib;NUI.xt 引 "渲染" 把渲染桥与 raylib 并入链接)。
// 改了本文件必须重建 NUI桥.o(只改 .c 不重建 .o 等于没改,issue #67 同类事故)。

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <wchar.h>

#if defined(_WIN32)
// Win32 宽字符接口前向声明(不包含 <windows.h>:日后接入 raylib 时两者冲突,见 渲染桥.c)
typedef unsigned short XT_WCHAR;
typedef void* XT_HANDLE;
__declspec(dllimport) int __stdcall MultiByteToWideChar(unsigned int codePage, unsigned long flags,
                                                         const char* src, int srcLen, XT_WCHAR* dst, int dstLen);
#endif

#include "lvgl.h"
#include "raylib.h"   // 窗口宿主(链接时由 渲染库 提供 渲染桥.o + libraylib.a;NUI.xt 引 "渲染")

// 渲染桥导出的输入法钩子(本文件不重复实现 Win32 IME;由 渲染桥.o 提供;非 Windows 为空实现)
extern uintptr_t XT_IME_Hook(void);
extern uintptr_t XT_IME_GetComp(void);
extern uintptr_t XT_IME_Enable(uintptr_t on);
extern void XT_SetIMEPos(uintptr_t x, uintptr_t y);

// ============================================================
// 标记值
// ============================================================
#define XT_TAG_INT     0x1ULL
#define XT_FROM_INT(i) (((uintptr_t)(i) << 1) | XT_TAG_INT)
#define XT_TO_INT(v)   ((int64_t)((intptr_t)(v) >> 1))
#define XT_TRUE        ((uintptr_t)0x4ULL)
#define XT_FALSE       ((uintptr_t)0x2ULL)
#define XT_NULLV       ((uintptr_t)0x0ULL)

#define XT_TYPE_FLOAT    2
#define XT_TYPE_STRING   3
#define XT_TYPE_FUNCTION 9

typedef struct {
    uint32_t magic;
    uint32_t ref_count;
    uint32_t type_id;
    char*    data;
    size_t   length;
    size_t   capacity;
    uint8_t  data_in_arena;
} XTString;

typedef struct {
    uint32_t magic;
    uint32_t ref_count;
    uint32_t type_id;
    double   value;
} XTFloat;

typedef struct {
    uint32_t magic;
    uint32_t ref_count;
    uint32_t type_id;
} XTObject;

#define IS_INT(v)   (((uintptr_t)(v) & XT_TAG_INT) != 0)
#define IS_REAL(v)  ((((uintptr_t)(v) & XT_TAG_INT) == 0) && (v) > 4096)

// === 玄铁 runtime 导出(由 xt_runtime.o 提供) ===
extern void*     xt_string_new(const char*);
extern void*     xt_string_new_len(const char*, size_t);
extern void*     xt_dict_new(size_t);
extern void     xt_dict_set(uintptr_t, uintptr_t, uintptr_t);
extern void      xt_retain(uintptr_t);
extern void      xt_release(uintptr_t);
extern uintptr_t xt_closure_call1(uintptr_t, uintptr_t);

// ============================================================
// 参数取值
// ============================================================

// 取 UTF-8 字符串;非字符串实参按空串(调用方的字符串均为 LVGL 内部复制,不持有玄铁对象)
static const char* xt_cstr(uintptr_t v) {
    if (IS_REAL(v)) {
        XTObject* o = (XTObject*)v;
        if (o->type_id == XT_TYPE_STRING) {
            XTString* s = (XTString*)v;
            return s->data ? s->data : "";
        }
    }
    return "";
}

// 取数值:标记整数与浮点对象通吃(与 渲染桥.c 的 xt_ni 同款),四舍五入到整数
static int64_t xt_num(uintptr_t v) {
    if (IS_INT(v)) return XT_TO_INT(v);
    if (IS_REAL(v)) {
        XTObject* o = (XTObject*)v;
        if (o->type_id == XT_TYPE_FLOAT) {
            return (int64_t)llround(((XTFloat*)v)->value);
        }
    }
    return 0;
}

// 取开关量:真/假 哨兵、标记整数、空 都认
static int xt_truth(uintptr_t v) {
    if (v == XT_TRUE) return 1;
    if (v == XT_NULLV || v == XT_FALSE) return 0;
    if (IS_INT(v)) return XT_TO_INT(v) != 0;
    if (IS_REAL(v)) {
        XTObject* o = (XTObject*)v;
        if (o->type_id == XT_TYPE_FLOAT) return ((XTFloat*)v)->value != 0.0;
    }
    return 1;
}

// 明确的编程错误:打印诊断并退出,不静默跳过
static void xt_nui_fail(const char* what, const char* fix) {
    fflush(stdout);
    fprintf(stderr, "[NUI][错误] %s\n  %s\n", what, fix);
    fflush(stderr);
    exit(1);
}

static void xt_nui_need_init(void) {
    if (!lv_is_initialized()) {
        xt_nui_fail("NUI 尚未初始化。", "请先调用 NUI.初始化()。");
    }
}

// 读文件全部字节(宽字符路径,支持中文路径);失败返回 NULL
static unsigned char* xt_read_file(const char* u8path, size_t* out_size) {
    FILE* f = NULL;
#if defined(_WIN32)
    XT_WCHAR wpath[1024];
    int wn = MultiByteToWideChar(65001 /*CP_UTF8*/, 0, u8path, -1, wpath, 1024);
    if (wn <= 0) return NULL;
    f = _wfopen(wpath, L"rb");
#else
    f = fopen(u8path, "rb");
#endif
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz <= 0) { fclose(f); return NULL; }
    if (fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
    unsigned char* buf = (unsigned char*)malloc((size_t)sz);
    if (!buf) { fclose(f); return NULL; }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) { free(buf); fclose(f); return NULL; }
    fclose(f);
    *out_size = (size_t)sz;
    return buf;
}

// ============================================================
// 显示(帧缓冲)
// ============================================================
// 一个显示对应一块整屏帧缓冲(XRGB8888,每像素 4 字节,字节序 B G R X)。
// LVGL 直接画进这块缓冲;取像素/保存位图/窗口上屏都从它读。
typedef struct {
    lv_display_t* disp;
    uint32_t*     pixels;
    int32_t       w;
    int32_t       h;
    int           dirty;   // 自上次 清脏 以来是否画过新帧
    int           windowed; // 1 = 由 创建窗口 建立的 raylib 窗口宿主;0 = 离屏显示
} XT_NUI_Display;

static XT_NUI_Display g_disp;

static void xt_nui_flush(lv_display_t* disp, const lv_area_t* area, uint8_t* px_map) {
    (void)area;
    (void)px_map;
    g_disp.dirty = 1;
    lv_display_flush_ready(disp);
}

static void xt_nui_register_custom_events(void);

// NUI 初始化:创建任何控件、显示、字体之前必须调用一次;重复调用无副作用
void xt_nui_init(void) {
    if (!lv_is_initialized()) lv_init();
    xt_nui_register_custom_events();   // 右键/自定义事件码需在控件登记事件之前注册
}

// 是否已初始化 → 布尔
uintptr_t xt_nui_is_init(void) {
    return lv_is_initialized() ? 1 : 0;
}

// 创建显示(宽, 高) → 显示句柄(当前只支持一个显示,重复创建报错)
uintptr_t xt_nui_display_create(uintptr_t w, uintptr_t h) {
    xt_nui_need_init();
    if (g_disp.disp) {
        xt_nui_fail("NUI 已有一个显示,不能重复创建。", "一个程序只创建一次显示;要换尺寸请重启程序。");
    }
    int64_t wi = xt_num(w), hi = xt_num(h);
    if (wi <= 0 || hi <= 0 || wi > 16384 || hi > 16384) {
        xt_nui_fail("创建显示 的宽、高必须是 1~16384 的正整数。", "检查传入的宽高。");
    }
    size_t bytes = (size_t)wi * (size_t)hi * 4;
    uint32_t* pixels = (uint32_t*)calloc(bytes, 1);
    if (!pixels) {
        xt_nui_fail("创建显示 分配帧缓冲失败。", "减小显示尺寸。");
    }
    lv_display_t* disp = lv_display_create((int32_t)wi, (int32_t)hi);
    if (!disp) {
        free(pixels);
        xt_nui_fail("创建显示 失败。", "LVGL 未能创建显示对象。");
    }
    lv_display_set_color_format(disp, LV_COLOR_FORMAT_XRGB8888);
    lv_display_set_buffers(disp, pixels, NULL, (uint32_t)bytes, LV_DISPLAY_RENDER_MODE_DIRECT);
    lv_display_set_flush_cb(disp, xt_nui_flush);
    memset(&g_disp, 0, sizeof(g_disp));
    g_disp.disp = disp;
    g_disp.pixels = pixels;
    g_disp.w = (int32_t)wi;
    g_disp.h = (int32_t)hi;
    return XT_FROM_INT(1);
}

// 推进毫秒(毫秒数):告诉 LVGL 过去了多久(动画、长按判定、刷新节流都靠它)
void xt_nui_tick_inc(uintptr_t ms) {
    xt_nui_need_init();
    int64_t v = xt_num(ms);
    lv_tick_inc((uint32_t)(v < 0 ? 0 : (v > 0x7FFFFFFF ? 0x7FFFFFFF : v)));
}

// 处理定时器():推进 LVGL 的定时器(刷新、动画、延时删除等) → 距下一次定时器的毫秒数
uintptr_t xt_nui_timer_handler(void) {
    xt_nui_need_init();
    return XT_FROM_INT((int64_t)lv_timer_handler());
}

// 立即刷新():不等刷新周期,立刻重画整屏
void xt_nui_refr_now(void) {
    xt_nui_need_init();
    lv_refr_now(NULL);
}

// 清脏():清除「有新帧」标记 → 布尔(清除前是否有新帧)
uintptr_t xt_nui_take_dirty(void) {
    int d = g_disp.dirty;
    g_disp.dirty = 0;
    return d ? 1 : 0;
}

static void xt_nui_need_display(void) {
    xt_nui_need_init();
    if (!g_disp.disp) {
        xt_nui_fail("NUI 还没有显示。", "请先调用 NUI.创建显示(宽, 高)。");
    }
}

// 取像素(x, y) → 整数颜色 0xRRGGBB(读取当前帧缓冲)
uintptr_t xt_nui_pixel(uintptr_t x, uintptr_t y) {
    xt_nui_need_display();
    int64_t px = xt_num(x), py = xt_num(y);
    if (px < 0 || py < 0 || px >= g_disp.w || py >= g_disp.h) {
        xt_nui_fail("取像素 的坐标超出显示范围。", "坐标必须在 0 ~ 宽-1、0 ~ 高-1 之间。");
    }
    return XT_FROM_INT((int64_t)(g_disp.pixels[py * g_disp.w + px] & 0xFFFFFFu));
}

// 保存位图(路径):把当前帧缓冲写成 32 位 BMP(供无窗口时人工查看效果)
void xt_nui_save_bmp(uintptr_t path) {
    xt_nui_need_display();
    const char* u8 = xt_cstr(path);
    if (!u8[0]) xt_nui_fail("保存位图 的路径必须是字符串。", "传入 BMP 文件路径。");
    FILE* f = NULL;
#if defined(_WIN32)
    XT_WCHAR wpath[1024];
    int wn = MultiByteToWideChar(65001, 0, u8, -1, wpath, 1024);
    if (wn <= 0) xt_nui_fail("保存位图 的路径编码无效。", "路径必须是合法的 UTF-8 字符串。");
    f = _wfopen(wpath, L"wb");
#else
    f = fopen(u8, "wb");
#endif
    if (!f) xt_nui_fail("保存位图 打不开文件。", "检查路径是否存在、是否有写入权限。");
    uint32_t w = (uint32_t)g_disp.w, h = (uint32_t)g_disp.h;
    uint32_t image_bytes = w * h * 4;
    uint32_t file_size = 14 + 40 + image_bytes;
    unsigned char hdr[54];
    memset(hdr, 0, sizeof(hdr));
    hdr[0] = 'B'; hdr[1] = 'M';
    hdr[2] = (unsigned char)file_size;        hdr[3] = (unsigned char)(file_size >> 8);
    hdr[4] = (unsigned char)(file_size >> 16); hdr[5] = (unsigned char)(file_size >> 24);
    hdr[10] = 54;
    hdr[14] = 40;
    hdr[18] = (unsigned char)w;  hdr[19] = (unsigned char)(w >> 8);  hdr[20] = (unsigned char)(w >> 16);  hdr[21] = (unsigned char)(w >> 24);
    hdr[22] = (unsigned char)h;  hdr[23] = (unsigned char)(h >> 8);  hdr[24] = (unsigned char)(h >> 16);  hdr[25] = (unsigned char)(h >> 24);
    hdr[26] = 1;
    hdr[28] = 32;
    hdr[34] = (unsigned char)image_bytes; hdr[35] = (unsigned char)(image_bytes >> 8);
    hdr[36] = (unsigned char)(image_bytes >> 16); hdr[37] = (unsigned char)(image_bytes >> 24);
    int ok = fwrite(hdr, 1, sizeof(hdr), f) == sizeof(hdr);
    // BMP 自下而上逐行存;帧缓冲每像素 4 字节 B G R X,与 32 位 BI_RGB 的 B G R A 排列一致,可整行照搬
    for (int32_t row = g_disp.h - 1; ok && row >= 0; row--) {
        ok = fwrite(g_disp.pixels + (size_t)row * g_disp.w, 4, (size_t)g_disp.w, f) == (size_t)g_disp.w;
    }
    if (fclose(f) != 0) ok = 0;
    if (!ok) xt_nui_fail("保存位图 写入失败。", "检查磁盘空间与文件是否被占用。");
}

// ============================================================
// 窗口宿主(raylib)
// ============================================================
// LVGL 只负责把控件画到内存帧缓冲;窗口、OpenGL 上下文、鼠标键盘事件与主循环由 raylib 充当宿主:
//   每帧: 同步输入法组合串 → lv_timer_handler(画进帧缓冲) → 脏帧上传纹理 → 画满窗口 →
//         EndDrawing(交换缓冲 + 泵事件) → 字符(转 UTF-8 打包键码)/特殊键入队(下一帧消费) +
//         滚轮滚动 + 右键三态事件
// 输入法(Windows):上屏字符经 raylib GetCharPressed(WM_CHAR) 收到;组合中串由 渲染桥 的
//   Win32 IME 钩子(XT_IME_*)取回,临时插进焦点编辑框做内联预编辑,提交或取消时再撤掉。

static int g_win_active = 0;
static Texture2D g_win_tex;
static lv_indev_t* g_win_mouse = NULL;
static lv_indev_t* g_win_keypad = NULL;
static uint32_t g_key_q[64];
static int g_key_head = 0, g_key_tail = 0;
static lv_obj_t* g_focus_textarea = NULL;
static char g_ime_prev[256];   // 上一帧插进编辑框的预编辑串(UTF-8)
static int g_ime_x = -1, g_ime_y = -1;   // 上次设置的候选窗位置
static float g_wheel_acc_x = 0.0f, g_wheel_acc_y = 0.0f;  // 滚轮累计(支持小数步进)
static uintptr_t g_rclick_handle = 0;   // 右键按下时命中的控件句柄(松开在同一控件上才算右键点击)
static int g_r_down_prev = 0;           // 上一帧右键按下状态(边缘检测)
static uint32_t g_evt_rpress = 0, g_evt_rrelease = 0, g_evt_rclick = 0;  // 右键自定义事件码(init 时注册)
static uintptr_t xt_nui_register(lv_obj_t* obj);
static lv_obj_t* xt_nui_try_obj(uintptr_t h);

// 屏幕坐标下找最深的可点击控件(与 LVGL 指针设备同一命中算法:sys → top → 活动屏幕 → bottom)
static lv_obj_t* xt_nui_search_under(lv_point_t pt) {
    if (!g_disp.disp) return NULL;
    lv_obj_t* o = lv_indev_search_obj(lv_display_get_layer_sys(g_disp.disp), &pt);
    if (o) return o;
    o = lv_indev_search_obj(lv_display_get_layer_top(g_disp.disp), &pt);
    if (o) return o;
    o = lv_indev_search_obj(lv_display_get_screen_active(g_disp.disp), &pt);
    if (o) return o;
    return lv_indev_search_obj(lv_display_get_layer_bottom(g_disp.disp), &pt);
}

// 鼠标滚轮:指针下是滚筒则切换选项;否则滚动最近的可滚动祖先(每步 40px,动画滚动)
static void xt_nui_apply_wheel(float wx, float wy) {
    if (!g_disp.disp) return;
    g_wheel_acc_x += wx;
    g_wheel_acc_y += wy;
    int steps_x = (int)g_wheel_acc_x;
    int steps_y = (int)g_wheel_acc_y;
    g_wheel_acc_x -= (float)steps_x;
    g_wheel_acc_y -= (float)steps_y;
    if (steps_x == 0 && steps_y == 0) return;
    Vector2 mp = GetMousePosition();
    lv_point_t pt = { (int32_t)mp.x, (int32_t)mp.y };
    lv_obj_t* hit = xt_nui_search_under(pt);
    if (!hit) return;
    if (steps_y != 0) {
        for (lv_obj_t* o = hit; o; o = lv_obj_get_parent(o)) {
            if (lv_obj_has_class(o, &lv_roller_class)) {
                int32_t cur = (int32_t)lv_roller_get_selected(o);
                int32_t cnt = (int32_t)lv_roller_get_option_count(o);
                int32_t next = cur - steps_y;   // 上滚(正步) = 上一项
                if (next < 0) next = 0;
                if (cnt > 0 && next >= cnt) next = cnt - 1;
                if (next != cur) lv_roller_set_selected(o, (uint32_t)next, LV_ANIM_OFF);
                return;
            }
        }
    }
    for (lv_obj_t* o = hit; o; o = lv_obj_get_parent(o)) {
        if (!lv_obj_is_scrollable(o)) continue;
        lv_obj_update_layout(o);
        lv_dir_t dir = lv_obj_get_scroll_dir(o);
        int32_t dx = 0, dy = 0;
        if (steps_y != 0 && (dir & LV_DIR_VER) && (lv_obj_get_scroll_top(o) > 0 || lv_obj_get_scroll_bottom(o) > 0)) {
            dy = steps_y * 40;   // 上滚(正)→ 子项下移(看上方内容)
        }
        if (steps_x != 0 && (dir & LV_DIR_HOR) && (lv_obj_get_scroll_left(o) > 0 || lv_obj_get_scroll_right(o) > 0)) {
            dx = -steps_x * 40;
        }
        if (dx != 0 || dy != 0) {
            lv_obj_scroll_by_bounded(o, dx, dy, LV_ANIM_ON);
            return;
        }
    }
}

static void xt_nui_push_key(uint32_t k) {
    int next = (g_key_tail + 1) % 64;
    if (next == g_key_head) return;   // 队列满(单帧超过 63 个输入事件):丢弃新键,不破坏队列
    g_key_q[g_key_tail] = k;
    g_key_tail = next;
}

// Unicode 码点 → LVGL 键码(LV_TXT_ENC_UTF8:UTF-8 字节按小端打包进 uint32)。
// LVGL 9.6 文本控件把按键码当已编码字符处理(与官方 Windows 驱动一致):
// 直接塞码点会把中文码点 0x4E2D 拆成 "-N" 两个 ASCII 字节。ASCII/控制码(<0x80)原样返回。
static uint32_t xt_nui_unicode_to_key(uint32_t cp) {
    if (cp < 0x80) return cp;
    if (cp < 0x800) {
        return ((cp >> 6) & 0x1F) | 0xC0u | (((cp & 0x3F) | 0x80u) << 8);
    }
    if (cp < 0x10000) {
        return ((cp >> 12) & 0x0F) | 0xE0u | ((((cp >> 6) & 0x3F) | 0x80u) << 8)
               | (((cp & 0x3F) | 0x80u) << 16);
    }
    if (cp < 0x110000) {
        return ((cp >> 18) & 0x07) | 0xF0u | ((((cp >> 12) & 0x3F) | 0x80u) << 8)
               | ((((cp >> 6) & 0x3F) | 0x80u) << 16) | (((cp & 0x3F) | 0x80u) << 24);
    }
    return 0;
}

// LVGL 键码(UTF-8 打包)→ Unicode 码点(供事件字典「键」给用户);控制码 <0x80 原样返回
static uint32_t xt_nui_key_to_unicode(uint32_t k) {
    if (k < 0x80) return k;
    uint32_t b0 = k & 0xFFu, b1 = (k >> 8) & 0xFFu, b2 = (k >> 16) & 0xFFu, b3 = (k >> 24) & 0xFFu;
    if ((b0 & 0xE0u) == 0xC0u) return ((b0 & 0x1Fu) << 6) | (b1 & 0x3Fu);
    if ((b0 & 0xF0u) == 0xE0u) return ((b0 & 0x0Fu) << 12) | ((b1 & 0x3Fu) << 6) | (b2 & 0x3Fu);
    if ((b0 & 0xF8u) == 0xF0u) return ((b0 & 0x07u) << 18) | ((b1 & 0x3Fu) << 12) | ((b2 & 0x3Fu) << 6) | (b3 & 0x3Fu);
    return k;
}

// raylib 键码 → LVGL 特殊键(LV_KEY_* 是 Unicode 控制码,与普通字符码点共用同一通道)
static uint32_t xt_nui_map_key(int k) {
    switch (k) {
        case KEY_BACKSPACE: return LV_KEY_BACKSPACE;
        case KEY_DELETE:    return LV_KEY_DEL;
        case KEY_ENTER:
        case KEY_KP_ENTER:  return LV_KEY_ENTER;
        case KEY_TAB:       return LV_KEY_NEXT;
        case KEY_ESCAPE:    return LV_KEY_ESC;
        case KEY_LEFT:      return LV_KEY_LEFT;
        case KEY_RIGHT:     return LV_KEY_RIGHT;
        case KEY_UP:        return LV_KEY_UP;
        case KEY_DOWN:      return LV_KEY_DOWN;
        case KEY_HOME:      return LV_KEY_HOME;
        case KEY_END:       return LV_KEY_END;
        default:            return 0;
    }
}

static void xt_nui_mouse_read(lv_indev_t* indev, lv_indev_data_t* data) {
    (void)indev;
    Vector2 p = GetMousePosition();
    data->point.x = (int32_t)p.x;
    data->point.y = (int32_t)p.y;
    data->state = IsMouseButtonDown(MOUSE_BUTTON_LEFT) ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

static void xt_nui_keypad_read(lv_indev_t* indev, lv_indev_data_t* data) {
    (void)indev;
    if (g_key_head != g_key_tail) {
        data->key = g_key_q[g_key_head];
        g_key_head = (g_key_head + 1) % 64;
        data->state = LV_INDEV_STATE_PRESSED;
        data->continue_reading = (g_key_head != g_key_tail);
    } else {
        data->key = 0;
        data->state = LV_INDEV_STATE_RELEASED;
        data->continue_reading = false;
    }
}

static uint32_t xt_nui_tick_cb(void) {
    return (uint32_t)(GetTime() * 1000.0);
}

static int xt_nui_utf8_count(const char* s) {
    int n = 0;
    for (const unsigned char* p = (const unsigned char*)s; *p; p++) {
        if ((*p & 0xC0) != 0x80) n++;
    }
    return n;
}

// 同步输入法预编辑串:组合串变化时,先删掉上一帧插入的字符,再插入当前组合串
static void xt_nui_sync_ime(void) {
    if (!g_focus_textarea) return;
    // 焦点编辑框位置可能因布局/滚动变化:候选窗位置跟着走
    lv_area_t fa;
    lv_obj_get_coords(g_focus_textarea, &fa);
    int fx = fa.x1 + 8, fy = fa.y2 + 4;
    if (fx != g_ime_x || fy != g_ime_y) {
        g_ime_x = fx; g_ime_y = fy;
        XT_SetIMEPos((uintptr_t)fx, (uintptr_t)fy);
    }
    uintptr_t comp_obj = XT_IME_GetComp();   // 新 XTString 对象,用完要还
    const char* comp = "";
    if (IS_REAL(comp_obj) && ((XTObject*)comp_obj)->type_id == XT_TYPE_STRING) {
        XTString* cs = (XTString*)comp_obj;
        if (cs->data) comp = cs->data;
    }
    if (strcmp(comp, g_ime_prev) != 0) {
        int oldn = xt_nui_utf8_count(g_ime_prev);
        for (int i = 0; i < oldn; i++) lv_textarea_delete_char(g_focus_textarea);
        if (comp[0]) lv_textarea_add_text(g_focus_textarea, comp);
        size_t len = strlen(comp);
        if (len >= sizeof(g_ime_prev)) len = sizeof(g_ime_prev) - 1;
        memcpy(g_ime_prev, comp, len);
        g_ime_prev[len] = 0;
    }
    if (IS_REAL(comp_obj)) xt_release(comp_obj);
}

// 编辑框获焦:打开输入法并把候选窗定位到编辑框下方
static void xt_nui_ta_focus_apply(lv_obj_t* o) {
    g_focus_textarea = o;
    XT_IME_Enable(1);
    lv_area_t a;
    lv_obj_get_coords(o, &a);
    int fx = a.x1 + 8, fy = a.y2 + 4;
    g_ime_x = fx; g_ime_y = fy;
    XT_SetIMEPos((uintptr_t)fx, (uintptr_t)fy);
}

// 编辑框焦点事件:获焦打开输入法并定位候选窗;失焦关闭输入法并清预编辑记录
static void xt_nui_ta_focus_cb(lv_event_t* e) {
    lv_obj_t* o = (lv_obj_t*)lv_event_get_target(e);
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_FOCUSED) {
        xt_nui_ta_focus_apply(o);
    } else if (code == LV_EVENT_DEFOCUSED) {
        if (g_focus_textarea == o) {
            g_focus_textarea = NULL;
            g_ime_prev[0] = 0;
            XT_IME_Enable(0);
        }
    }
}

// 创建窗口(宽, 高, 标题) → 窗口句柄:建 raylib 窗口 + LVGL 显示 + 鼠标键盘输入 + 输入法钩子
uintptr_t xt_nui_window_create(uintptr_t w, uintptr_t h, uintptr_t title) {
    xt_nui_need_init();
    if (g_disp.disp) {
        xt_nui_fail("NUI 已有一个显示或窗口,不能重复创建。", "一个程序只创建一个显示或窗口。");
    }
    int64_t wi = xt_num(w), hi = xt_num(h);
    if (wi <= 0 || hi <= 0 || wi > 16384 || hi > 16384) {
        xt_nui_fail("创建窗口 的宽、高必须是 1~16384 的正整数。", "检查传入的宽高。");
    }
    SetConfigFlags(FLAG_MSAA_4X_HINT);
    InitWindow((int)wi, (int)hi, xt_cstr(title));
    if (!IsWindowReady()) {
        xt_nui_fail("创建窗口 失败:窗口未能初始化。", "检查桌面图形环境(OpenGL)。");
    }
    SetExitKey(0);       // ESC 留给界面控件用,不直接退出程序;关闭靠窗口按钮或 NUI.关闭窗口()
    SetTargetFPS(60);
    size_t bytes = (size_t)wi * (size_t)hi * 4;
    uint32_t* pixels = (uint32_t*)calloc(bytes, 1);
    if (!pixels) {
        CloseWindow();
        xt_nui_fail("创建窗口 分配帧缓冲失败。", "减小窗口尺寸。");
    }
    lv_display_t* disp = lv_display_create((int32_t)wi, (int32_t)hi);
    if (!disp) {
        free(pixels);
        CloseWindow();
        xt_nui_fail("创建窗口 创建显示失败。", "LVGL 未能创建显示对象。");
    }
    // raylib 纹理按 RGBA 字节序读:用 ARGB8888,LVGL 绘制时把 alpha 写为不透明/半透明
    lv_display_set_color_format(disp, LV_COLOR_FORMAT_ARGB8888);
    lv_display_set_buffers(disp, pixels, NULL, (uint32_t)bytes, LV_DISPLAY_RENDER_MODE_DIRECT);
    lv_display_set_flush_cb(disp, xt_nui_flush);
    memset(&g_disp, 0, sizeof(g_disp));
    g_disp.disp = disp;
    g_disp.pixels = pixels;
    g_disp.w = (int32_t)wi;
    g_disp.h = (int32_t)hi;
    g_disp.windowed = 1;

    Image img;
    memset(&img, 0, sizeof(img));
    img.data = pixels;
    img.width = (int)wi;
    img.height = (int)hi;
    img.mipmaps = 1;
    img.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
    g_win_tex = LoadTextureFromImage(img);
    if (g_win_tex.id == 0) {
        free(pixels);
        CloseWindow();
        xt_nui_fail("创建窗口 创建纹理失败。", "显存不足或图形环境异常。");
    }

    // 输入设备:鼠标指针(左键)+ 键盘(字符按 Unicode 码点直接喂给焦点编辑框)
    g_win_mouse = lv_indev_create();
    lv_indev_set_type(g_win_mouse, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(g_win_mouse, xt_nui_mouse_read);
    lv_indev_set_display(g_win_mouse, disp);

    lv_group_t* grp = lv_group_create();
    lv_group_set_default(grp);
    g_win_keypad = lv_indev_create();
    lv_indev_set_type(g_win_keypad, LV_INDEV_TYPE_KEYPAD);
    lv_indev_set_read_cb(g_win_keypad, xt_nui_keypad_read);
    lv_indev_set_display(g_win_keypad, disp);
    lv_indev_set_group(g_win_keypad, grp);

    lv_tick_set_cb(xt_nui_tick_cb);
    g_key_head = 0;
    g_key_tail = 0;
    g_focus_textarea = NULL;
    g_ime_prev[0] = 0;
    g_ime_x = -1;
    g_ime_y = -1;
    g_wheel_acc_x = 0.0f;
    g_wheel_acc_y = 0.0f;
    g_rclick_handle = 0;
    g_r_down_prev = 0;
    XT_IME_Hook();      // Win32:子类化窗口过程截组合串;其它平台空操作
    XT_IME_Enable(0);   // 默认关输入法,编辑框获焦时再开
    g_win_active = 1;
    return XT_FROM_INT(1);
}

// 窗口应关闭?() → 布尔:用户点了关闭按钮(或系统请求退出)时为真
uintptr_t xt_nui_window_should_close(void) {
    if (!g_win_active) return 1;
    return WindowShouldClose() ? 1 : 0;
}

// 推一帧():推进 LVGL 定时器并画一帧、交换缓冲、泵输入事件
void xt_nui_window_frame(void) {
    if (!g_win_active) {
        xt_nui_fail("窗口尚未创建。", "请先调用 NUI.创建窗口 或 NUI.加载界面(路径, {\"窗口\": 真})。");
    }
    xt_nui_sync_ime();
    lv_timer_handler();
    BeginDrawing();
    ClearBackground(BLACK);
    if (g_disp.dirty) {
        UpdateTexture(g_win_tex, g_disp.pixels);
        g_disp.dirty = 0;
    }
    Rectangle src = { 0.0f, 0.0f, (float)g_disp.w, (float)g_disp.h };
    Rectangle dst = { 0.0f, 0.0f, (float)GetScreenWidth(), (float)GetScreenHeight() };
    Vector2 origin = { 0.0f, 0.0f };
    DrawTexturePro(g_win_tex, src, dst, origin, 0.0f, WHITE);
    EndDrawing();   // 交换缓冲 + 泵输入事件
    int c;
    while ((c = GetCharPressed()) != 0) xt_nui_push_key(xt_nui_unicode_to_key((uint32_t)c));
    int k;
    while ((k = GetKeyPressed()) != 0) {
        uint32_t lk = xt_nui_map_key(k);
        if (lk != 0) xt_nui_push_key(lk);
    }
    Vector2 wv = GetMouseWheelMoveV();
    if (wv.x != 0.0f || wv.y != 0.0f) xt_nui_apply_wheel(wv.x, wv.y);
    // 右键三态:自管按下/松开边缘,命中同一控件才算右键点击
    Vector2 mp = GetMousePosition();
    lv_point_t pt = { (int32_t)mp.x, (int32_t)mp.y };
    int r_down = IsMouseButtonDown(MOUSE_BUTTON_RIGHT) ? 1 : 0;
    if (r_down && !g_r_down_prev) {
        lv_obj_t* t = xt_nui_search_under(pt);
        if (t) {
            g_rclick_handle = xt_nui_register(t);
            lv_obj_send_event(t, (lv_event_code_t)g_evt_rpress, NULL);
        } else {
            g_rclick_handle = 0;
        }
    }
    if (!r_down && g_r_down_prev) {
        lv_obj_t* t = xt_nui_search_under(pt);
        if (t) {
            lv_obj_send_event(t, (lv_event_code_t)g_evt_rrelease, NULL);
            if (g_rclick_handle != 0 && xt_nui_try_obj(g_rclick_handle) == t) {
                lv_obj_send_event(t, (lv_event_code_t)g_evt_rclick, NULL);
            }
        }
        g_rclick_handle = 0;
    }
    g_r_down_prev = r_down;
}

// 关闭窗口():卸载纹理并关窗口(幂等)
void xt_nui_window_close(void) {
    if (!g_win_active) return;
    g_win_active = 0;
    g_rclick_handle = 0;
    g_r_down_prev = 0;
    if (g_win_tex.id != 0) {
        UnloadTexture(g_win_tex);
        g_win_tex.id = 0;
    }
    CloseWindow();
}

// ============================================================
// 控件注册表
// ============================================================
// 句柄布局(标记整数去掉标记位后的 63 位):高 39 位 = 代数,低 24 位 = 槽位号 + 1。
#define XT_NUI_IDX_BITS 24
#define XT_NUI_IDX_MASK 0xFFFFFFULL

typedef struct {
    lv_obj_t* obj;    // NULL = 空槽
    uint64_t  gen;    // 该槽位当前的代数(每次释放加一)
} XT_NUI_Slot;

static XT_NUI_Slot* g_slots = NULL;
static uint32_t     g_slot_cap = 0;

// 控件被删除时把槽位置空。LV_EVENT_DELETE 对被删控件及其全部后代各发一次,
// 所以「删除父控件连带删除子控件」时,每个子控件的句柄都会同步失效。
static void xt_nui_on_delete(lv_event_t* e) {
    uintptr_t idx1 = (uintptr_t)lv_event_get_user_data(e);
    uint32_t idx = (uint32_t)(idx1 - 1);
    if (idx < g_slot_cap && g_slots[idx].obj == (lv_obj_t*)lv_event_get_target(e)) {
        g_slots[idx].obj = NULL;
        g_slots[idx].gen++;
    }
}

// 把 LVGL 控件登记进注册表并返回句柄;已登记过的直接返回原句柄
static uintptr_t xt_nui_register(lv_obj_t* obj) {
    if (!obj) return XT_FROM_INT(0);
    uintptr_t idx1 = (uintptr_t)lv_obj_get_user_data(obj);
    if (idx1 != 0 && idx1 - 1 < g_slot_cap && g_slots[idx1 - 1].obj == obj) {
        return XT_FROM_INT((int64_t)((g_slots[idx1 - 1].gen << XT_NUI_IDX_BITS) | idx1));
    }
    uint32_t idx = g_slot_cap;
    for (uint32_t i = 0; i < g_slot_cap; i++) {
        if (g_slots[i].obj == NULL) { idx = i; break; }
    }
    if (idx == g_slot_cap) {
        if (idx + 1 > XT_NUI_IDX_MASK) {
            xt_nui_fail("NUI 控件句柄槽位已用尽。", "同一时刻存活的原生控件超过 1600 万个,请检查是否泄漏控件。");
        }
        uint32_t new_cap = g_slot_cap + 256;
        XT_NUI_Slot* ns = (XT_NUI_Slot*)realloc(g_slots, sizeof(XT_NUI_Slot) * new_cap);
        if (!ns) xt_nui_fail("NUI 控件注册表扩容失败。", "内存不足。");
        for (uint32_t i = g_slot_cap; i < new_cap; i++) { ns[i].obj = NULL; ns[i].gen = 0; }
        g_slots = ns;
        g_slot_cap = new_cap;
    }
    g_slots[idx].obj = obj;
    lv_obj_set_user_data(obj, (void*)(uintptr_t)(idx + 1));
    lv_obj_add_event_cb(obj, xt_nui_on_delete, LV_EVENT_DELETE, (void*)(uintptr_t)(idx + 1));
    return XT_FROM_INT((int64_t)((g_slots[idx].gen << XT_NUI_IDX_BITS) | (idx + 1)));
}

// 句柄 → LVGL 控件;失效句柄返回 NULL(不报错)
static lv_obj_t* xt_nui_try_obj(uintptr_t h) {
    if (!IS_INT(h)) return NULL;
    uint64_t v = (uint64_t)XT_TO_INT(h);
    uint32_t idx1 = (uint32_t)(v & XT_NUI_IDX_MASK);
    uint64_t gen = v >> XT_NUI_IDX_BITS;
    if (idx1 == 0 || idx1 > g_slot_cap) return NULL;
    if (g_slots[idx1 - 1].obj == NULL || g_slots[idx1 - 1].gen != gen) return NULL;
    return g_slots[idx1 - 1].obj;
}

// 句柄 → LVGL 控件;失效句柄报错退出
static lv_obj_t* xt_nui_obj(uintptr_t h) {
    lv_obj_t* obj = xt_nui_try_obj(h);
    if (!obj) {
        xt_nui_fail("控件句柄无效。", "该控件已被删除(或删除父控件时被连带删除),或传入的不是 NUI 控件句柄。");
    }
    return obj;
}

// 父控件实参:空/0 = 当前屏幕;否则必须是有效控件
static lv_obj_t* xt_nui_parent(uintptr_t h) {
    if (h == XT_NULLV) {
        xt_nui_need_display();
        return lv_screen_active();
    }
    return xt_nui_obj(h);
}

// ============================================================
// 事件回调
// ============================================================
typedef struct {
    uintptr_t fn;      // 玄铁函数对象(登记时 retain,控件删除时 release)
    uint32_t  filter;  // 关心的事件码;LV_EVENT_ALL = 全部
} XT_NUI_Callback;

static const struct { const char* name; uint32_t code; } g_event_names[] = {
    { "点击",       LV_EVENT_CLICKED },
    { "按下",       LV_EVENT_PRESSED },
    { "松开",       LV_EVENT_RELEASED },
    { "长按",       LV_EVENT_LONG_PRESSED },
    { "值改变",     LV_EVENT_VALUE_CHANGED },
    { "选中",       LV_EVENT_CHECKED },
    { "取消选中",   LV_EVENT_UNCHECKED },
    { "获得焦点",   LV_EVENT_FOCUSED },
    { "失去焦点",   LV_EVENT_DEFOCUSED },
    { "滚动",       LV_EVENT_SCROLL },
};

static const struct { const char* name; uint32_t code; } g_event_names_more[] = {
    { "确认",       LV_EVENT_READY },
    { "取消",       LV_EVENT_CANCEL },
    { "按键",       LV_EVENT_KEY },
};

// 右键三态:LVGL 指针设备只有左键,右键按下/松开/点击用自定义事件码补足
static void xt_nui_register_custom_events(void) {
    if (g_evt_rclick != 0) return;
    g_evt_rpress = lv_event_register_id();
    g_evt_rrelease = lv_event_register_id();
    g_evt_rclick = lv_event_register_id();
}

static const char* xt_nui_event_name(uint32_t code) {
    for (size_t i = 0; i < sizeof(g_event_names) / sizeof(g_event_names[0]); i++) {
        if ((uint32_t)g_event_names[i].code == code) return g_event_names[i].name;
    }
    for (size_t i = 0; i < sizeof(g_event_names_more) / sizeof(g_event_names_more[0]); i++) {
        if ((uint32_t)g_event_names_more[i].code == code) return g_event_names_more[i].name;
    }
    if (code != 0) {
        if (code == g_evt_rpress) return "右键按下";
        if (code == g_evt_rrelease) return "右键松开";
        if (code == g_evt_rclick) return "右键点击";
    }
    return "";
}

// 事件名 → 事件码;返回 1 找到、0 未找到
static int xt_nui_event_code(const char* want, uint32_t* out) {
    for (size_t i = 0; i < sizeof(g_event_names) / sizeof(g_event_names[0]); i++) {
        if (strcmp(want, g_event_names[i].name) == 0) { *out = (uint32_t)g_event_names[i].code; return 1; }
    }
    for (size_t i = 0; i < sizeof(g_event_names_more) / sizeof(g_event_names_more[0]); i++) {
        if (strcmp(want, g_event_names_more[i].name) == 0) { *out = (uint32_t)g_event_names_more[i].code; return 1; }
    }
    if (strcmp(want, "右键按下") == 0) { *out = g_evt_rpress; return g_evt_rpress != 0; }
    if (strcmp(want, "右键松开") == 0) { *out = g_evt_rrelease; return g_evt_rrelease != 0; }
    if (strcmp(want, "右键点击") == 0) { *out = g_evt_rclick; return g_evt_rclick != 0; }
    return 0;
}

// LVGL → 玄铁 的回调中转:一律以 LV_EVENT_ALL 登记,在这里按用户关心的事件过滤,
// 这样控件删除时一定能收到 LV_EVENT_DELETE,用于释放函数对象。
static void xt_nui_event_trampoline(lv_event_t* e) {
    XT_NUI_Callback* cb = (XT_NUI_Callback*)lv_event_get_user_data(e);
    uint32_t code = (uint32_t)lv_event_get_code(e);
    if (code == LV_EVENT_DELETE) {
        xt_release(cb->fn);
        free(cb);
        return;
    }
    if (cb->filter != LV_EVENT_ALL && code != cb->filter) return;

    // 事件参数 = 字典 {"事件": 事件名, "事件码": 事件码, "目标": 目标控件句柄, "键": 按键码(非按键事件为 0)}
    uint32_t key = 0;
    if (code == LV_EVENT_KEY) key = xt_nui_key_to_unicode(lv_event_get_key(e));
    uintptr_t dict = (uintptr_t)xt_dict_new(5);
    uintptr_t k1 = (uintptr_t)xt_string_new("事件");
    uintptr_t v1 = (uintptr_t)xt_string_new(xt_nui_event_name(code));
    uintptr_t k2 = (uintptr_t)xt_string_new("事件码");
    uintptr_t k3 = (uintptr_t)xt_string_new("目标");
    uintptr_t k4 = (uintptr_t)xt_string_new("键");
    xt_dict_set(dict, k1, v1);
    xt_dict_set(dict, k2, XT_FROM_INT((int64_t)code));
    xt_dict_set(dict, k3, xt_nui_register((lv_obj_t*)lv_event_get_target(e)));
    xt_dict_set(dict, k4, XT_FROM_INT((int64_t)key));
    xt_release(k1); xt_release(v1); xt_release(k2); xt_release(k3); xt_release(k4);

    uintptr_t r = xt_closure_call1(cb->fn, dict);
    if (IS_REAL(r)) xt_release(r);   // 返回值若为对象,调用方负责释放
    xt_release(dict);
}

// 添加事件(控件, 回调, 事件名):事件名见 xt_nui_event_code 支持的名字(含 确认/取消/按键/
// 右键按下/右键松开/右键点击)或 "全部"。回调必须是单参函数:函(事件) { … },
// 事件 是上面那个字典。控件删除时自动解除。
void xt_nui_add_event(uintptr_t obj_h, uintptr_t fn, uintptr_t name) {
    xt_nui_register_custom_events();
    lv_obj_t* obj = xt_nui_obj(obj_h);
    if (!IS_REAL(fn) || ((XTObject*)fn)->type_id != XT_TYPE_FUNCTION) {
        xt_nui_fail("添加事件 的回调必须是函数。", "写成 函(事件) { … }。");
    }
    const char* want = xt_cstr(name);
    uint32_t filter = LV_EVENT_ALL;
    if (strcmp(want, "全部") != 0) {
        if (!xt_nui_event_code(want, &filter)) {
            xt_nui_fail("添加事件 的事件名无效。", "可用:点击/按下/松开/长按/值改变/选中/取消选中/获得焦点/失去焦点/滚动/确认/取消/按键/右键按下/右键松开/右键点击/全部。");
        }
    }
    XT_NUI_Callback* cb = (XT_NUI_Callback*)malloc(sizeof(XT_NUI_Callback));
    if (!cb) xt_nui_fail("添加事件 分配内存失败。", "内存不足。");
    cb->fn = fn;
    cb->filter = filter;
    xt_retain(fn);
    lv_obj_add_event_cb(obj, xt_nui_event_trampoline, LV_EVENT_ALL, cb);
}

// 发送事件(控件, 事件名) → 布尔(事件是否被处理过):以代码方式触发一个事件
uintptr_t xt_nui_send_event(uintptr_t obj_h, uintptr_t name) {
    xt_nui_register_custom_events();
    lv_obj_t* obj = xt_nui_obj(obj_h);
    const char* want = xt_cstr(name);
    uint32_t code = 0;
    if (!xt_nui_event_code(want, &code)) {
        xt_nui_fail("发送事件 的事件名无效。", "可用:点击/按下/松开/长按/值改变/选中/取消选中/获得焦点/失去焦点/滚动/确认/取消/按键/右键按下/右键松开/右键点击。");
    }
    return lv_obj_send_event(obj, (lv_event_code_t)code, NULL) == LV_RESULT_OK ? 1 : 0;
}

// 发送按键(控件, 键码) → 布尔:把 LV_EVENT_KEY 直接发给控件(键码为 Unicode 码点或 LV_KEY_* 控制码)
uintptr_t xt_nui_send_key(uintptr_t obj_h, uintptr_t key) {
    lv_obj_t* obj = xt_nui_obj(obj_h);
    int64_t raw = xt_num(key);
    uint32_t k = raw < 0 ? 0u : xt_nui_unicode_to_key((uint32_t)raw);
    return lv_obj_send_event(obj, LV_EVENT_KEY, &k) == LV_RESULT_OK ? 1 : 0;
}

// ============================================================
// 滚动与键盘焦点
// ============================================================
// 滚动(控件, dx, dy):按位移滚动(边界夹取,不播动画)
void xt_nui_scroll_by(uintptr_t h, uintptr_t dx, uintptr_t dy) {
    lv_obj_scroll_by_bounded(xt_nui_obj(h), (int32_t)xt_num(dx), (int32_t)xt_num(dy), LV_ANIM_OFF);
}
// 滚动到(控件, x, y):滚动到指定偏移(不播动画)
void xt_nui_scroll_to(uintptr_t h, uintptr_t x, uintptr_t y) {
    lv_obj_scroll_to(xt_nui_obj(h), (int32_t)xt_num(x), (int32_t)xt_num(y), LV_ANIM_OFF);
}
// 滚动到可见(控件):滚动其父容器使该控件可见(不播动画)
void xt_nui_scroll_to_view(uintptr_t h) {
    lv_obj_scroll_to_view(xt_nui_obj(h), LV_ANIM_OFF);
}
uintptr_t xt_nui_get_scroll_x(uintptr_t h) {
    return XT_FROM_INT((int64_t)lv_obj_get_scroll_x(xt_nui_obj(h)));
}
uintptr_t xt_nui_get_scroll_y(uintptr_t h) {
    return XT_FROM_INT((int64_t)lv_obj_get_scroll_y(xt_nui_obj(h)));
}

// 默认焦点组:没有就建一个(离屏也可用焦点/键盘导航)
static lv_group_t* xt_nui_default_group(void) {
    lv_group_t* g = lv_group_get_default();
    if (!g) {
        g = lv_group_create();
        lv_group_set_default(g);
    }
    return g;
}
// 把控件挂进默认焦点组并允许点击获焦
static void xt_nui_focus_attach(lv_obj_t* o) {
    if (!o) return;
    lv_group_t* g = xt_nui_default_group();
    if (lv_obj_get_group(o) != g) lv_group_add_obj(g, o);
    lv_obj_set_click_focusable(o, true);
}
// 置焦点(控件)
void xt_nui_focus_set(uintptr_t h) {
    lv_obj_t* o = xt_nui_obj(h);
    xt_nui_focus_attach(o);
    lv_group_focus_obj(o);
}
// 取焦点() → 控件句柄;无焦点返回 0
uintptr_t xt_nui_focus_get(void) {
    lv_group_t* g = lv_group_get_default();
    if (!g) return XT_FROM_INT(0);
    lv_obj_t* f = lv_group_get_focused(g);
    return f ? xt_nui_register(f) : XT_FROM_INT(0);
}
// 下一焦点()/上一焦点():在同一焦点组内切换焦点
void xt_nui_focus_next(void) {
    lv_group_focus_next(xt_nui_default_group());
}
void xt_nui_focus_prev(void) {
    lv_group_focus_prev(xt_nui_default_group());
}

// ============================================================
// 字体
// ============================================================
#define XT_NUI_FONT_MAX 64
// 字体槽位布局:高 58 位 = 代数,低 6 位 = 槽位号 + 1
#define XT_NUI_FONT_IDX_MASK 0x3FULL

typedef struct {
    lv_font_t*    font;
    unsigned char* data;   // TTF 文件字节;LVGL 的 tiny_ttf 只借用指针,字体存活期间必须保活
    uint64_t      gen;
    uintptr_t*    users;        // 经 置字体 使用该字体的控件句柄(弱引用,失效句柄在遍历时剔除)
    uint32_t      user_count;
    uint32_t      user_cap;
} XT_NUI_Font;

static XT_NUI_Font g_fonts[XT_NUI_FONT_MAX];

// 加载字体(路径, 字号) → 字体句柄(0 = 失败)。TTF/OTF 文件,中文可用。
uintptr_t xt_nui_font_load(uintptr_t path, uintptr_t size_px) {
    xt_nui_need_init();
    const char* p = xt_cstr(path);
    int64_t sz = xt_num(size_px);
    if (!p[0]) xt_nui_fail("加载字体 的路径必须是字符串。", "传入 TTF/OTF 文件路径。");
    if (sz <= 0 || sz > 512) xt_nui_fail("加载字体 的字号必须是 1~512。", "字号单位是像素。");
    size_t data_size = 0;
    unsigned char* data = xt_read_file(p, &data_size);
    if (!data) xt_nui_fail("加载字体 读不到字体文件。", "检查路径是否存在(支持中文路径)。");
    lv_font_t* font = lv_tiny_ttf_create_data(data, data_size, (int32_t)sz);
    if (!font) {
        free(data);
        xt_nui_fail("加载字体 失败。", "文件不是有效的 TTF/OTF 字体。");
    }
    uint32_t idx = XT_NUI_FONT_MAX;
    for (uint32_t i = 0; i < XT_NUI_FONT_MAX; i++) {
        if (g_fonts[i].font == NULL) { idx = i; break; }
    }
    if (idx == XT_NUI_FONT_MAX) {
        lv_tiny_ttf_destroy(font);
        free(data);
        xt_nui_fail("NUI 字体槽位已满。", "同时存活的字体超过 64 个,请先销毁不用的字体。");
    }
    g_fonts[idx].font = font;
    g_fonts[idx].data = data;
    return XT_FROM_INT((int64_t)((g_fonts[idx].gen << 6) | (idx + 1)));
}

// 字体句柄 → 字体;失效句柄返回 NULL(不报错)
static lv_font_t* xt_nui_try_font(uintptr_t h) {
    if (!IS_INT(h)) return NULL;
    uint64_t v = (uint64_t)XT_TO_INT(h);
    uint32_t idx1 = (uint32_t)(v & XT_NUI_FONT_IDX_MASK);
    uint64_t gen = v >> 6;
    if (idx1 == 0 || idx1 > XT_NUI_FONT_MAX) return NULL;
    if (g_fonts[idx1 - 1].font == NULL || g_fonts[idx1 - 1].gen != gen) return NULL;
    return g_fonts[idx1 - 1].font;
}

static lv_font_t* xt_nui_font(uintptr_t h) {
    lv_font_t* font = xt_nui_try_font(h);
    if (!font) {
        xt_nui_fail("字体句柄无效。", "该字体已销毁,或传入的不是 NUI 字体句柄。");
    }
    return font;
}

// 记下「这个控件用了这个字体」,供 置字号 后逐个刷新
static void xt_nui_font_add_user(uintptr_t font_h, uintptr_t obj_h) {
    uint32_t idx = (uint32_t)((uint64_t)XT_TO_INT(font_h) & XT_NUI_FONT_IDX_MASK) - 1;
    XT_NUI_Font* f = &g_fonts[idx];
    for (uint32_t i = 0; i < f->user_count; i++) {
        if (f->users[i] == obj_h) return;
    }
    if (f->user_count == f->user_cap) {
        uint32_t new_cap = f->user_cap + 16;
        uintptr_t* nu = (uintptr_t*)realloc(f->users, sizeof(uintptr_t) * new_cap);
        if (!nu) xt_nui_fail("NUI 字体登记控件失败。", "内存不足。");
        f->users = nu;
        f->user_cap = new_cap;
    }
    f->users[f->user_count++] = obj_h;
}

// 销毁字体(字体)。必须先让所有控件不再使用该字体。
void xt_nui_font_destroy(uintptr_t h) {
    lv_font_t* font = xt_nui_font(h);
    uint32_t idx1 = (uint32_t)((uint64_t)XT_TO_INT(h) & XT_NUI_FONT_IDX_MASK);
    uint32_t idx = idx1 - 1;
    if (idx >= XT_NUI_FONT_MAX || g_fonts[idx].font != font) return;
    lv_tiny_ttf_destroy(font);
    free(g_fonts[idx].data);
    free(g_fonts[idx].users);
    g_fonts[idx].font = NULL;
    g_fonts[idx].data = NULL;
    g_fonts[idx].users = NULL;
    g_fonts[idx].user_count = 0;
    g_fonts[idx].user_cap = 0;
    g_fonts[idx].gen++;
}

// 置字号(字体, 字号):tiny_ttf 字体可以运行期改字号;使用该字体的控件随之重新排版。
// tiny_ttf 改字号后不会自己通知控件(LVGL 官方示例也是改完手动 report_style_change),
// 所以这里逐个刷新经 置字体 登记过的控件。
void xt_nui_font_set_size(uintptr_t h, uintptr_t size_px) {
    lv_font_t* font = xt_nui_font(h);
    int64_t sz = xt_num(size_px);
    if (sz <= 0 || sz > 512) xt_nui_fail("置字号 的字号必须是 1~512。", "字号单位是像素。");
    lv_tiny_ttf_set_size(font, (int32_t)sz);
    uint32_t idx = (uint32_t)((uint64_t)XT_TO_INT(h) & XT_NUI_FONT_IDX_MASK) - 1;
    XT_NUI_Font* f = &g_fonts[idx];
    uint32_t kept = 0;
    for (uint32_t i = 0; i < f->user_count; i++) {
        lv_obj_t* obj = xt_nui_try_obj(f->users[i]);
        if (!obj) continue;   // 控件已删除:剔除
        f->users[kept++] = f->users[i];
        lv_obj_refresh_style(obj, LV_PART_MAIN, LV_STYLE_TEXT_FONT);
    }
    f->user_count = kept;
}

// ============================================================
// 控件:树、位置、开关、样式
// ============================================================

// 当前屏幕() → 控件句柄
uintptr_t xt_nui_screen_active(void) {
    xt_nui_need_display();
    return xt_nui_register(lv_screen_active());
}

// 创建控件(父) → 控件句柄:基础容器(对应 lv_obj_create)
uintptr_t xt_nui_obj_create(uintptr_t parent) {
    lv_obj_t* p = xt_nui_parent(parent);
    return xt_nui_register(lv_obj_create(p));
}

// 删除控件(控件):连同全部子控件一起删除,相关句柄全部失效
void xt_nui_obj_delete(uintptr_t h) {
    lv_obj_t* obj = xt_nui_obj(h);
    lv_obj_delete(obj);
}

// 清空子控件(控件):删除全部子控件,自身保留
void xt_nui_obj_clean(uintptr_t h) {
    lv_obj_clean(xt_nui_obj(h));
}

// 置父(控件, 父):把控件挂到另一个父控件下
void xt_nui_obj_set_parent(uintptr_t h, uintptr_t parent) {
    lv_obj_set_parent(xt_nui_obj(h), xt_nui_parent(parent));
}

// 取父(控件) → 控件句柄
uintptr_t xt_nui_obj_get_parent(uintptr_t h) {
    lv_obj_t* p = lv_obj_get_parent(xt_nui_obj(h));
    return p ? xt_nui_register(p) : XT_FROM_INT(0);
}

// 取子控件(控件, 序号) → 控件句柄(序号从 0 起;越界返回 0)
uintptr_t xt_nui_obj_get_child(uintptr_t h, uintptr_t idx) {
    lv_obj_t* obj = xt_nui_obj(h);
    int64_t i = xt_num(idx);
    if (i < 0 || (uint32_t)i >= lv_obj_get_child_count(obj)) return XT_FROM_INT(0);
    return xt_nui_register(lv_obj_get_child(obj, (int32_t)i));
}

// 取子控件数(控件) → 整数
uintptr_t xt_nui_obj_get_child_count(uintptr_t h) {
    return XT_FROM_INT((int64_t)lv_obj_get_child_count(xt_nui_obj(h)));
}

// 取序号(控件) → 整数:在父控件子列表中的序号(0 起)
uintptr_t xt_nui_obj_get_index(uintptr_t h) {
    return XT_FROM_INT((int64_t)lv_obj_get_index(xt_nui_obj(h)));
}

// 移到序号(控件, 序号):调整在兄弟控件中的次序(影响布局次序与遮挡关系)
void xt_nui_obj_move_to_index(uintptr_t h, uintptr_t idx) {
    lv_obj_move_to_index(xt_nui_obj(h), (int32_t)xt_num(idx));
}

// 置位置(控件, x, y)
void xt_nui_set_pos(uintptr_t h, uintptr_t x, uintptr_t y) {
    lv_obj_set_pos(xt_nui_obj(h), (int32_t)xt_num(x), (int32_t)xt_num(y));
}

// 置尺寸(控件, 宽, 高)
void xt_nui_set_size(uintptr_t h, uintptr_t w, uintptr_t he) {
    lv_obj_set_size(xt_nui_obj(h), (int32_t)xt_num(w), (int32_t)xt_num(he));
}

// 居中(控件)
void xt_nui_center(uintptr_t h) {
    lv_obj_center(xt_nui_obj(h));
}

// 更新布局(控件):立即重算该控件的布局与坐标(读取坐标前调用)
void xt_nui_update_layout(uintptr_t h) {
    lv_obj_update_layout(xt_nui_obj(h));
}

// 取横坐标(控件) → 整数(相对父控件)
uintptr_t xt_nui_get_x(uintptr_t h) {
    return XT_FROM_INT((int64_t)lv_obj_get_x(xt_nui_obj(h)));
}

// 取纵坐标(控件) → 整数(相对父控件)
uintptr_t xt_nui_get_y(uintptr_t h) {
    return XT_FROM_INT((int64_t)lv_obj_get_y(xt_nui_obj(h)));
}

// 取宽(控件) → 整数
uintptr_t xt_nui_get_width(uintptr_t h) {
    return XT_FROM_INT((int64_t)lv_obj_get_width(xt_nui_obj(h)));
}

// 取高(控件) → 整数
uintptr_t xt_nui_get_height(uintptr_t h) {
    return XT_FROM_INT((int64_t)lv_obj_get_height(xt_nui_obj(h)));
}

// 开关量属性统一生成:置X(控件, 开) / 是否X?(控件)
#define XT_NUI_FLAG_SET(cname, fname)                                          \
    void fname(uintptr_t h, uintptr_t on) { lv_obj_set_##cname(xt_nui_obj(h), xt_truth(on) ? true : false); }
#define XT_NUI_FLAG_GET(cname, fname)                                          \
    uintptr_t fname(uintptr_t h) { return lv_obj_is_##cname(xt_nui_obj(h)) ? 1 : 0; }

// 置隐藏(控件, 开):隐藏后控件不显示也不占布局位置
XT_NUI_FLAG_SET(hidden, xt_nui_set_hidden)
// 是否隐藏?(控件) → 布尔
XT_NUI_FLAG_GET(hidden, xt_nui_is_hidden)
// 置可点击(控件, 开)
XT_NUI_FLAG_SET(clickable, xt_nui_set_clickable)
// 是否可点击?(控件) → 布尔
XT_NUI_FLAG_GET(clickable, xt_nui_is_clickable)
// 置可滚动(控件, 开)
XT_NUI_FLAG_SET(scrollable, xt_nui_set_scrollable)
// 是否可滚动?(控件) → 布尔
XT_NUI_FLAG_GET(scrollable, xt_nui_is_scrollable)
// 置禁用(控件, 开):禁用后控件变灰且不响应输入
XT_NUI_FLAG_SET(disabled, xt_nui_set_disabled)
// 是否禁用?(控件) → 布尔
XT_NUI_FLAG_GET(disabled, xt_nui_is_disabled)
// 置选中(控件, 开):复选框、单选框等可勾选控件
XT_NUI_FLAG_SET(checked, xt_nui_set_checked)
// 是否选中?(控件) → 布尔
XT_NUI_FLAG_GET(checked, xt_nui_is_checked)

// 样式统一生成:置X(控件, 整数值)
#define XT_NUI_STYLE_INT(prop, fname)                                          \
    void fname(uintptr_t h, uintptr_t v) { lv_obj_set_style_##prop(xt_nui_obj(h), (int32_t)xt_num(v), 0); }
// 样式统一生成:置X(控件, 颜色)  颜色 = 0xRRGGBB 整数
#define XT_NUI_STYLE_COLOR(prop, fname)                                        \
    void fname(uintptr_t h, uintptr_t c) { lv_obj_set_style_##prop(xt_nui_obj(h), lv_color_hex((uint32_t)xt_num(c) & 0xFFFFFFu), 0); }

// 置底色(控件, 颜色)  颜色写法:NUI.色(255, 60, 60) 或 0xRRGGBB
XT_NUI_STYLE_COLOR(bg_color, xt_nui_set_bg_color)
// 置字色(控件, 颜色)
XT_NUI_STYLE_COLOR(text_color, xt_nui_set_text_color)
// 置边框色(控件, 颜色)
XT_NUI_STYLE_COLOR(border_color, xt_nui_set_border_color)
// 置底色不透明度(控件, 值)  值 0(全透明)~255(不透明)
XT_NUI_STYLE_INT(bg_opa, xt_nui_set_bg_opa)
// 置字色不透明度(控件, 值)
XT_NUI_STYLE_INT(text_opa, xt_nui_set_text_opa)
// 置边框宽(控件, 宽)
XT_NUI_STYLE_INT(border_width, xt_nui_set_border_width)
// 置圆角(控件, 半径)
XT_NUI_STYLE_INT(radius, xt_nui_set_radius)
// 置内边距(控件, 值):四边相同
XT_NUI_STYLE_INT(pad_all, xt_nui_set_pad_all)

// 置字体(控件, 字体)
void xt_nui_set_text_font(uintptr_t h, uintptr_t font_h) {
    lv_obj_t* obj = xt_nui_obj(h);
    lv_font_t* font = xt_nui_font(font_h);
    lv_obj_set_style_text_font(obj, font, 0);
    xt_nui_font_add_user(font_h, h);
}

// 置布局(控件, 布局名):布局名 = "无"/"弹性"/"网格"
void xt_nui_set_layout(uintptr_t h, uintptr_t name) {
    lv_obj_t* obj = xt_nui_obj(h);
    const char* want = xt_cstr(name);
    uint32_t layout;
    if (strcmp(want, "无") == 0) layout = LV_LAYOUT_NONE;
    else if (strcmp(want, "弹性") == 0) layout = LV_LAYOUT_FLEX;
    else if (strcmp(want, "网格") == 0) layout = LV_LAYOUT_GRID;
    else xt_nui_fail("置布局 的布局名无效。", "可用:无/弹性/网格。");
    lv_obj_set_layout(obj, layout);
}

// 颜色(红, 绿, 蓝) → 整数颜色:合成 0xRRGGBB,给各「置…色」函数用
uintptr_t xt_nui_color(uintptr_t r, uintptr_t g, uintptr_t b) {
    uint32_t c = ((uint32_t)(xt_num(r) & 0xFF) << 16) | ((uint32_t)(xt_num(g) & 0xFF) << 8) | (uint32_t)(xt_num(b) & 0xFF);
    return XT_FROM_INT((int64_t)c);
}

// ============================================================
// 控件:文本
// ============================================================

// 置文本(控件, 文本):对应 lv_label_set_text
void xt_nui_label_set_text(uintptr_t h, uintptr_t text) {
    lv_label_set_text(xt_nui_obj(h), xt_cstr(text));
}

// 取文本(控件) → 字符串:对应 lv_label_get_text
uintptr_t xt_nui_label_get_text(uintptr_t h) {
    const char* s = lv_label_get_text(xt_nui_obj(h));
    return (uintptr_t)xt_string_new(s ? s : "");
}

// ============================================================
// 控件:编辑框文字、复选文字、数值、下拉选项
// ============================================================

// 编辑框:置内容 / 取内容 / 置提示(占位文字)
void xt_nui_textarea_set_text(uintptr_t h, uintptr_t text) {
    lv_textarea_set_text(xt_nui_obj(h), xt_cstr(text));
}
uintptr_t xt_nui_textarea_get_text(uintptr_t h) {
    const char* s = lv_textarea_get_text(xt_nui_obj(h));
    return (uintptr_t)xt_string_new(s ? s : "");
}
void xt_nui_textarea_set_placeholder(uintptr_t h, uintptr_t text) {
    lv_textarea_set_placeholder_text(xt_nui_obj(h), xt_cstr(text));
}
// 编辑框:单行/密码模式/最大长度/光标位置/可接受字符/光标移动
void xt_nui_textarea_set_one_line(uintptr_t h, uintptr_t on) {
    lv_textarea_set_one_line(xt_nui_obj(h), xt_truth(on) ? true : false);
}
uintptr_t xt_nui_textarea_get_one_line(uintptr_t h) {
    return lv_textarea_get_one_line(xt_nui_obj(h)) ? 1 : 0;
}
void xt_nui_textarea_set_password_mode(uintptr_t h, uintptr_t on) {
    lv_textarea_set_password_mode(xt_nui_obj(h), xt_truth(on) ? true : false);
}
uintptr_t xt_nui_textarea_get_password_mode(uintptr_t h) {
    return lv_textarea_get_password_mode(xt_nui_obj(h)) ? 1 : 0;
}
void xt_nui_textarea_set_max_length(uintptr_t h, uintptr_t n) {
    int64_t v = xt_num(n);
    lv_textarea_set_max_length(xt_nui_obj(h), (uint32_t)(v < 0 ? 0 : v));
}
uintptr_t xt_nui_textarea_get_max_length(uintptr_t h) {
    return XT_FROM_INT((int64_t)lv_textarea_get_max_length(xt_nui_obj(h)));
}
void xt_nui_textarea_set_cursor_pos(uintptr_t h, uintptr_t pos) {
    lv_textarea_set_cursor_pos(xt_nui_obj(h), (int32_t)xt_num(pos));
}
uintptr_t xt_nui_textarea_get_cursor_pos(uintptr_t h) {
    return XT_FROM_INT((int64_t)lv_textarea_get_cursor_pos(xt_nui_obj(h)));
}
// 空串表示不限制可输入字符
void xt_nui_textarea_set_accepted_chars(uintptr_t h, uintptr_t text) {
    const char* s = xt_cstr(text);
    lv_textarea_set_accepted_chars(xt_nui_obj(h), s[0] ? s : NULL);
}
void xt_nui_textarea_cursor_left(uintptr_t h) { lv_textarea_cursor_left(xt_nui_obj(h)); }
void xt_nui_textarea_cursor_right(uintptr_t h) { lv_textarea_cursor_right(xt_nui_obj(h)); }
void xt_nui_textarea_cursor_up(uintptr_t h) { lv_textarea_cursor_up(xt_nui_obj(h)); }
void xt_nui_textarea_cursor_down(uintptr_t h) { lv_textarea_cursor_down(xt_nui_obj(h)); }

// 复选框:置文字
void xt_nui_checkbox_set_text(uintptr_t h, uintptr_t text) {
    lv_checkbox_set_text(xt_nui_obj(h), xt_cstr(text));
}

// 滑块:置值/取值/置范围
void xt_nui_slider_set_value(uintptr_t h, uintptr_t v) {
    lv_slider_set_value(xt_nui_obj(h), (int32_t)xt_num(v), LV_ANIM_OFF);
}
uintptr_t xt_nui_slider_get_value(uintptr_t h) {
    return XT_FROM_INT((int64_t)lv_slider_get_value(xt_nui_obj(h)));
}
void xt_nui_slider_set_range(uintptr_t h, uintptr_t lo, uintptr_t hi) {
    lv_slider_set_range(xt_nui_obj(h), (int32_t)xt_num(lo), (int32_t)xt_num(hi));
}

// 进度条:置值/取值/置范围
void xt_nui_bar_set_value(uintptr_t h, uintptr_t v) {
    lv_bar_set_value(xt_nui_obj(h), (int32_t)xt_num(v), LV_ANIM_OFF);
}
uintptr_t xt_nui_bar_get_value(uintptr_t h) {
    return XT_FROM_INT((int64_t)lv_bar_get_value(xt_nui_obj(h)));
}
void xt_nui_bar_set_range(uintptr_t h, uintptr_t lo, uintptr_t hi) {
    lv_bar_set_range(xt_nui_obj(h), (int32_t)xt_num(lo), (int32_t)xt_num(hi));
}

// 圆弧:置值/取值
void xt_nui_arc_set_value(uintptr_t h, uintptr_t v) {
    lv_arc_set_value(xt_nui_obj(h), (int32_t)xt_num(v));
}
uintptr_t xt_nui_arc_get_value(uintptr_t h) {
    return XT_FROM_INT((int64_t)lv_arc_get_value(xt_nui_obj(h)));
}

// 下拉框:置选项(每行一个,以换行分隔)/置选中序号/取选中序号
void xt_nui_dropdown_set_options(uintptr_t h, uintptr_t text) {
    lv_dropdown_set_options(xt_nui_obj(h), xt_cstr(text));
}
void xt_nui_dropdown_set_selected(uintptr_t h, uintptr_t idx) {
    lv_dropdown_set_selected(xt_nui_obj(h), (uint32_t)xt_num(idx));
}
uintptr_t xt_nui_dropdown_get_selected(uintptr_t h) {
    return XT_FROM_INT((int64_t)lv_dropdown_get_selected(xt_nui_obj(h)));
}

// 滚筒:置选项(每行一个,换行分隔)/置选中序号/取选中序号
void xt_nui_roller_set_options(uintptr_t h, uintptr_t text) {
    lv_roller_set_options(xt_nui_obj(h), xt_cstr(text), LV_ROLLER_MODE_NORMAL);
}
void xt_nui_roller_set_selected(uintptr_t h, uintptr_t idx) {
    lv_roller_set_selected(xt_nui_obj(h), (uint32_t)xt_num(idx), LV_ANIM_OFF);
}
uintptr_t xt_nui_roller_get_selected(uintptr_t h) {
    return XT_FROM_INT((int64_t)lv_roller_get_selected(xt_nui_obj(h)));
}

// 通用选项接口:下拉框 / 滚筒
void xt_nui_options_set(uintptr_t h, uintptr_t text) {
    lv_obj_t* o = xt_nui_obj(h);
    if (lv_obj_has_class(o, &lv_dropdown_class)) lv_dropdown_set_options(o, xt_cstr(text));
    else if (lv_obj_has_class(o, &lv_roller_class)) lv_roller_set_options(o, xt_cstr(text), LV_ROLLER_MODE_NORMAL);
    else xt_nui_fail("置选项: 该控件没有选项属性。", "支持下拉框、滚筒。");
}

// 通用选中序号接口:下拉框 / 滚筒
void xt_nui_select_set(uintptr_t h, uintptr_t idx) {
    lv_obj_t* o = xt_nui_obj(h);
    if (lv_obj_has_class(o, &lv_dropdown_class)) lv_dropdown_set_selected(o, (uint32_t)xt_num(idx));
    else if (lv_obj_has_class(o, &lv_roller_class)) lv_roller_set_selected(o, (uint32_t)xt_num(idx), LV_ANIM_OFF);
    else xt_nui_fail("置选中序号: 该控件没有选中序号。", "支持下拉框、滚筒。");
}

uintptr_t xt_nui_select_get(uintptr_t h) {
    lv_obj_t* o = xt_nui_obj(h);
    if (lv_obj_has_class(o, &lv_dropdown_class)) return XT_FROM_INT((int64_t)lv_dropdown_get_selected(o));
    if (lv_obj_has_class(o, &lv_roller_class)) return XT_FROM_INT((int64_t)lv_roller_get_selected(o));
    xt_nui_fail("取选中序号: 该控件没有选中序号。", "支持下拉框、滚筒。");
    return 0;
}

// 数值框:置值/取值/置范围(按最小与最大值的位数自动设置显示位数,避免默认 5 位补零)
void xt_nui_spinbox_set_value(uintptr_t h, uintptr_t v) {
    lv_spinbox_set_value(xt_nui_obj(h), (int32_t)xt_num(v));
}
uintptr_t xt_nui_spinbox_get_value(uintptr_t h) {
    return XT_FROM_INT((int64_t)lv_spinbox_get_value(xt_nui_obj(h)));
}

// 数值框置范围实现(供专用函数与通用范围接口共用)
static void xt_nui_spinbox_range_impl(lv_obj_t* o, int64_t lo, int64_t hi) {
    if (lo > hi) xt_nui_fail("置范围 的最小值不能大于最大值。", "检查 最小/最大。");
    lv_spinbox_set_range(o, (int32_t)lo, (int32_t)hi);
    uint64_t big = (uint64_t)(hi < 0 ? -hi : hi);
    uint64_t al = (uint64_t)(lo < 0 ? -lo : lo);
    if (al > big) big = al;
    uint32_t digits = 1;
    while (big >= 10 && digits < 9) { big /= 10; digits++; }
    lv_spinbox_set_digit_format(o, digits, 0);
}
void xt_nui_spinbox_set_range(uintptr_t h, uintptr_t lo, uintptr_t hi) {
    xt_nui_spinbox_range_impl(xt_nui_obj(h), xt_num(lo), xt_num(hi));
}
// 数值框:步长/循环/数位格式
void xt_nui_spinbox_set_step(uintptr_t h, uintptr_t step) {
    lv_spinbox_set_step(xt_nui_obj(h), (uint32_t)xt_num(step));
}
uintptr_t xt_nui_spinbox_get_step(uintptr_t h) {
    return XT_FROM_INT((int64_t)lv_spinbox_get_step(xt_nui_obj(h)));
}
void xt_nui_spinbox_set_rollover(uintptr_t h, uintptr_t on) {
    lv_spinbox_set_rollover(xt_nui_obj(h), xt_truth(on) ? true : false);
}
uintptr_t xt_nui_spinbox_get_rollover(uintptr_t h) {
    return lv_spinbox_get_rollover(xt_nui_obj(h)) ? 1 : 0;
}
void xt_nui_spinbox_set_digit_format(uintptr_t h, uintptr_t digit_count, uintptr_t sep_pos) {
    lv_spinbox_set_digit_format(xt_nui_obj(h), (uint32_t)xt_num(digit_count), (uint32_t)xt_num(sep_pos));
}

// 文字对齐:对齐名 = "自动"/"左"/"中"/"右"
void xt_nui_set_text_align(uintptr_t h, uintptr_t name) {
    lv_obj_t* o = xt_nui_obj(h);
    const char* a = xt_cstr(name);
    lv_text_align_t al = LV_TEXT_ALIGN_AUTO;
    if (strcmp(a, "左") == 0) al = LV_TEXT_ALIGN_LEFT;
    else if (strcmp(a, "中") == 0) al = LV_TEXT_ALIGN_CENTER;
    else if (strcmp(a, "右") == 0) al = LV_TEXT_ALIGN_RIGHT;
    else if (strcmp(a, "自动") == 0) al = LV_TEXT_ALIGN_AUTO;
    else xt_nui_fail("置字对齐 的对齐名无效。", "可用:左/中/右/自动。");
    lv_obj_set_style_text_align(o, al, 0);
}

// 通用数值接口(按控件实际类型分派):滑块 / 进度条 / 圆弧 / 下拉框与滚筒(选中序号)/ 数值框
void xt_nui_value_set(uintptr_t h, uintptr_t v) {
    lv_obj_t* o = xt_nui_obj(h);
    if (lv_obj_has_class(o, &lv_slider_class)) lv_slider_set_value(o, (int32_t)xt_num(v), LV_ANIM_OFF);
    else if (lv_obj_has_class(o, &lv_bar_class)) lv_bar_set_value(o, (int32_t)xt_num(v), LV_ANIM_OFF);
    else if (lv_obj_has_class(o, &lv_arc_class)) lv_arc_set_value(o, (int32_t)xt_num(v));
    else if (lv_obj_has_class(o, &lv_dropdown_class)) lv_dropdown_set_selected(o, (uint32_t)xt_num(v));
    else if (lv_obj_has_class(o, &lv_roller_class)) lv_roller_set_selected(o, (uint32_t)xt_num(v), LV_ANIM_OFF);
    else if (lv_obj_has_class(o, &lv_spinbox_class)) lv_spinbox_set_value(o, (int32_t)xt_num(v));
    else xt_nui_fail("置值: 该控件没有数值属性。", "支持滑块、进度条、圆弧、下拉框、滚筒、数值框。");
}

// 通用范围接口:滑块 / 进度条 / 数值框
void xt_nui_range_set(uintptr_t h, uintptr_t lo, uintptr_t hi) {
    lv_obj_t* o = xt_nui_obj(h);
    if (lv_obj_has_class(o, &lv_slider_class)) lv_slider_set_range(o, (int32_t)xt_num(lo), (int32_t)xt_num(hi));
    else if (lv_obj_has_class(o, &lv_bar_class)) lv_bar_set_range(o, (int32_t)xt_num(lo), (int32_t)xt_num(hi));
    else if (lv_obj_has_class(o, &lv_spinbox_class)) xt_nui_spinbox_range_impl(o, xt_num(lo), xt_num(hi));
    else xt_nui_fail("置范围: 该控件没有范围属性。", "支持滑块、进度条、数值框。");
}

uintptr_t xt_nui_value_get(uintptr_t h) {
    lv_obj_t* o = xt_nui_obj(h);
    if (lv_obj_has_class(o, &lv_slider_class)) return XT_FROM_INT((int64_t)lv_slider_get_value(o));
    if (lv_obj_has_class(o, &lv_bar_class)) return XT_FROM_INT((int64_t)lv_bar_get_value(o));
    if (lv_obj_has_class(o, &lv_arc_class)) return XT_FROM_INT((int64_t)lv_arc_get_value(o));
    if (lv_obj_has_class(o, &lv_dropdown_class)) return XT_FROM_INT((int64_t)lv_dropdown_get_selected(o));
    if (lv_obj_has_class(o, &lv_roller_class)) return XT_FROM_INT((int64_t)lv_roller_get_selected(o));
    if (lv_obj_has_class(o, &lv_spinbox_class)) return XT_FROM_INT((int64_t)lv_spinbox_get_value(o));
    xt_nui_fail("取值: 该控件没有数值属性。", "支持滑块、进度条、圆弧、下拉框、滚筒、数值框。");
    return 0;
}

// ============================================================
// 控件:创建(全部是「父控件 → 控件句柄」)
// ============================================================
#define XT_NUI_CREATE(cname, fname)                                            \
    uintptr_t fname(uintptr_t parent) {                                        \
        lv_obj_t* o = cname(xt_nui_parent(parent));                            \
        return o ? xt_nui_register(o) : XT_FROM_INT(0);                        \
    }

// 可交互控件:建之前先确保默认焦点组存在(LVGL 靠默认组自动入组),建好后挂组、允许点击获焦
#define XT_NUI_CREATE_FOCUS(cname, fname)                                      \
    uintptr_t fname(uintptr_t parent) {                                        \
        (void)xt_nui_default_group();                                          \
        lv_obj_t* o = cname(xt_nui_parent(parent));                            \
        if (!o) return XT_FROM_INT(0);                                         \
        xt_nui_focus_attach(o);                                                \
        return xt_nui_register(o);                                             \
    }

// 创建按钮(父)
XT_NUI_CREATE_FOCUS(lv_button_create, xt_nui_button_create)
// 创建文本(父):对应 label
XT_NUI_CREATE(lv_label_create, xt_nui_label_create)
// 创建编辑框(父):对应 textarea。加进默认焦点组并允许点击获焦(键盘输入走焦点编辑框)
uintptr_t xt_nui_textarea_create(uintptr_t parent) {
    (void)xt_nui_default_group();
    lv_obj_t* o = lv_textarea_create(xt_nui_parent(parent));
    if (!o) return XT_FROM_INT(0);
    xt_nui_focus_attach(o);
    lv_obj_add_event_cb(o, xt_nui_ta_focus_cb, LV_EVENT_FOCUSED, NULL);
    lv_obj_add_event_cb(o, xt_nui_ta_focus_cb, LV_EVENT_DEFOCUSED, NULL);
    // 构造函数入默认组时可能已经触发过 FOCUSED(那时回调还没挂上):补做一次获焦处理
    lv_group_t* g = lv_group_get_default();
    if (g && lv_group_get_focused(g) == o) xt_nui_ta_focus_apply(o);
    return xt_nui_register(o);
}
// 创建复选框(父)
XT_NUI_CREATE_FOCUS(lv_checkbox_create, xt_nui_checkbox_create)
// 创建开关(父)
XT_NUI_CREATE_FOCUS(lv_switch_create, xt_nui_switch_create)
// 创建滑块(父)
XT_NUI_CREATE_FOCUS(lv_slider_create, xt_nui_slider_create)
// 创建进度条(父):对应 bar
XT_NUI_CREATE(lv_bar_create, xt_nui_bar_create)
// 创建圆弧(父):对应 arc
XT_NUI_CREATE_FOCUS(lv_arc_create, xt_nui_arc_create)
// 创建下拉框(父)
XT_NUI_CREATE_FOCUS(lv_dropdown_create, xt_nui_dropdown_create)
// 创建滚筒(父):对应 roller
XT_NUI_CREATE_FOCUS(lv_roller_create, xt_nui_roller_create)
// 创建表格(父)
XT_NUI_CREATE(lv_table_create, xt_nui_table_create)
// 注:LVGL 9.6 把 list / win / menu 三个控件标为废弃(v10 移除,官方建议用弹性列等基础控件拼),
// 本库不绑定废弃控件,需要时用 基础控件 + 弹性布局 组合实现。
// 创建图片(父)
XT_NUI_CREATE(lv_image_create, xt_nui_image_create)
// 创建线条(父)
XT_NUI_CREATE(lv_line_create, xt_nui_line_create)
// 创建数值框(父):对应 spinbox。加进默认焦点组并允许点击获焦(键盘输入走焦点数值框)
uintptr_t xt_nui_spinbox_create(uintptr_t parent) {
    (void)xt_nui_default_group();
    lv_obj_t* o = lv_spinbox_create(xt_nui_parent(parent));
    if (!o) return XT_FROM_INT(0);
    xt_nui_focus_attach(o);
    return xt_nui_register(o);
}
// 创建键盘(父)
XT_NUI_CREATE(lv_keyboard_create, xt_nui_keyboard_create)
// 创建消息框(父)
XT_NUI_CREATE(lv_msgbox_create, xt_nui_msgbox_create)
// 创建标签页(父):对应 tabview
#if LV_USE_TABVIEW
XT_NUI_CREATE(lv_tabview_create, xt_nui_tabview_create)
#endif
// 创建平铺视图(父):对应 tileview
#if LV_USE_TILEVIEW
XT_NUI_CREATE(lv_tileview_create, xt_nui_tileview_create)
#endif
// 创建图表(父)
#if LV_USE_CHART
XT_NUI_CREATE(lv_chart_create, xt_nui_chart_create)
#endif
// 创建画布(父)
#if LV_USE_CANVAS
XT_NUI_CREATE(lv_canvas_create, xt_nui_canvas_create)
#endif
// 创建指示灯(父):对应 led
#if LV_USE_LED
XT_NUI_CREATE(lv_led_create, xt_nui_led_create)
#endif
// 创建加载指示器(父):对应 spinner
#if LV_USE_SPINNER
XT_NUI_CREATE(lv_spinner_create, xt_nui_spinner_create)
#endif
// 创建刻度尺(父):对应 scale
#if LV_USE_SCALE
XT_NUI_CREATE(lv_scale_create, xt_nui_scale_create)
#endif
// 创建富文本(父):对应 spangroup
#if LV_USE_SPAN
XT_NUI_CREATE(lv_spangroup_create, xt_nui_spangroup_create)
#endif
// 创建按钮矩阵(父):对应 buttonmatrix
#if LV_USE_BUTTONMATRIX
XT_NUI_CREATE(lv_buttonmatrix_create, xt_nui_buttonmatrix_create)
#endif
// 创建日历(父)
#if LV_USE_CALENDAR
XT_NUI_CREATE(lv_calendar_create, xt_nui_calendar_create)
#endif
// 创建帧动画(父):对应 animimg
#if LV_USE_ANIMIMG
XT_NUI_CREATE(lv_animimg_create, xt_nui_animimg_create)
#endif
// 创建弧形标签(父):对应 arclabel
#if LV_USE_ARCLABEL
XT_NUI_CREATE(lv_arclabel_create, xt_nui_arclabel_create)
#endif
// 创建图标按钮(父):对应 imagebutton
#if LV_USE_IMAGEBUTTON
XT_NUI_CREATE(lv_imagebutton_create, xt_nui_imagebutton_create)
#endif
