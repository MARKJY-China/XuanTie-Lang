// NUI桥.c — 玄铁 NUI 库 C 桥接层 v0.14.0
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
typedef intptr_t (__stdcall *XT_NUI_WNDPROC)(void*, unsigned int, uintptr_t, intptr_t);
__declspec(dllimport) int __stdcall MultiByteToWideChar(unsigned int codePage, unsigned long flags,
                                                         const char* src, int srcLen, XT_WCHAR* dst, int dstLen);
__declspec(dllimport) intptr_t __stdcall GetWindowLongPtrW(void* hwnd, int idx);
__declspec(dllimport) intptr_t __stdcall SetWindowLongPtrW(void* hwnd, int idx, intptr_t val);
__declspec(dllimport) intptr_t __stdcall CallWindowProcW(XT_NUI_WNDPROC fn, void* hwnd, unsigned int msg, uintptr_t wp, intptr_t lp);
__declspec(dllimport) intptr_t __stdcall DefWindowProcW(void* hwnd, unsigned int msg, uintptr_t wp, intptr_t lp);
__declspec(dllimport) int __stdcall SetWindowPos(void* hwnd, void* after, int x, int y, int cx, int cy, unsigned int flags);
typedef struct XT_NUI_RECT { long left, top, right, bottom; } XT_NUI_RECT;
__declspec(dllimport) int __stdcall GetClientRect(void* hwnd, XT_NUI_RECT* rect);
__declspec(dllimport) int __stdcall AdjustWindowRectEx(XT_NUI_RECT* rect, unsigned long style, int menu, unsigned long exstyle);
__declspec(dllimport) void* __stdcall LoadLibraryA(const char* name);
__declspec(dllimport) void* __stdcall GetProcAddress(void* mod, const char* name);
__declspec(dllimport) int __stdcall ReleaseCapture(void);
__declspec(dllimport) intptr_t __stdcall SendMessageW(void* hwnd, unsigned int msg, uintptr_t wp, intptr_t lp);
#endif

#include "lvgl.h"
#include "raylib.h"   // 窗口宿主(链接时由 渲染库 提供 渲染桥.o + libraylib.a;NUI.xt 引 "渲染")

// 渲染桥导出的输入法钩子(本文件不重复实现 Win32 IME;由 渲染桥.o 提供;非 Windows 为空实现)
extern uintptr_t XT_IME_Hook(void);
extern uintptr_t XT_IME_GetComp(void);
extern uintptr_t XT_IME_Enable(uintptr_t on);
extern void XT_SetIMEPos(uintptr_t x, uintptr_t y);

// runtime/xt_runtime.c 导出:查询编译期嵌入资源表(1=命中,返回只读数据指针与字节数)
extern int xt_embed_lookup(const char* path, const unsigned char** out_data, size_t* out_len);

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

// 读文件全部字节(宽字符路径,支持中文路径);优先命中编译期嵌入资源表,未命中再读磁盘;失败返回 NULL
static unsigned char* xt_read_file(const char* u8path, size_t* out_size) {
    // 嵌入资源优先:如 NUI.导入字体("相对路径") 打包进二进制的 TTF;返回堆副本(调用方按原逻辑释放)
    const unsigned char* edata = NULL;
    size_t elen = 0;
    if (xt_embed_lookup(u8path, &edata, &elen) && edata && elen > 0) {
        unsigned char* ebuf = (unsigned char*)malloc(elen);
        if (!ebuf) return NULL;
        memcpy(ebuf, edata, elen);
        *out_size = elen;
        return ebuf;
    }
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
// 窗口背景扩展:多色线性渐变 / 背景图片
// ============================================================
static lv_obj_t* xt_nui_obj(uintptr_t h);

// 每个界面(屏幕)各自保留渐变/图片背景状态:多界面保留在返回栈里时不能互相覆盖/删除对方的背景
#define XT_NUI_BG_MAX 64
typedef struct {
    lv_obj_t* owner;          // 所属屏幕/对象(NULL=空槽)
    lv_grad_dsc_t grad;       // 供 LVGL 样式指针持有,生命周期跟随 owner
    int grad_active;
    int grad_angle;
    lv_image_dsc_t img_dsc;
    uint8_t* img_data;
    lv_obj_t* img_obj;        // owner 的子图片控件
} XT_NUI_BgRec;
static XT_NUI_BgRec g_bg_recs[XT_NUI_BG_MAX];

static void xt_nui_bg_on_delete(lv_event_t* e) {
    XT_NUI_BgRec* rec = (XT_NUI_BgRec*)lv_event_get_user_data(e);
    lv_obj_t* target = (lv_obj_t*)lv_event_get_target(e);
    if (!rec || rec->owner != target) return;
    // owner 删除时其 img_obj 子控件由 LVGL 一并删除;这里只释放外部像素缓冲
    free(rec->img_data);
    memset(rec, 0, sizeof(*rec));
}

static XT_NUI_BgRec* xt_nui_bg_get(lv_obj_t* owner) {
    for (int i = 0; i < XT_NUI_BG_MAX; i++) {
        if (g_bg_recs[i].owner == owner) return &g_bg_recs[i];
    }
    for (int i = 0; i < XT_NUI_BG_MAX; i++) {
        if (g_bg_recs[i].owner == NULL) {
            memset(&g_bg_recs[i], 0, sizeof(g_bg_recs[i]));
            g_bg_recs[i].owner = owner;
            lv_obj_add_event_cb(owner, xt_nui_bg_on_delete, LV_EVENT_DELETE, &g_bg_recs[i]);
            return &g_bg_recs[i];
        }
    }
    xt_nui_fail("界面背景记录超过上限。", "同时保留的界面过多(最多 64 个);请返回并关闭不用的界面。");
    return NULL;
}

// 按窗口尺寸与角度重建多色线性渐变几何(start/end 向量);色标数据保留在 grad->stops 中
static void xt_nui_bg_grad_geometry(lv_grad_dsc_t* grad, int w, int hh, int angle) {
    if (w <= 0) w = 1;
    if (hh <= 0) hh = 1;
    double rad = (double)angle * 3.14159265358979323846 / 180.0;
    double dx = cos(rad), dy = sin(rad);
    double half = fabs(dx) * (double)w * 0.5 + fabs(dy) * (double)hh * 0.5;
    int cx = w / 2, cy = hh / 2;
    int sx = (int)(cx - dx * half), sy = (int)(cy - dy * half);
    int ex = (int)(cx + dx * half), ey = (int)(cy + dy * half);
    lv_grad_linear_init(grad, sx, sy, ex, ey, LV_GRAD_EXTEND_PAD);
}

static int xt_nui_parse_hex_span(const char* s, uint32_t* rgb, uint32_t* opa) {
    if (!s || s[0] != '#') return 0;
    size_t n = strlen(s);
    if (n != 7 && n != 9) return 0;
    for (size_t i = 1; i < n; i++) {
        char c = s[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return 0;
    }
    *rgb = (uint32_t)strtoul(s + 1, NULL, 16) & 0xFFFFFFu;
    *opa = n == 9 ? ((uint32_t)strtoul(s + 7, NULL, 16) & 0xFFu) : 255u;
    return 1;
}

// 设置多色线性渐变背景;spec 形如 "90|#FF0000@0,#00FF00@50,#0000FF@100"
// 角度单位度:0=左→右,90=上→下,可任意角度;@后可省略(自动均分 0..100)
void xt_nui_set_bg_gradient(uintptr_t h, uintptr_t spec) {
    lv_obj_t* o = xt_nui_obj(h);
    const char* sp = xt_cstr(spec);
    char buf[2048];
    strncpy(buf, sp, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = 0;
    char* bar = strchr(buf, '|');
    if (!bar) xt_nui_fail("背景渐变规格无效。", "内部格式:角度|#色@位置,...");
    *bar = 0;
    int angle = atoi(buf);
    lv_color_t cols[LV_GRADIENT_MAX_STOPS];
    lv_opa_t opas[LV_GRADIENT_MAX_STOPS];
    uint8_t fracs[LV_GRADIENT_MAX_STOPS];
    int has_frac = 0;
    int has_missing = 0;
    int n = 0;
    for (char* tok = strtok(bar + 1, ","); tok; tok = strtok(NULL, ",")) {
        if (n >= LV_GRADIENT_MAX_STOPS) xt_nui_fail("背景渐变色标过多。", "最多 8 个色标。");
        char* at = strchr(tok, '@');
        int pos = -1;
        if (at) { *at = 0; pos = atoi(at + 1); has_frac = 1; if (pos < 0) pos = 0; if (pos > 100) pos = 100; }
        else has_missing = 1;
        uint32_t rgb = 0, opa = 255;
        if (!xt_nui_parse_hex_span(tok, &rgb, &opa)) xt_nui_fail("背景渐变颜色格式无效。", "应为 #RRGGBB 或 #RRGGBBAA。");
        cols[n] = lv_color_hex(rgb);
        opas[n] = (lv_opa_t)opa;
        fracs[n] = pos < 0 ? 0 : (uint8_t)(pos * 255 / 100);
        n++;
    }
    if (n < 2) xt_nui_fail("背景渐变至少需要 2 个颜色。", "检查 background.colors。");
    if (has_frac && has_missing) xt_nui_fail("背景渐变的色标位置必须全部给出或全部省略。", "background.stops 数组长度必须与 colors 相同。");
    if (!has_frac) {
        for (int i = 0; i < n; i++) fracs[i] = (uint8_t)(255 * i / (n - 1));
    } else {
        for (int i = 1; i < n; i++) {
            if (fracs[i] <= fracs[i - 1]) xt_nui_fail("背景渐变色标位置必须严格递增(0~100)。", "检查 background.stops 是否按 0→100 排列且不重复。");
        }
    }
    XT_NUI_BgRec* rec = xt_nui_bg_get(o);
    if (!rec) return;
    memset(&rec->grad, 0, sizeof(rec->grad));
    lv_grad_init_stops(&rec->grad, cols, opas, fracs, n);
    int w = g_disp.w > 0 ? (int)g_disp.w : lv_obj_get_width(o);
    int hh = g_disp.h > 0 ? (int)g_disp.h : lv_obj_get_height(o);
    xt_nui_bg_grad_geometry(&rec->grad, w, hh, angle);
    rec->grad_angle = angle;
    rec->grad_active = 1;
    lv_obj_set_style_bg_grad(o, &rec->grad, 0);
    lv_obj_set_style_bg_grad_dir(o, LV_GRAD_DIR_LINEAR, 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
}

// 设置背景图片(以屏幕子图片控件铺底;fit: 拉伸/适应/覆盖/居中/平铺)
void xt_nui_set_bg_image(uintptr_t h, uintptr_t path, uintptr_t fit) {
    lv_obj_t* parent = xt_nui_obj(h);
    const char* p = xt_cstr(path);
    if (!p[0]) xt_nui_fail("背景图片路径为空。", "检查 background.image。");
    size_t sz = 0;
    unsigned char* raw = xt_read_file(p, &sz);
    if (!raw || sz == 0) {
        if (raw) free(raw);
        xt_nui_fail("背景图片读不到文件。", "检查 background.image 路径与当前工作目录。");
    }
    const char* ext = strrchr(p, '.');
    if (!ext) { free(raw); xt_nui_fail("背景图片缺少扩展名。", "支持 .png/.bmp/.jpg 等。"); }
    Image img = LoadImageFromMemory(ext, raw, (int)sz);
    free(raw);
    if (!img.data) xt_nui_fail("背景图片解码失败。", "确认图片格式有效(raylib 支持 PNG/BMP/JPG 等)。");
    ImageFormat(&img, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
    size_t nbytes = (size_t)img.width * (size_t)img.height * 4;
    uint8_t* pixels = (uint8_t*)malloc(nbytes);
    if (!pixels) { UnloadImage(img); xt_nui_fail("背景图片内存不足。", "缩小图片尺寸。"); }
    // raylib R8G8B8A8 → LVGL ARGB8888 内存字节序 B,G,R,A
    const uint8_t* srcpx = (const uint8_t*)img.data;
    for (size_t i = 0; i < (size_t)img.width * (size_t)img.height; i++) {
        pixels[i * 4 + 0] = srcpx[i * 4 + 2];
        pixels[i * 4 + 1] = srcpx[i * 4 + 1];
        pixels[i * 4 + 2] = srcpx[i * 4 + 0];
        pixels[i * 4 + 3] = srcpx[i * 4 + 3];
    }
    int iw = img.width, ih = img.height;
    UnloadImage(img);
    XT_NUI_BgRec* rec = xt_nui_bg_get(parent);
    if (!rec) { free(pixels); return; }
    if (rec->img_obj) { lv_obj_delete(rec->img_obj); rec->img_obj = NULL; }
    free(rec->img_data);
    rec->img_data = pixels;
    memset(&rec->img_dsc, 0, sizeof(rec->img_dsc));
    rec->img_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    rec->img_dsc.header.cf = LV_COLOR_FORMAT_ARGB8888;
    rec->img_dsc.header.w = (uint32_t)iw;
    rec->img_dsc.header.h = (uint32_t)ih;
    rec->img_dsc.header.stride = (uint32_t)(iw * 4);
    rec->img_dsc.data_size = (uint32_t)nbytes;
    rec->img_dsc.data = rec->img_data;
    int w = lv_obj_get_width(parent), hh = lv_obj_get_height(parent);
    if (w <= 0) w = g_disp.w > 0 ? g_disp.w : iw;
    if (hh <= 0) hh = g_disp.h > 0 ? g_disp.h : ih;
    lv_obj_t* im = lv_image_create(parent);
    lv_image_set_src(im, &rec->img_dsc);
    lv_obj_set_pos(im, 0, 0);
    lv_obj_set_size(im, w, hh);
    const char* ft = xt_cstr(fit);
    lv_image_align_t align = LV_IMAGE_ALIGN_COVER;
    if (strcmp(ft, "拉伸") == 0 || strcmp(ft, "stretch") == 0) align = LV_IMAGE_ALIGN_STRETCH;
    else if (strcmp(ft, "适应") == 0 || strcmp(ft, "contain") == 0) align = LV_IMAGE_ALIGN_CONTAIN;
    else if (strcmp(ft, "居中") == 0 || strcmp(ft, "center") == 0) align = LV_IMAGE_ALIGN_CENTER;
    else if (strcmp(ft, "平铺") == 0 || strcmp(ft, "tile") == 0) align = LV_IMAGE_ALIGN_TILE;
    else if (strcmp(ft, "覆盖") == 0 || strcmp(ft, "cover") == 0) align = LV_IMAGE_ALIGN_COVER;
    else xt_nui_fail("背景图片 fit 无效。", "可用:拉伸/适应/覆盖/居中/平铺。");
    lv_image_set_inner_align(im, align);
    lv_obj_remove_flag(im, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_move_to_index(im, 0);
    rec->img_obj = im;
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
static uint32_t* g_win_upload = NULL;   // 上屏重排缓冲:R,G,B,A(raylib 纹理格式)由帧缓冲 B,G,R,A 转换而来
// 窗口选项(.nui 窗口字段):可否移动/回车下移焦点/F1帮助/Esc关闭/保持标题条激活/关闭按钮
static int g_win_movable = 1;
static int g_win_enter_focus = 0;
static int g_win_help_enabled = 0;
static char g_win_help_path[1024] = "";
static int g_win_keep_title = 0;
static int g_win_close_enabled = 1;
static int g_win_resizable = 1;
static int g_win_controls = 7;
static int g_win_border = 1;
static int g_win_close_requested = 0;   // 自绘标题栏关闭按钮请求退出(由 should_close 消费)
static void xt_nui_push_key(uint32_t k);
static uint32_t xt_nui_unicode_to_key(uint32_t cp);
#ifdef _WIN32
#define XT_NUI_WM_IME_STARTCOMP 0x010D
#define XT_NUI_WM_IME_ENDCOMP   0x010E
#define XT_NUI_WM_IME_CHAR      0x0286
static XT_NUI_WNDPROC g_nui_prev_proc = NULL;
static int g_nui_subclassed = 0;
static uint32_t g_nui_ime_high_surrogate = 0;
static intptr_t __stdcall xt_nui_winproc(void* hwnd, unsigned int msg, uintptr_t wp, intptr_t lp) {
    if (msg == XT_NUI_WM_IME_CHAR) {
        // Windows IME 结果串由 DefWindowProc 逐字 SendMessage(WM_IME_CHAR) 送进窗口过程。
        // 这里在进 GLFW/raylib 字符队列(仅 16 字符/帧,长句上屏会丢字)之前截走,直接进本桥键队列。
        uint32_t u = (uint32_t)(wp & 0xFFFFu);
        if (u >= 0xD800u && u <= 0xDBFFu) {
            g_nui_ime_high_surrogate = u;
        } else if (u >= 0xDC00u && u <= 0xDFFFu && g_nui_ime_high_surrogate) {
            uint32_t cp = 0x10000u + ((g_nui_ime_high_surrogate - 0xD800u) << 10) + (u - 0xDC00u);
            g_nui_ime_high_surrogate = 0;
            xt_nui_push_key(xt_nui_unicode_to_key(cp));
        } else {
            g_nui_ime_high_surrogate = 0;
            if (u != 0) xt_nui_push_key(xt_nui_unicode_to_key(u));
        }
        return 0;
    }
    if (msg == XT_NUI_WM_IME_STARTCOMP || msg == XT_NUI_WM_IME_ENDCOMP) g_nui_ime_high_surrogate = 0;
    if (!g_win_movable && msg == 0x00A1 /* WM_NCLBUTTONDOWN */ && (int)wp == 2 /* HTCAPTION */) return 0;
    if (g_win_keep_title && msg == 0x0086 /* WM_NCACTIVATE */) return 1;
    if (!g_win_close_enabled && (msg == 0x0010 /* WM_CLOSE */ || (msg == 0x0112 /* WM_SYSCOMMAND */ && ((int)wp & 0xFFF0) == 0xF060 /* SC_CLOSE */))) return 0;
    if (g_nui_prev_proc) return CallWindowProcW(g_nui_prev_proc, hwnd, msg, wp, lp);
    return DefWindowProcW(hwnd, msg, wp, lp);
}
static void xt_nui_install_winproc(void) {
    void* hwnd = GetWindowHandle();
    if (!hwnd || g_nui_subclassed) return;
    intptr_t prev = SetWindowLongPtrW(hwnd, -4 /* GWLP_WNDPROC */, (intptr_t)xt_nui_winproc);
    if (prev) {
        g_nui_prev_proc = (XT_NUI_WNDPROC)prev;
        g_nui_subclassed = 1;
    }
}
#endif
static void xt_nui_open_help(void) {
#ifdef _WIN32
    if (!g_win_help_enabled || !g_win_help_path[0]) return;
    int wn = MultiByteToWideChar(65001, 0, g_win_help_path, -1, NULL, 0);
    if (wn <= 0) return;
    XT_WCHAR* wide = (XT_WCHAR*)malloc((size_t)wn * sizeof(XT_WCHAR));
    if (!wide) return;
    MultiByteToWideChar(65001, 0, g_win_help_path, -1, wide, wn);
    void* shell = LoadLibraryA("shell32.dll");
    if (shell) {
        typedef intptr_t (__stdcall *XT_SHELL_EXEC)(void*, const XT_WCHAR*, const XT_WCHAR*, const XT_WCHAR*, const XT_WCHAR*, int);
        XT_SHELL_EXEC fn = (XT_SHELL_EXEC)GetProcAddress(shell, "ShellExecuteW");
        // ShellExecuteW(hwnd, lpOperation, lpFile, lpParameters, lpDirectory, nShowCmd):
        // 原实现把 wide 误传到 lpOperation、lpFile 传 NULL,导致 F1 无反应
        if (fn) fn(NULL, (const XT_WCHAR*)L"open", wide, NULL, NULL, 1 /* SW_SHOWNORMAL */);
    }
    free(wide);
#endif
}
static lv_indev_t* g_win_mouse = NULL;
static lv_indev_t* g_win_keypad = NULL;
#define XT_NUI_KEYQ_CAP 512
static uint32_t g_key_q[XT_NUI_KEYQ_CAP];
static int g_key_head = 0, g_key_tail = 0;
static int g_key_release_pending = 0;   // 每输出一个按键后必须先补一次松开,pressed→pressed 会被 LVGL 当作长按重复
static lv_obj_t* g_focus_textarea = NULL;
static char g_ime_prev[1024];   // 当前输入法预编辑串(UTF-8;只画不改编辑框内容)
static int g_ime_x = -1, g_ime_y = -1;   // 上次设置的候选窗位置
static char* g_ime_placeholder_saved = NULL;  // 预编辑期间暂存的占位文字
static int g_ime_placeholder_hidden = 0;
static int g_ime_cursor_hidden = 0;           // 预编辑期间是否隐藏了 LVGL 自带光标样式
static float g_wheel_acc_x = 0.0f, g_wheel_acc_y = 0.0f;  // 滚轮累计(支持小数步进)
static uintptr_t g_rclick_handle = 0;   // 右键按下时命中的控件句柄(松开在同一控件上才算右键点击)
static int g_r_down_prev = 0;           // 上一帧右键按下状态(边缘检测)
static uint32_t g_evt_rpress = 0, g_evt_rrelease = 0, g_evt_rclick = 0;  // 右键自定义事件码(init 时注册)
static uintptr_t xt_nui_register(lv_obj_t* obj);
static lv_obj_t* xt_nui_try_obj(uintptr_t h);

static lv_obj_t* xt_nui_active_screen(void) {
    if (g_disp.disp) {
        lv_obj_t* s = lv_display_get_screen_active(g_disp.disp);
        if (s) return s;
    }
    return lv_screen_active();
}
static lv_group_t* xt_nui_active_group(void);
static lv_group_t* xt_nui_group_for_screen(lv_obj_t* scr, int create);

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
    int next = (g_key_tail + 1) % XT_NUI_KEYQ_CAP;
    if (next == g_key_head) return;   // 队列满(单帧超过 511 个输入事件):丢弃新键,不破坏队列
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
    // LVGL 键设备把「按下」当作一次键入,连续 PRESSED 会被当成按住同一键的长按重复而不发送事件;
    // 因此队列里每个键都要拆成 PRESSED → RELEASED 两次读取,才能让中文输入法一次上屏的多个字全部进入编辑框。
    if (g_key_release_pending) {
        data->key = 0;
        data->state = LV_INDEV_STATE_RELEASED;
        g_key_release_pending = 0;
        data->continue_reading = (g_key_head != g_key_tail);
        return;
    }
    if (g_key_head != g_key_tail) {
        data->key = g_key_q[g_key_head];
        g_key_head = (g_key_head + 1) % XT_NUI_KEYQ_CAP;
        data->state = LV_INDEV_STATE_PRESSED;
        g_key_release_pending = 1;
        data->continue_reading = true;   // 下一次读取必定补发松开
    } else {
        data->key = 0;
        data->state = LV_INDEV_STATE_RELEASED;
        data->continue_reading = false;
    }
}

static uint32_t xt_nui_tick_cb(void) {
    return (uint32_t)(GetTime() * 1000.0);
}

static char* xt_nui_str_dup(const char* s) {
    if (!s) return NULL;
    size_t n = strlen(s);
    char* out = (char*)malloc(n + 1);
    if (!out) return NULL;
    memcpy(out, s, n + 1);
    return out;
}

static void xt_nui_str_copy(char* dst, size_t cap, const char* src) {
    if (!dst || cap == 0) return;
    if (!src) { dst[0] = 0; return; }
    size_t n = strlen(src);
    if (n >= cap) {
        n = cap - 1;
        while (n > 0 && ((unsigned char)src[n] & 0xC0u) == 0x80u) n--;   // 不截断 UTF-8 续字节
    }
    memcpy(dst, src, n);
    dst[n] = 0;
}

static uint32_t xt_nui_utf8_decode(const unsigned char* p, int* adv) {
    if (!p || !p[0]) { if (adv) *adv = 0; return 0; }
    unsigned char c = p[0];
    if (c < 0x80) { if (adv) *adv = 1; return c; }
    int n;
    uint32_t cp;
    if ((c & 0xE0u) == 0xC0u) { n = 2; cp = c & 0x1Fu; }
    else if ((c & 0xF0u) == 0xE0u) { n = 3; cp = c & 0x0Fu; }
    else if ((c & 0xF8u) == 0xF0u) { n = 4; cp = c & 0x07u; }
    else { if (adv) *adv = 1; return 0xFFFDu; }
    for (int i = 1; i < n; i++) {
        unsigned char b = p[i];
        if ((b & 0xC0u) != 0x80u) { if (adv) *adv = 1; return 0xFFFDu; }
        cp = (cp << 6) | (b & 0x3Fu);
    }
    if (adv) *adv = n;
    return cp;
}

// UTF-8 串按字体度量求宽(不依赖 LVGL 私有 lv_text_get_width)
static int32_t xt_nui_text_width(const lv_font_t* font, const char* text, int32_t letter_space) {
    if (!font || !text || !text[0]) return 0;
    const unsigned char* p = (const unsigned char*)text;
    int adv = 0;
    uint32_t ch = xt_nui_utf8_decode(p, &adv);
    int32_t w = 0;
    int count = 0;
    while (ch) {
        const unsigned char* q = p + adv;
        int adv2 = 0;
        uint32_t next = xt_nui_utf8_decode(q, &adv2);
        int32_t cw = lv_font_get_glyph_width(font, ch, next);
        if (cw > 0) {
            if (count) w += letter_space;
            w += cw;
            count++;
        }
        p = q;
        adv = adv2;
        ch = next;
    }
    return w;
}

// 编辑框光标在屏幕上的视觉位置(沿用 textarea 绘光标时的标签坐标算法)
static void xt_nui_textarea_geom(lv_obj_t* o, int32_t* out_x, int32_t* out_y, int32_t* out_line_h) {
    int32_t x = 0, y = 0, lh = 0;
    if (o) {
        lv_obj_t* label = lv_textarea_get_label(o);
        if (label) {
            lv_area_t lc;
            lv_obj_get_coords(label, &lc);
            lv_point_t lp;
            lv_label_get_letter_pos(label, lv_textarea_get_cursor_pos(o), &lp);
            const lv_font_t* font = lv_obj_get_style_text_font(o, LV_PART_MAIN);
            lh = font ? lv_font_get_line_height(font) : 0;
            if (lh <= 0) lh = lv_obj_get_height(label);
            x = lc.x1 + lp.x;
            y = lc.y1 + lp.y;
        }
    }
    if (out_x) *out_x = x;
    if (out_y) *out_y = y;
    if (out_line_h) *out_line_h = lh;
}

static void xt_nui_ime_set_saved_placeholder(const char* s) {
    char* dup = xt_nui_str_dup(s ? s : "");
    if (!dup) return;
    free(g_ime_placeholder_saved);
    g_ime_placeholder_saved = dup;
    g_ime_placeholder_hidden = 1;
}

static void xt_nui_ime_hide_placeholder(lv_obj_t* o) {
    if (!o || g_ime_placeholder_hidden) return;
    const char* ph = lv_textarea_get_placeholder_text(o);
    if (!ph || !ph[0]) return;
    char* dup = xt_nui_str_dup(ph);
    if (!dup) return;
    free(g_ime_placeholder_saved);
    g_ime_placeholder_saved = dup;
    g_ime_placeholder_hidden = 1;
    lv_textarea_set_placeholder_text(o, "");
}

static void xt_nui_ime_restore_placeholder(lv_obj_t* o) {
    if (!g_ime_placeholder_hidden) return;
    char* saved = g_ime_placeholder_saved;
    g_ime_placeholder_saved = NULL;
    g_ime_placeholder_hidden = 0;
    if (o) lv_textarea_set_placeholder_text(o, saved ? saved : "");
    free(saved);
}

static void xt_nui_ime_drop_placeholder(void) {
    free(g_ime_placeholder_saved);
    g_ime_placeholder_saved = NULL;
    g_ime_placeholder_hidden = 0;
}

// 预编辑期间隐藏 LVGL 自带光标(只对 PART_CURSOR 设局部 OPA=0),由绘制回调在组合串尾画光标
static void xt_nui_ime_hide_cursor(lv_obj_t* o) {
    if (!o || g_ime_cursor_hidden) return;
    lv_style_value_t v;
    v.num = LV_OPA_TRANSP;
    lv_obj_set_local_style_prop(o, LV_STYLE_OPA, v, LV_PART_CURSOR);
    g_ime_cursor_hidden = 1;
}

static void xt_nui_ime_show_cursor(lv_obj_t* o) {
    if (!g_ime_cursor_hidden) return;
    if (o) lv_obj_remove_local_style_prop(o, LV_STYLE_OPA, LV_PART_CURSOR);
    g_ime_cursor_hidden = 0;
}

static void xt_nui_ime_clear_visuals(lv_obj_t* o, int restore_placeholder, int invalidate) {
    g_ime_prev[0] = 0;
    xt_nui_ime_show_cursor(o);
    if (restore_placeholder) xt_nui_ime_restore_placeholder(o);
    else xt_nui_ime_drop_placeholder();
    if (invalidate && o) lv_obj_invalidate(o);
}

// 候选窗跟随编辑框内光标(含预编辑串宽度):定位点给光标行底,IME 下方预留 26px 后候选窗贴行底
static void xt_nui_ime_update_pos(lv_obj_t* o) {
    if (!o) return;
    lv_obj_update_layout(o);
    int32_t cx = 0, cy = 0, lh = 0;
    xt_nui_textarea_geom(o, &cx, &cy, &lh);
    const lv_font_t* font = lv_obj_get_style_text_font(o, LV_PART_MAIN);
    int32_t lspace = lv_obj_get_style_text_letter_space(o, LV_PART_MAIN);
    int32_t comp_w = xt_nui_text_width(font, g_ime_prev, lspace);
    int fx = cx + comp_w;
    int fy = cy + lh - 26;
    if (fx < 0) fx = 0;
    if (fy < 0) fy = 0;
    if (fx != g_ime_x || fy != g_ime_y) {
        g_ime_x = fx;
        g_ime_y = fy;
        // 渲染桥形参走玄铁标记整数 ABI(xt_ni/XT_TO_INT),C 侧必须打包成标记整数,不能传裸坐标
        XT_SetIMEPos(XT_FROM_INT(fx), XT_FROM_INT(fy));
    }
}

// 同步输入法预编辑串:只在编辑框内叠加绘制(不改真实内容/不触发值改变),提交结果仍走字符队列
static void xt_nui_sync_ime(void) {
    if (!g_focus_textarea) return;
    uintptr_t comp_obj = XT_IME_GetComp();   // 新 XTString 对象,用完要还
    const char* comp = "";
    if (IS_REAL(comp_obj) && ((XTObject*)comp_obj)->type_id == XT_TYPE_STRING) {
        XTString* cs = (XTString*)comp_obj;
        if (cs->data) comp = cs->data;
    }
    char next_comp[sizeof(g_ime_prev)];
    xt_nui_str_copy(next_comp, sizeof(next_comp), comp);
    if (IS_REAL(comp_obj)) xt_release(comp_obj);
    if (strcmp(next_comp, g_ime_prev) != 0) {
        memcpy(g_ime_prev, next_comp, sizeof(g_ime_prev));
        if (g_ime_prev[0]) {
            xt_nui_ime_hide_cursor(g_focus_textarea);
        } else {
            xt_nui_ime_show_cursor(g_focus_textarea);
            xt_nui_ime_restore_placeholder(g_focus_textarea);
        }
        lv_obj_invalidate(g_focus_textarea);
    }
    if (g_ime_prev[0]) {
        xt_nui_ime_hide_cursor(g_focus_textarea);
        const char* txt = lv_textarea_get_text(g_focus_textarea);
        if (!txt || !txt[0]) xt_nui_ime_hide_placeholder(g_focus_textarea);
    }
    xt_nui_ime_update_pos(g_focus_textarea);
}

// 编辑框获得焦点/失去焦点时切换 IME 上下文;候选窗位置实时定位到光标。
// force=1 用于切换界面回到已保留屏幕时恢复该屏焦点编辑框;普通 FOCUSED 只接受当前活动屏幕,
// 避免构建未显示的新屏幕时控件自动获焦提前抢走 IME。
static void xt_nui_ta_focus_apply_ex(lv_obj_t* o, int force) {
    if (!o) return;
    if (!force && lv_obj_get_screen(o) != xt_nui_active_screen()) return;
    if (g_focus_textarea && g_focus_textarea != o) {
        xt_nui_ime_clear_visuals(g_focus_textarea, 1, 1);
        g_ime_prev[0] = 0;
    }
    g_focus_textarea = o;
    // 渲染桥按玄铁 ABI 解析布尔/整数,必须传标记整数(裸 1 会被 XT_TO_INT 解成 0)
    XT_IME_Enable(XT_FROM_INT(1));
    g_ime_x = -1;
    g_ime_y = -1;
    xt_nui_ime_update_pos(o);
    lv_obj_invalidate(o);
}
static void xt_nui_ta_focus_apply(lv_obj_t* o) {
    xt_nui_ta_focus_apply_ex(o, 0);
}

static void xt_nui_ta_focus_cb(lv_event_t* e) {
    lv_obj_t* o = (lv_obj_t*)lv_event_get_target(e);
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_FOCUSED) {
        xt_nui_ta_focus_apply(o);
    } else if (code == LV_EVENT_DEFOCUSED) {
        if (g_focus_textarea == o) {
            xt_nui_ime_clear_visuals(o, 1, 1);
            g_focus_textarea = NULL;
            g_ime_x = -1;
            g_ime_y = -1;
#ifdef _WIN32
            g_nui_ime_high_surrogate = 0;
#endif
            XT_IME_Enable(XT_FROM_INT(0));
        }
    } else if (code == LV_EVENT_DELETE) {
        if (g_focus_textarea == o) {
            xt_nui_ime_clear_visuals(o, 0, 0);
            g_focus_textarea = NULL;
            g_ime_x = -1;
            g_ime_y = -1;
#ifdef _WIN32
            g_nui_ime_high_surrogate = 0;
#endif
            XT_IME_Enable(XT_FROM_INT(0));
        }
    }
}

static int xt_nui_area_intersect(lv_area_t* out, const lv_area_t* a, const lv_area_t* b) {
    lv_area_t r;
    r.x1 = a->x1 > b->x1 ? a->x1 : b->x1;
    r.y1 = a->y1 > b->y1 ? a->y1 : b->y1;
    r.x2 = a->x2 < b->x2 ? a->x2 : b->x2;
    r.y2 = a->y2 < b->y2 ? a->y2 : b->y2;
    if (r.x1 > r.x2 || r.y1 > r.y2) return 0;
    *out = r;
    return 1;
}

// 预编辑串叠加绘制(编辑框 DRAW_POST 回调,位于 LVGL 原生光标之后):
// 按光标位置画组合串+下划线,末尾画光标;背景为纯色时先盖掉下层原文字,避免重叠。
static void xt_nui_ta_draw_comp_cb(lv_event_t* e) {
    lv_obj_t* o = (lv_obj_t*)lv_event_get_target(e);
    if (o != g_focus_textarea || !g_ime_prev[0]) return;
    lv_layer_t* layer = lv_event_get_layer(e);
    lv_obj_t* label = lv_textarea_get_label(o);
    if (!layer || !label) return;
    const lv_font_t* font = lv_obj_get_style_text_font(o, LV_PART_MAIN);
    if (!font) return;
    lv_area_t lc;
    lv_obj_get_coords(label, &lc);
    lv_point_t lp;
    lv_label_get_letter_pos(label, lv_textarea_get_cursor_pos(o), &lp);
    int32_t line_h = lv_font_get_line_height(font);
    int32_t lspace = lv_obj_get_style_text_letter_space(o, LV_PART_MAIN);
    int32_t w = xt_nui_text_width(font, g_ime_prev, lspace);
    int32_t x = lc.x1 + lp.x;
    int32_t y = lc.y1 + lp.y;
    lv_area_t area = { x, y, x + (w > 0 ? w - 1 : 0), y + line_h - 1 };
    lv_area_t content;
    lv_obj_get_content_coords(o, &content);
    lv_area_t patch;
    if (w > 0 && xt_nui_area_intersect(&patch, &area, &content)) {
        lv_opa_t bg_opa = lv_obj_get_style_bg_opa(o, LV_PART_MAIN);
        if (bg_opa > LV_OPA_MIN
            && lv_obj_get_style_bg_grad_dir(o, LV_PART_MAIN) == LV_GRAD_DIR_NONE
            && lv_obj_get_style_bg_image_src(o, LV_PART_MAIN) == NULL) {
            lv_draw_rect_dsc_t bg;
            lv_draw_rect_dsc_init(&bg);
            bg.base.layer = layer;
            bg.bg_opa = bg_opa;
            bg.bg_color = lv_obj_get_style_bg_color(o, LV_PART_MAIN);
            bg.border_opa = LV_OPA_TRANSP;
            bg.outline_opa = LV_OPA_TRANSP;
            bg.shadow_opa = LV_OPA_TRANSP;
            bg.bg_image_opa = LV_OPA_TRANSP;
            bg.radius = 0;
            lv_draw_rect(layer, &bg, &patch);
        }
        lv_draw_label_dsc_t dsc;
        lv_draw_label_dsc_init(&dsc);
        dsc.base.layer = layer;
        lv_obj_init_draw_label_dsc(o, LV_PART_MAIN, &dsc);
        dsc.text = g_ime_prev;
        dsc.text_local = false;
        dsc.align = LV_TEXT_ALIGN_LEFT;
        dsc.decor |= LV_TEXT_DECOR_UNDERLINE;
        dsc.flag |= LV_TEXT_FLAG_EXPAND;
        lv_draw_label(layer, &dsc, &area);
        if ((lv_tick_get() / 500u) % 2u == 0u) {
            lv_area_t ca = { x + w, y, x + w + 1, y + line_h - 1 };
            lv_area_t cap;
            if (xt_nui_area_intersect(&cap, &ca, &content)) {
                lv_draw_rect_dsc_t cd;
                lv_draw_rect_dsc_init(&cd);
                cd.base.layer = layer;
                cd.bg_opa = LV_OPA_COVER;
                cd.bg_color = lv_obj_get_style_text_color(o, LV_PART_MAIN);
                cd.border_opa = LV_OPA_TRANSP;
                cd.outline_opa = LV_OPA_TRANSP;
                cd.shadow_opa = LV_OPA_TRANSP;
                cd.bg_image_opa = LV_OPA_TRANSP;
                cd.radius = 0;
                lv_draw_rect(layer, &cd, &cap);
            }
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
    SetConfigFlags(FLAG_MSAA_4X_HINT | FLAG_VSYNC_HINT);
    InitWindow((int)wi, (int)hi, xt_cstr(title));
    if (!IsWindowReady()) {
        xt_nui_fail("创建窗口 失败:窗口未能初始化。", "检查桌面图形环境(OpenGL)。");
    }
    SetExitKey(0);       // ESC 留给界面控件用,不直接退出程序;关闭靠窗口按钮或 NUI.关闭窗口()
    SetTargetFPS(120);   // LVGL 刷新周期 15ms(~66fps);主循环上限 120 允许高刷屏超过 60fps
    size_t bytes = (size_t)wi * (size_t)hi * 4;
    uint32_t* pixels = (uint32_t*)calloc(bytes, 1);
    if (!pixels) {
        CloseWindow();
        xt_nui_fail("创建窗口 分配帧缓冲失败。", "减小窗口尺寸。");
    }
    uint32_t* upload = (uint32_t*)calloc(bytes, 1);
    if (!upload) {
        free(pixels);
        CloseWindow();
        xt_nui_fail("创建窗口 分配上屏缓冲失败。", "减小窗口尺寸。");
    }
    lv_display_t* disp = lv_display_create((int32_t)wi, (int32_t)hi);
    if (!disp) {
        free(upload);
        free(pixels);
        CloseWindow();
        xt_nui_fail("创建窗口 创建显示失败。", "LVGL 未能创建显示对象。");
    }
    // LVGL ARGB8888 在内存中的字节序是 B,G,R,A(小端 0xAARRGGBB),而 raylib 纹理要求 R,G,B,A;
    // 上屏前必须经 g_win_upload 做 R/B 通道交换,否则橙色显示成蓝色、主题蓝显示成橙色。
    lv_display_set_color_format(disp, LV_COLOR_FORMAT_ARGB8888);
    lv_display_set_buffers(disp, pixels, NULL, (uint32_t)bytes, LV_DISPLAY_RENDER_MODE_DIRECT);
    lv_display_set_flush_cb(disp, xt_nui_flush);
    memset(&g_disp, 0, sizeof(g_disp));
    g_disp.disp = disp;
    g_disp.pixels = pixels;
    g_disp.w = (int32_t)wi;
    g_disp.h = (int32_t)hi;
    g_disp.windowed = 1;
    g_win_upload = upload;

    Image img;
    memset(&img, 0, sizeof(img));
    img.data = g_win_upload;
    img.width = (int)wi;
    img.height = (int)hi;
    img.mipmaps = 1;
    img.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
    g_win_tex = LoadTextureFromImage(img);
    if (g_win_tex.id == 0) {
        free(pixels);
        free(upload);
        g_win_upload = NULL;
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
    g_key_release_pending = 0;
    g_focus_textarea = NULL;
    g_ime_prev[0] = 0;
    g_ime_x = -1;
    g_ime_y = -1;
    xt_nui_ime_drop_placeholder();
    g_ime_cursor_hidden = 0;
#ifdef _WIN32
    g_nui_ime_high_surrogate = 0;
    g_nui_prev_proc = NULL;
    g_nui_subclassed = 0;
#endif
    g_wheel_acc_x = 0.0f;
    g_wheel_acc_y = 0.0f;
    g_rclick_handle = 0;
    g_r_down_prev = 0;
    g_win_movable = 1;
    g_win_enter_focus = 0;
    g_win_help_enabled = 0;
    g_win_help_path[0] = 0;
    g_win_keep_title = 0;
    g_win_close_enabled = 1;
    g_win_resizable = 1;
    g_win_controls = 7;
    g_win_border = 1;
    g_win_close_requested = 0;
    XT_IME_Hook();      // Win32:子类化窗口过程截组合串;其它平台空操作
#ifdef _WIN32
    xt_nui_install_winproc();   // 在 IME 钩子之上再接管 WM_IME_CHAR(长句上屏不限 16 字符)及窗口选项消息
#endif
    XT_IME_Enable(XT_FROM_INT(0));   // 默认关输入法,编辑框获焦时再开
    g_win_active = 1;
    return XT_FROM_INT(1);
}

#ifdef _WIN32
// 按当前窗口选项重设 Win32 样式(thickframe 仅可调整大小时启用;最大化按钮需可调整大小)。
// 切换样式会改变边框厚度/客户区大小:先记住当前客户区,切完按新样式反算外框尺寸保持客户区不变,
// 否则开了 resizable 后客户区变小、内容看似"没溢出"也会出滚动条。
static void xt_nui_apply_window_style(void) {
    void* hwnd = GetWindowHandle();
    if (!hwnd) return;
    XT_NUI_RECT cr = {0, 0, 0, 0};
    int have_client = GetClientRect(hwnd, &cr);
    int cw = cr.right - cr.left, ch = cr.bottom - cr.top;
    intptr_t ex = GetWindowLongPtrW(hwnd, -20 /* GWL_EXSTYLE */);
    intptr_t style = GetWindowLongPtrW(hwnd, -16 /* GWL_STYLE */);
    const intptr_t WS_CAPTION = 0x00C00000L, WS_SYSMENU = 0x00080000L, WS_THICKFRAME = 0x00040000L;
    const intptr_t WS_MAXBOX = 0x00010000L, WS_MINBOX = 0x00020000L;
    if (!g_win_border) {
        style &= ~(WS_CAPTION | WS_SYSMENU | WS_THICKFRAME | WS_MAXBOX | WS_MINBOX);
    } else {
        style |= (WS_CAPTION | WS_SYSMENU);
        if (g_win_resizable) style |= WS_THICKFRAME; else style &= ~WS_THICKFRAME;
        if ((g_win_controls & 1) && g_win_resizable) style |= WS_MAXBOX; else style &= ~WS_MAXBOX;
        if (g_win_controls & 2) style |= WS_MINBOX; else style &= ~WS_MINBOX;
    }
    SetWindowLongPtrW(hwnd, -16, style);
    if (have_client && cw > 0 && ch > 0) {
        XT_NUI_RECT wr = {0, 0, cw, ch};
        if (AdjustWindowRectEx(&wr, (unsigned long)style, 0, (unsigned long)ex)) {
            SetWindowPos(hwnd, NULL, 0, 0, wr.right - wr.left, wr.bottom - wr.top,
                         0x0002 | 0x0004 | 0x0010 | 0x0020 /* NOMOVE|NOZORDER|NOACTIVATE|FRAMECHANGED */);
            return;
        }
    }
    SetWindowPos(hwnd, NULL, 0, 0, 0, 0, 0x0001 | 0x0002 | 0x0010 | 0x0020 /* NOSIZE|NOMOVE|NOACTIVATE|FRAMECHANGED */);
}
#endif

// 窗口可调整大小开关(创建窗口后、应用选项前调用;默认允许)
void xt_nui_window_set_resizable(uintptr_t on) {
    g_win_resizable = xt_truth(on) ? 1 : 0;
    if (!g_win_active) return;
#ifdef _WIN32
    xt_nui_apply_window_style();
#else
    if (g_win_resizable) SetWindowState(FLAG_WINDOW_RESIZABLE);
    else ClearWindowState(FLAG_WINDOW_RESIZABLE);
#endif
}

// 应用窗口选项(创建窗口后调用):movable/enter_focus/esc_closes/show_taskbar/topmost/
// keep_title_active/controls(1=最大化 2=最小化 4=关闭)/border
void xt_nui_window_apply_flags(uintptr_t movable, uintptr_t enter_focus, uintptr_t esc_closes,
                               uintptr_t show_taskbar, uintptr_t topmost, uintptr_t keep_title_active,
                               uintptr_t controls, uintptr_t border) {
    if (!g_win_active) return;
    g_win_movable = xt_truth(movable);
    g_win_enter_focus = xt_truth(enter_focus);
    g_win_keep_title = xt_truth(keep_title_active);
    g_win_controls = (int)xt_num(controls);
    g_win_border = xt_truth(border) ? 1 : 0;
    g_win_close_enabled = (g_win_controls & 4) ? 1 : 0;
    SetExitKey(xt_truth(esc_closes) ? KEY_ESCAPE : 0);
#ifdef _WIN32
    void* hwnd = GetWindowHandle();
    if (!hwnd) return;
    xt_nui_apply_window_style();
    intptr_t ex = GetWindowLongPtrW(hwnd, -20 /* GWL_EXSTYLE */);
    const intptr_t WS_EX_TOOLWINDOW = 0x00000080L, WS_EX_APPWINDOW = 0x00040000L;
    if (xt_truth(show_taskbar)) ex = (ex & ~WS_EX_TOOLWINDOW) | WS_EX_APPWINDOW;
    else ex = (ex | WS_EX_TOOLWINDOW) & ~WS_EX_APPWINDOW;
    SetWindowLongPtrW(hwnd, -20, ex);
    SetWindowPos(hwnd, xt_truth(topmost) ? (void*)(intptr_t)-1 : (void*)(intptr_t)-2,
                 0, 0, 0, 0, 0x0001 | 0x0002 | 0x0010 | 0x0020 /* NOSIZE|NOMOVE|NOACTIVATE|FRAMECHANGED */);
    xt_nui_install_winproc();
#else
    if (xt_truth(topmost)) SetWindowState(FLAG_WINDOW_TOPMOST); else ClearWindowState(FLAG_WINDOW_TOPMOST);
    if (g_win_border) ClearWindowState(FLAG_WINDOW_UNDECORATED); else SetWindowState(FLAG_WINDOW_UNDECORATED);
    if (g_win_resizable) SetWindowState(FLAG_WINDOW_RESIZABLE); else ClearWindowState(FLAG_WINDOW_RESIZABLE);
#endif
}

// 设置窗口位置/初始状态:"通常"/"居中"/"最小化"/"最大化"
void xt_nui_window_set_position(uintptr_t name, uintptr_t w, uintptr_t h) {
    if (!g_win_active) return;
    const char* p = xt_cstr(name);
    int wi = (int)xt_num(w), hi = (int)xt_num(h);
    if (strcmp(p, "通常") == 0) return;
    if (strcmp(p, "居中") == 0) {
        int mon = GetCurrentMonitor();
        int mw = GetMonitorWidth(mon), mh = GetMonitorHeight(mon);
        SetWindowPosition((mw - wi) / 2, (mh - hi) / 2);
    } else if (strcmp(p, "最小化") == 0) {
        MinimizeWindow();
    } else if (strcmp(p, "最大化") == 0) {
        MaximizeWindow();
    } else {
        xt_nui_fail("窗口 position 无效。", "可用:通常/居中/最小化/最大化。");
    }
}

// 设置窗口图标(文件路径,支持 PNG/BMP 等 raylib 可解码格式;UTF-8 路径)
void xt_nui_window_set_icon(uintptr_t path) {
    if (!g_win_active) return;
    const char* p = xt_cstr(path);
    if (!p[0]) return;
    size_t sz = 0;
    unsigned char* data = xt_read_file(p, &sz);
    if (!data || sz == 0) {
        if (data) free(data);
        xt_nui_fail("窗口图标读不到文件。", "检查 icon 路径与图片文件是否存在。");
    }
    const char* ext = strrchr(p, '.');
    if (!ext) {
        free(data);
        xt_nui_fail("窗口图标文件缺少扩展名。", "支持 .png/.bmp/.jpg 等 raylib 可解码格式。");
    }
    Image img = LoadImageFromMemory(ext, data, (int)sz);
    free(data);
    if (!img.data) xt_nui_fail("窗口图标加载失败。", "确认图片格式有效(raylib 支持 PNG/BMP/JPG 等)。");
    ImageFormat(&img, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
    SetWindowIcon(img);
    UnloadImage(img);
}

// 设置 F1 帮助目标(路径或 URL;空串关闭)
void xt_nui_window_set_help(uintptr_t path) {
    const char* p = xt_cstr(path);
    if (!p[0]) { g_win_help_enabled = 0; g_win_help_path[0] = 0; return; }
    size_t n = strlen(p);
    if (n >= sizeof(g_win_help_path)) n = sizeof(g_win_help_path) - 1;
    memcpy(g_win_help_path, p, n);
    g_win_help_path[n] = 0;
    g_win_help_enabled = 1;
}

// 设置当前窗口标题(纯界面切换时复用同一系统窗口,按目标界面标题更新)
void xt_nui_window_set_title(uintptr_t title) {
    if (!g_win_active) return;
    SetWindowTitle(xt_cstr(title));
}

// 自绘标题栏:最小化
void xt_nui_window_minimize(void) {
    if (!g_win_active) return;
    MinimizeWindow();
}

// 自绘标题栏:最大化/还原切换
void xt_nui_window_toggle_maximize(void) {
    if (!g_win_active) return;
    if (IsWindowMaximized()) RestoreWindow();
    else MaximizeWindow();
}

// 自绘标题栏:请求关闭(与控制按钮开关联动;由 运行/窗口应关闭? 走正常关闭流程)
void xt_nui_window_request_close(void) {
    if (!g_win_active) return;
    if ((g_win_controls & 4) == 0) return;
    g_win_close_requested = 1;
}

// 自绘标题栏:按住标题栏拖动窗口(受 movable 开关约束)
void xt_nui_window_drag(void) {
    if (!g_win_active || !g_win_movable) return;
#ifdef _WIN32
    void* hwnd = GetWindowHandle();
    if (!hwnd) return;
    ReleaseCapture();
    SendMessageW(hwnd, 0x00A1 /* WM_NCLBUTTONDOWN */, 0x0002 /* HTCAPTION */, 0);
#endif
}

// 窗口应关闭?() → 布尔:用户点了关闭按钮(或系统请求退出)时为真
uintptr_t xt_nui_window_should_close(void) {
    if (!g_win_active) return 1;
    if (g_win_close_requested) return 1;
    return WindowShouldClose() ? 1 : 0;
}

// 帧缓冲(B,G,R,A) → raylib 纹理(R,G,B,A);保持 g_disp.pixels 原样供 取像素/保存位图 使用
static void xt_nui_frame_to_rgba(const uint32_t* src, uint32_t* dst, size_t count) {
    uint8_t* out = (uint8_t*)dst;
    for (size_t i = 0; i < count; i++) {
        uint32_t p = src[i];
        out[i * 4 + 0] = (uint8_t)((p >> 16) & 0xFFu);   // R
        out[i * 4 + 1] = (uint8_t)((p >> 8) & 0xFFu);    // G
        out[i * 4 + 2] = (uint8_t)(p & 0xFFu);           // B
        out[i * 4 + 3] = (uint8_t)((p >> 24) & 0xFFu);   // A
    }
}

// 窗口被拖动边缘/最大化/还原后同步帧缓冲、LVGL 显示分辨率与背景
static void xt_nui_window_sync_size(void) {
    if (!g_win_active || !g_disp.disp) return;
    int sw = GetScreenWidth();
    int sh = GetScreenHeight();
    if (sw <= 0 || sh <= 0) return;
    if (sw == (int)g_disp.w && sh == (int)g_disp.h) return;
    if (sw > 16384) sw = 16384;
    if (sh > 16384) sh = 16384;
    size_t bytes = (size_t)sw * (size_t)sh * 4;
    uint32_t* pixels = (uint32_t*)calloc(bytes, 1);
    uint32_t* upload = (uint32_t*)calloc(bytes, 1);
    if (!pixels || !upload) {
        free(pixels);
        free(upload);
        return;
    }
    uint32_t* old_pixels = g_disp.pixels;
    uint32_t* old_upload = g_win_upload;
    g_disp.pixels = pixels;
    g_disp.w = (int32_t)sw;
    g_disp.h = (int32_t)sh;
    g_win_upload = upload;
    lv_display_set_resolution(g_disp.disp, (int32_t)sw, (int32_t)sh);
    lv_display_set_buffers(g_disp.disp, pixels, NULL, (uint32_t)bytes, LV_DISPLAY_RENDER_MODE_DIRECT);
    Image img;
    memset(&img, 0, sizeof(img));
    img.data = upload;
    img.width = sw;
    img.height = sh;
    img.mipmaps = 1;
    img.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
    Texture2D nt = LoadTextureFromImage(img);
    if (nt.id != 0) {
        if (g_win_tex.id != 0) UnloadTexture(g_win_tex);
        g_win_tex = nt;
    }
    free(old_pixels);
    free(old_upload);
    for (int i = 0; i < XT_NUI_BG_MAX; i++) {
        XT_NUI_BgRec* rec = &g_bg_recs[i];
        if (!rec->owner) continue;
        if (rec->grad_active) {
            xt_nui_bg_grad_geometry(&rec->grad, sw, sh, rec->grad_angle);
            lv_obj_set_style_bg_grad(rec->owner, &rec->grad, 0);
            lv_obj_invalidate(rec->owner);
        }
        if (rec->img_obj) {
            lv_obj_set_size(rec->img_obj, sw, sh);
            lv_obj_invalidate(rec->img_obj);
        }
    }
    lv_obj_t* scr = lv_display_get_screen_active(g_disp.disp);
    if (scr) lv_obj_invalidate(scr);
    lv_refr_now(g_disp.disp);
    g_disp.dirty = 1;
}

// 推一帧():推进 LVGL 定时器并画一帧、交换缓冲、泵输入事件
void xt_nui_window_frame(void) {
    if (!g_win_active) {
        xt_nui_fail("窗口尚未创建。", "请先调用 NUI.创建窗口 或 NUI.加载界面(路径, {\"窗口\": 真})。");
    }
    xt_nui_window_sync_size();
    xt_nui_sync_ime();
    lv_timer_handler();
    BeginDrawing();
    ClearBackground(BLACK);
    if (g_disp.dirty) {
        xt_nui_frame_to_rgba(g_disp.pixels, g_win_upload, (size_t)g_disp.w * (size_t)g_disp.h);
        UpdateTexture(g_win_tex, g_win_upload);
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
        if (k == KEY_F1 && g_win_help_enabled) { xt_nui_open_help(); continue; }
        if (k == KEY_ENTER && g_win_enter_focus) {
            lv_group_t* grp = xt_nui_active_group();
            if (grp) lv_group_focus_next(grp);
            continue;
        }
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

// 释放当前 LVGL 显示/帧缓冲(关闭窗口或切换窗口时调用);之后可重新创建显示/窗口
static void xt_nui_display_destroy_internal(void) {
    lv_display_t* disp = g_disp.disp;
    uint32_t* pixels = g_disp.pixels;
    memset(&g_disp, 0, sizeof(g_disp));
    if (disp) lv_display_delete(disp);
    if (pixels) free(pixels);
}

// 销毁离屏显示(切换窗口时清理旧窗口/离屏实例);真实窗口由 xt_nui_window_close 处理
void xt_nui_display_destroy(void) {
    if (g_win_active) return;
    xt_nui_display_destroy_internal();
}

// 关闭窗口():卸载纹理、清理显示并关窗口(幂等)
void xt_nui_window_close(void) {
    if (!g_win_active) return;
    g_win_active = 0;
    g_win_close_requested = 0;
    g_key_head = 0;
    g_key_tail = 0;
    g_key_release_pending = 0;
    if (g_focus_textarea) {
        xt_nui_ime_clear_visuals(g_focus_textarea, 1, 0);
        g_focus_textarea = NULL;
    } else {
        xt_nui_ime_drop_placeholder();
    }
    g_ime_cursor_hidden = 0;
    g_ime_x = -1;
    g_ime_y = -1;
    XT_IME_Enable(XT_FROM_INT(0));
    g_rclick_handle = 0;
    g_r_down_prev = 0;
    if (g_win_tex.id != 0) {
        UnloadTexture(g_win_tex);
        g_win_tex.id = 0;
    }
    free(g_win_upload);
    g_win_upload = NULL;
    xt_nui_display_destroy_internal();
#ifdef _WIN32
    g_nui_ime_high_surrogate = 0;
    if (g_nui_subclassed && g_nui_prev_proc) {
        void* hwnd = GetWindowHandle();
        if (hwnd) SetWindowLongPtrW(hwnd, -4 /* GWLP_WNDPROC */, (intptr_t)g_nui_prev_proc);
    }
    g_nui_prev_proc = NULL;
    g_nui_subclassed = 0;
#endif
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

// 每个界面屏幕一个独立焦点组:保留在返回栈里的旧界面控件不能混进当前界面的 Tab 焦点链
#define XT_NUI_SCREEN_GRP_MAX 64
typedef struct {
    lv_obj_t* screen;
    lv_group_t* group;
} XT_NUI_ScreenGroup;
static XT_NUI_ScreenGroup g_screen_groups[XT_NUI_SCREEN_GRP_MAX];

static void xt_nui_screen_group_on_delete(lv_event_t* e) {
    XT_NUI_ScreenGroup* ent = (XT_NUI_ScreenGroup*)lv_event_get_user_data(e);
    lv_obj_t* o = (lv_obj_t*)lv_event_get_target(e);
    if (!ent || ent->screen != o) return;
    lv_group_t* g = ent->group;
    ent->screen = NULL;
    ent->group = NULL;
    if (g) lv_group_delete(g);
}

static lv_group_t* xt_nui_group_for_screen(lv_obj_t* scr, int create) {
    if (!scr) {
        lv_group_t* def = lv_group_get_default();
        if (!def && create) { def = lv_group_create(); if (def) lv_group_set_default(def); }
        return def;
    }
    for (int i = 0; i < XT_NUI_SCREEN_GRP_MAX; i++) {
        if (g_screen_groups[i].screen == scr && g_screen_groups[i].group) return g_screen_groups[i].group;
    }
    if (!create) return NULL;
    lv_group_t* g = NULL;
    lv_group_t* def = lv_group_get_default();
    if (def) {
        int mapped = 0;
        for (int i = 0; i < XT_NUI_SCREEN_GRP_MAX; i++) {
            if (g_screen_groups[i].screen && g_screen_groups[i].group == def) { mapped = 1; break; }
        }
        if (!mapped) g = def;
    }
    int slot = -1;
    for (int i = 0; i < XT_NUI_SCREEN_GRP_MAX; i++) {
        if (!g_screen_groups[i].screen) { slot = i; break; }
    }
    if (slot < 0) {
        if (g && g != def) lv_group_delete(g);
        xt_nui_fail("界面数量超过上限。", "同时保留的界面最多 64 个;请返回并关闭不用的界面。");
    }
    if (!g) g = lv_group_create();
    if (!g) xt_nui_fail("创建界面焦点组失败。", "内存不足。");
    g_screen_groups[slot].screen = scr;
    g_screen_groups[slot].group = g;
    lv_obj_add_event_cb(scr, xt_nui_screen_group_on_delete, LV_EVENT_DELETE, &g_screen_groups[slot]);
    if (!lv_group_get_default()) lv_group_set_default(g);
    return g;
}

// 当前界面屏幕的焦点组(离屏也可用焦点/键盘导航)
static lv_group_t* xt_nui_active_group(void) {
    lv_obj_t* scr = xt_nui_active_screen();
    lv_group_t* g = xt_nui_group_for_screen(scr, 1);
    if (g) lv_group_set_default(g);
    return g;
}
// 兼容旧调用点:默认组没有再建
static lv_group_t* xt_nui_default_group(void) {
    lv_group_t* g = lv_group_get_default();
    if (!g) {
        g = lv_group_create();
        lv_group_set_default(g);
    }
    return g;
}
// 把控件挂进所属界面的焦点组并允许点击获焦
static void xt_nui_focus_attach(lv_obj_t* o) {
    if (!o) return;
    lv_group_t* g = xt_nui_group_for_screen(lv_obj_get_screen(o), 1);
    if (!g) return;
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
    lv_group_t* g = xt_nui_active_group();
    if (!g) return XT_FROM_INT(0);
    lv_obj_t* f = lv_group_get_focused(g);
    return f ? xt_nui_register(f) : XT_FROM_INT(0);
}
// 下一焦点()/上一焦点():在活动界面的焦点组内切换焦点
void xt_nui_focus_next(void) {
    lv_group_t* g = xt_nui_active_group();
    if (g) lv_group_focus_next(g);
}
void xt_nui_focus_prev(void) {
    lv_group_t* g = xt_nui_active_group();
    if (g) lv_group_focus_prev(g);
}

// ============================================================
// 字体
// ============================================================
#define XT_NUI_FONT_MAX 64
// 字体槽位布局:高 58 位 = 代数,低 6 位 = 槽位号 + 1
#define XT_NUI_FONT_IDX_MASK 0x3FULL

typedef struct {
    lv_font_t*    font;
    void*         data_ref;   // XT_NUI_FontData* (同路径字体文件字节共享缓存)
    uint64_t      gen;
    uintptr_t*    users;        // 经 置字体 使用该字体的控件句柄(弱引用,失效句柄在遍历时剔除)
    uint32_t      user_count;
    uint32_t      user_cap;
} XT_NUI_Font;

static XT_NUI_Font g_fonts[XT_NUI_FONT_MAX];

// 同一字体文件按路径缓存字节(多个字号共用一份,系统字体可达 20MB,避免每个字号都重读+多占内存)
#define XT_NUI_FONT_DATA_MAX 16
typedef struct {
    char          path[1024];
    unsigned char* data;
    size_t        size;
    int           refs;
} XT_NUI_FontData;
static XT_NUI_FontData g_font_data[XT_NUI_FONT_DATA_MAX];

static XT_NUI_FontData* xt_nui_font_data_acquire(const char* path) {
    for (int i = 0; i < XT_NUI_FONT_DATA_MAX; i++) {
        if (g_font_data[i].refs > 0 && strcmp(g_font_data[i].path, path) == 0) {
            g_font_data[i].refs++;
            return &g_font_data[i];
        }
    }
    int slot = -1;
    for (int i = 0; i < XT_NUI_FONT_DATA_MAX; i++) {
        if (g_font_data[i].refs == 0) { slot = i; break; }
    }
    if (slot < 0) xt_nui_fail("NUI 字体数据缓存已满。", "同时存活的字体文件超过 16 个,请先销毁不用的字体。");
    size_t sz = 0;
    unsigned char* data = xt_read_file(path, &sz);
    if (!data) return NULL;
    XT_NUI_FontData* d = &g_font_data[slot];
    size_t n = strlen(path);
    if (n >= sizeof(d->path)) n = sizeof(d->path) - 1;
    memcpy(d->path, path, n);
    d->path[n] = 0;
    d->data = data;
    d->size = sz;
    d->refs = 1;
    return d;
}

static void xt_nui_font_data_release(XT_NUI_FontData* d) {
    if (!d) return;
    if (--d->refs <= 0) {
        free(d->data);
        d->data = NULL;
        d->size = 0;
        d->path[0] = 0;
        d->refs = 0;
    }
}

// 系统默认字体探测:Windows 优先微软雅黑(msyh.ttc)→黑体/宋体/等线等;macOS/Linux 走常见 CJK 路径
static int xt_nui_file_exists_u8(const char* path) {
    FILE* f = NULL;
#if defined(_WIN32)
    XT_WCHAR wpath[1024];
    int wn = MultiByteToWideChar(65001, 0, path, -1, wpath, 1024);
    if (wn <= 0) return 0;
    f = _wfopen(wpath, L"rb");
#else
    f = fopen(path, "rb");
#endif
    if (!f) return 0;
    fclose(f);
    return 1;
}

// 返回系统默认字体文件路径;找不到返回空字符串(调用方回退 LVGL 内置字体)
uintptr_t xt_nui_system_font_path(void) {
    char buf[1024];
#if defined(_WIN32)
    static const char* names[] = { "msyh.ttc", "msyh.ttf", "simhei.ttf", "simsun.ttc", "Deng.ttf", "msjh.ttc", "segoeui.ttf", NULL };
    const char* wd = getenv("WINDIR");
    if (!wd || !wd[0]) wd = "C:\\Windows";
    size_t wl = strlen(wd);
    while (wl > 0 && (wd[wl - 1] == '\\' || wd[wl - 1] == '/')) wl--;
    for (int i = 0; names[i]; i++) {
        snprintf(buf, sizeof(buf), "%.*s\\Fonts\\%s", (int)wl, wd, names[i]);
        if (xt_nui_file_exists_u8(buf)) return (uintptr_t)xt_string_new(buf);
    }
#elif defined(__APPLE__)
    static const char* names[] = {
        "/System/Library/Fonts/PingFang.ttc",
        "/System/Library/Fonts/STHeiti Medium.ttc",
        "/System/Library/Fonts/Supplemental/Songti.ttc",
        "/Library/Fonts/Arial Unicode.ttf",
        NULL
    };
    for (int i = 0; names[i]; i++) {
        if (xt_nui_file_exists_u8(names[i])) return (uintptr_t)xt_string_new(names[i]);
    }
#else
    static const char* names[] = {
        "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/truetype/wqy/wqy-zenhei.ttc",
        "/usr/share/fonts/truetype/wqy/wqy-microhei.ttc",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        NULL
    };
    for (int i = 0; names[i]; i++) {
        if (xt_nui_file_exists_u8(names[i])) return (uintptr_t)xt_string_new(names[i]);
    }
#endif
    (void)buf;
    return (uintptr_t)xt_string_new("");
}

// 加载字体(路径, 字号) → 字体句柄(0 = 失败)。TTF/OTF 文件,中文可用。
uintptr_t xt_nui_font_load(uintptr_t path, uintptr_t size_px) {
    xt_nui_need_init();
    const char* p = xt_cstr(path);
    int64_t sz = xt_num(size_px);
    if (!p[0]) xt_nui_fail("加载字体 的路径必须是字符串。", "传入 TTF/OTF 文件路径。");
    if (sz <= 0 || sz > 512) xt_nui_fail("加载字体 的字号必须是 1~512。", "字号单位是像素。");
    XT_NUI_FontData* fd = xt_nui_font_data_acquire(p);
    if (!fd) xt_nui_fail("加载字体 读不到字体文件。", "检查路径是否存在(支持中文路径)。");
    lv_font_t* font = lv_tiny_ttf_create_data(fd->data, fd->size, (int32_t)sz);
    if (!font) {
        xt_nui_font_data_release(fd);
        xt_nui_fail("加载字体 失败。", "文件不是有效的 TTF/OTF 字体。");
    }
    uint32_t idx = XT_NUI_FONT_MAX;
    for (uint32_t i = 0; i < XT_NUI_FONT_MAX; i++) {
        if (g_fonts[i].font == NULL) { idx = i; break; }
    }
    if (idx == XT_NUI_FONT_MAX) {
        lv_tiny_ttf_destroy(font);
        xt_nui_font_data_release(fd);
        xt_nui_fail("NUI 字体槽位已满。", "同时存活的字体超过 64 个,请先销毁不用的字体。");
    }
    g_fonts[idx].font = font;
    g_fonts[idx].data_ref = fd;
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
    XT_NUI_FontData* fd = (XT_NUI_FontData*)g_fonts[idx].data_ref;
    xt_nui_font_data_release(fd);
    free(g_fonts[idx].users);
    g_fonts[idx].font = NULL;
    g_fonts[idx].data_ref = NULL;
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

// 新建界面屏幕(不立即显示):同时创建该界面的独立焦点组并设为默认组,
// 后续在建组件阶段自动入组的控件会落入这个新组,不污染当前活动界面焦点组。
uintptr_t xt_nui_screen_create(void) {
    xt_nui_need_display();
    int slot = -1;
    for (int i = 0; i < XT_NUI_SCREEN_GRP_MAX; i++) {
        if (!g_screen_groups[i].screen) { slot = i; break; }
    }
    if (slot < 0) xt_nui_fail("界面数量超过上限。", "同时保留的界面最多 64 个;请返回并关闭不用的界面。");
    lv_obj_t* scr = lv_obj_create(NULL);
    if (!scr) return XT_FROM_INT(0);
    lv_group_t* g = lv_group_create();
    if (!g) {
        lv_obj_delete(scr);
        xt_nui_fail("创建界面失败。", "内存不足,无法创建界面焦点组。");
    }
    g_screen_groups[slot].screen = scr;
    g_screen_groups[slot].group = g;
    lv_obj_add_event_cb(scr, xt_nui_screen_group_on_delete, LV_EVENT_DELETE, &g_screen_groups[slot]);
    uintptr_t h = xt_nui_register(scr);
    lv_group_set_default(g);
    return h;
}

// 切换活动界面前的 IME 焦点处理:离开当前界面的编辑框清预编辑并关 IME;
// 回到旧界面时若其焦点组当前对象是编辑框则恢复 IME 定位。
static void xt_nui_ime_screen_switch(lv_obj_t* target_scr) {
    if (g_focus_textarea) {
        lv_obj_t* old_scr = lv_obj_get_screen(g_focus_textarea);
        if (old_scr != target_scr) {
            xt_nui_ime_clear_visuals(g_focus_textarea, 1, 1);
            g_focus_textarea = NULL;
            g_ime_x = -1;
            g_ime_y = -1;
#ifdef _WIN32
            g_nui_ime_high_surrogate = 0;
#endif
            XT_IME_Enable(XT_FROM_INT(0));
        }
    }
    lv_group_t* g = xt_nui_group_for_screen(target_scr, 1);
    if (g && !g_focus_textarea) {
        lv_obj_t* f = lv_group_get_focused(g);
        if (f && lv_obj_check_type(f, &lv_textarea_class)) xt_nui_ta_focus_apply_ex(f, 1);
    }
}

// 按动画名称切换活动界面:anim 支持 "无"/"none"/"" 与 "渐入"/"fade"/"fade_in";
// auto_del=真 时动画结束后删除旧屏幕(返回用),假时保留旧屏幕(进入压栈用)。
void xt_nui_screen_show(uintptr_t h, uintptr_t anim_name, uintptr_t duration_ms, uintptr_t auto_del) {
    xt_nui_need_display();
    lv_obj_t* scr = xt_nui_obj(h);
    if (lv_obj_get_screen(scr) != scr) {
        xt_nui_fail("切换界面 的目标不是屏幕。", "目标必须是窗体.根句柄 或 NUI.当前屏幕() 返回的屏幕句柄。");
    }
    const char* an = xt_cstr(anim_name);
    lv_screen_load_anim_t anim = LV_SCREEN_LOAD_ANIM_NONE;
    if (!an[0] || strcmp(an, "无") == 0 || strcmp(an, "none") == 0) {
        anim = LV_SCREEN_LOAD_ANIM_NONE;
    } else if (strcmp(an, "渐入") == 0 || strcmp(an, "fade") == 0 || strcmp(an, "fade_in") == 0 || strcmp(an, "fade-in") == 0) {
        anim = LV_SCREEN_LOAD_ANIM_FADE_IN;
    } else {
        xt_nui_fail("切换界面 动画名称无效。", "当前可用:无、渐入(也接受 none/fade)。");
    }
    int64_t dur = xt_num(duration_ms);
    if (dur < 0) xt_nui_fail("切换界面 动画时长无效。", "动画时长必须是非负毫秒数。");
    if (dur > 600000) dur = 600000;
    if (anim == LV_SCREEN_LOAD_ANIM_NONE || dur == 0) {
        anim = LV_SCREEN_LOAD_ANIM_NONE;
        dur = 0;
    }
    xt_nui_ime_screen_switch(scr);
    lv_group_t* g = xt_nui_group_for_screen(scr, 1);
    if (g) {
        lv_group_set_default(g);
        if (g_win_keypad) lv_indev_set_group(g_win_keypad, g);
    }
    lv_screen_load_anim(scr, anim, (uint32_t)dur, 0, xt_truth(auto_del) ? true : false);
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
// 置边框不透明度(控件, 值)
XT_NUI_STYLE_INT(border_opa, xt_nui_set_border_opa)
// 置圆角(控件, 半径)
XT_NUI_STYLE_INT(radius, xt_nui_set_radius)
// 置内边距(控件, 值):四边相同
XT_NUI_STYLE_INT(pad_all, xt_nui_set_pad_all)
// 置阴影宽/偏移/扩散/不透明度(控件, 值)
XT_NUI_STYLE_INT(shadow_width, xt_nui_set_shadow_width)
XT_NUI_STYLE_INT(shadow_offset_x, xt_nui_set_shadow_offset_x)
XT_NUI_STYLE_INT(shadow_offset_y, xt_nui_set_shadow_offset_y)
XT_NUI_STYLE_INT(shadow_spread, xt_nui_set_shadow_spread)
XT_NUI_STYLE_INT(shadow_opa, xt_nui_set_shadow_opa)
// 置阴影色(控件, 颜色)
XT_NUI_STYLE_COLOR(shadow_color, xt_nui_set_shadow_color)
// 置模糊(控件, 半径):图层模糊(控件自身绘制内容, 0=关闭);同步套用现有子控件(按钮标题/下拉框箭头等)
static void xt_nui_apply_blur_tree(lv_obj_t* o, int32_t v) {
    lv_obj_set_style_blur_radius(o, v, 0);
    uint32_t n = lv_obj_get_child_count(o);
    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t* ch = lv_obj_get_child(o, (int32_t)i);
        if (ch) xt_nui_apply_blur_tree(ch, v);
    }
}
void xt_nui_set_blur_radius(uintptr_t h, uintptr_t v) {
    xt_nui_apply_blur_tree(xt_nui_obj(h), (int32_t)xt_num(v));
}
// 置背景模糊(控件, 开关):true=模糊控件后方背景(配合半透明底色实现毛玻璃)
void xt_nui_set_blur_backdrop(uintptr_t h, uintptr_t on) {
    lv_obj_set_style_blur_backdrop(xt_nui_obj(h), xt_truth(on) ? true : false, 0);
}
// 关闭/开启横竖滚动条(隐藏方向同时禁用该方向滚动;隐藏后即使内容溢出也不绘制滚动条)
// 自绘标题栏背景:按上左/上右不同圆角绘制圆角矩形底(纯色),子元素(标题/按钮)绘制在其上
static lv_obj_t* xt_nui_tb_rect(lv_obj_t* parent, int32_t x, int32_t y, int32_t w, int32_t h, lv_color_t color, lv_opa_t opa) {
    if (w <= 0 || h <= 0) return NULL;
    lv_obj_t* o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, color, 0);
    lv_obj_set_style_bg_opa(o, opa, 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_OVERFLOW_VISIBLE);
    return o;
}

void xt_nui_titlebar_bg(uintptr_t h, uintptr_t w_, uintptr_t h_, uintptr_t color_, uintptr_t tl_, uintptr_t tr_) {
    lv_obj_t* bar = xt_nui_obj(h);
    if (!bar) return;
    int32_t w = (int32_t)xt_num(w_);
    int32_t hh = (int32_t)xt_num(h_);
    if (w <= 0 || hh <= 0) return;
    lv_color_t color = lv_color_hex((uint32_t)xt_num(color_) & 0xFFFFFFu);
    int32_t tl = (int32_t)xt_num(tl_);
    int32_t tr = (int32_t)xt_num(tr_);
    if (tl < 0) tl = 0;
    if (tr < 0) tr = 0;
    if (tl > hh) tl = hh;
    if (tr > hh) tr = hh;
    if (tl > w) tl = w;
    if (tr > w) tr = w;
    if (tl + tr > w) { if (tl > w / 2) tl = w / 2; tr = w - tl; if (tr < 0) tr = 0; }
    lv_obj_remove_style_all(bar);
    // remove_style_all 会一并清掉通过 set_style_width/height 设置的尺寸,需按标题栏尺寸重新钉死
    lv_obj_set_pos(bar, 0, 0);
    lv_obj_set_size(bar, w, hh);
    lv_obj_set_style_bg_opa(bar, LV_OPA_TRANSP, 0);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_OVERFLOW_VISIBLE);
    // 中间矩形 + 左右下矩形 + 两个上角四分之一圆(父容器裁剪)
    xt_nui_tb_rect(bar, tl, 0, w - tl - tr, hh, color, LV_OPA_COVER);
    if (tl > 0) {
        xt_nui_tb_rect(bar, 0, tl, tl, hh - tl, color, LV_OPA_COVER);
        lv_obj_t* c = xt_nui_tb_rect(bar, 0, 0, tl, tl, color, LV_OPA_TRANSP);
        lv_obj_t* circ = xt_nui_tb_rect(c, 0, 0, tl * 2, tl * 2, color, LV_OPA_COVER);
        if (circ) lv_obj_set_style_radius(circ, LV_RADIUS_CIRCLE, 0);
    }
    if (tr > 0) {
        xt_nui_tb_rect(bar, w - tr, tr, tr, hh - tr, color, LV_OPA_COVER);
        lv_obj_t* c = xt_nui_tb_rect(bar, w - tr, 0, tr, tr, color, LV_OPA_TRANSP);
        lv_obj_t* circ = xt_nui_tb_rect(c, -tr, 0, tr * 2, tr * 2, color, LV_OPA_COVER);
        if (circ) lv_obj_set_style_radius(circ, LV_RADIUS_CIRCLE, 0);
    }
}

void xt_nui_set_scrollbar_hidden(uintptr_t h, uintptr_t hide_h, uintptr_t hide_v) {
    lv_obj_t* o = xt_nui_obj(h);
    int hh = xt_truth(hide_h) ? 1 : 0;
    int hv = xt_truth(hide_v) ? 1 : 0;
    lv_dir_t dir = LV_DIR_ALL;
    if (hh) dir &= ~LV_DIR_HOR;
    if (hv) dir &= ~LV_DIR_VER;
    lv_obj_set_scroll_dir(o, dir);
    lv_obj_set_scrollbar_mode(o, (hh && hv) ? LV_SCROLLBAR_MODE_OFF : LV_SCROLLBAR_MODE_AUTO);
    lv_obj_invalidate(o);
}
// 置渐变底色(控件, 颜色)
XT_NUI_STYLE_COLOR(bg_grad_color, xt_nui_set_bg_grad_color)

// 置渐变方向(控件, 方向名):"水平"/"垂直";并拉满 0..255 渐变区间
void xt_nui_set_bg_grad_dir(uintptr_t h, uintptr_t name) {
    lv_obj_t* o = xt_nui_obj(h);
    const char* dir = xt_cstr(name);
    if (strcmp(dir, "水平") == 0) lv_obj_set_style_bg_grad_dir(o, LV_GRAD_DIR_HOR, 0);
    else if (strcmp(dir, "垂直") == 0) lv_obj_set_style_bg_grad_dir(o, LV_GRAD_DIR_VER, 0);
    else xt_nui_fail("置渐变方向 的方向无效。", "可用:水平/垂直。");
    lv_obj_set_style_bg_main_stop(o, 0, 0);
    lv_obj_set_style_bg_grad_stop(o, 255, 0);
}

// 置边框边(控件, 边名):"全部"/"上"/"下"/"左"/"右"/"上+下"/"左+右"
void xt_nui_set_border_side(uintptr_t h, uintptr_t name) {
    lv_obj_t* o = xt_nui_obj(h);
    const char* s = xt_cstr(name);
    if (strcmp(s, "全部") == 0) {
        lv_obj_set_style_border_side(o, LV_BORDER_SIDE_FULL, 0);
        return;
    }
    char buf[64];
    strncpy(buf, s, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = 0;
    uint32_t mask = LV_BORDER_SIDE_NONE;
    for (char* tok = strtok(buf, "+"); tok; tok = strtok(NULL, "+")) {
        if (strcmp(tok, "上") == 0) mask |= LV_BORDER_SIDE_TOP;
        else if (strcmp(tok, "下") == 0) mask |= LV_BORDER_SIDE_BOTTOM;
        else if (strcmp(tok, "左") == 0) mask |= LV_BORDER_SIDE_LEFT;
        else if (strcmp(tok, "右") == 0) mask |= LV_BORDER_SIDE_RIGHT;
        else xt_nui_fail("置边框边 的边名无效。", "可用:全部/上/下/左/右/上+下/左+右。");
    }
    lv_obj_set_style_border_side(o, (lv_border_side_t)mask, 0);
}

// 置旋转(控件, 角度):角度单位度,内部转 LVGL 的 0.1 度单位
void xt_nui_set_rotation(uintptr_t h, uintptr_t deg) {
    lv_obj_set_style_transform_rotation(xt_nui_obj(h), (int32_t)xt_num(deg) * 10, 0);
}

// 置翻转(控件, 水平翻转, 垂直翻转):负缩放实现镜像
void xt_nui_set_flip(uintptr_t h, uintptr_t hflip, uintptr_t vflip) {
    lv_obj_t* o = xt_nui_obj(h);
    lv_obj_set_style_transform_scale_x(o, xt_truth(hflip) ? -256 : 256, 0);
    lv_obj_set_style_transform_scale_y(o, xt_truth(vflip) ? -256 : 256, 0);
}

// 置对齐(控件, 对齐名):"左"/"中"/"右" 相对父控件垂直居中/居中
void xt_nui_obj_align(uintptr_t h, uintptr_t name) {
    lv_obj_t* o = xt_nui_obj(h);
    const char* a = xt_cstr(name);
    if (strcmp(a, "左") == 0) lv_obj_align(o, LV_ALIGN_LEFT_MID, 0, 0);
    else if (strcmp(a, "中") == 0) lv_obj_align(o, LV_ALIGN_CENTER, 0, 0);
    else if (strcmp(a, "右") == 0) lv_obj_align(o, LV_ALIGN_RIGHT_MID, 0, 0);
    else xt_nui_fail("置对齐 的对齐名无效。", "可用:左/中/右。");
}

// 状态样式:按状态(pressed/hovered/focused/disabled)设置单个样式属性
static lv_style_selector_t xt_nui_state_sel(const char* s) {
    if (strcmp(s, "pressed") == 0 || strcmp(s, "按下") == 0) return LV_STATE_PRESSED;
    if (strcmp(s, "hovered") == 0 || strcmp(s, "悬浮") == 0) return LV_STATE_HOVERED;
    if (strcmp(s, "focused") == 0 || strcmp(s, "聚焦") == 0) return LV_STATE_FOCUSED;
    if (strcmp(s, "disabled") == 0 || strcmp(s, "禁用") == 0) return LV_STATE_DISABLED;
    xt_nui_fail("组件状态名无效。", "可用:pressed/hovered/focused/disabled。");
    return 0;
}

void xt_nui_set_state_style(uintptr_t h, uintptr_t state, uintptr_t prop, uintptr_t value) {
    lv_obj_t* o = xt_nui_obj(h);
    lv_style_selector_t sel = xt_nui_state_sel(xt_cstr(state));
    const char* p = xt_cstr(prop);
    int32_t n = (int32_t)xt_num(value);
    lv_color_t c = lv_color_hex((uint32_t)n & 0xFFFFFFu);
    if (strcmp(p, "底色") == 0) lv_obj_set_style_bg_color(o, c, sel);
    else if (strcmp(p, "字色") == 0) lv_obj_set_style_text_color(o, c, sel);
    else if (strcmp(p, "边框色") == 0) lv_obj_set_style_border_color(o, c, sel);
    else if (strcmp(p, "渐变底色") == 0) lv_obj_set_style_bg_grad_color(o, c, sel);
    else if (strcmp(p, "阴影色") == 0) lv_obj_set_style_shadow_color(o, c, sel);
    else if (strcmp(p, "底色不透明度") == 0) lv_obj_set_style_bg_opa(o, (lv_opa_t)(n & 0xFF), sel);
    else if (strcmp(p, "字色不透明度") == 0) lv_obj_set_style_text_opa(o, (lv_opa_t)(n & 0xFF), sel);
    else if (strcmp(p, "边框不透明度") == 0) lv_obj_set_style_border_opa(o, (lv_opa_t)(n & 0xFF), sel);
    else if (strcmp(p, "阴影不透明度") == 0) lv_obj_set_style_shadow_opa(o, (lv_opa_t)(n & 0xFF), sel);
    else if (strcmp(p, "边框宽") == 0) lv_obj_set_style_border_width(o, n, sel);
    else if (strcmp(p, "圆角") == 0) lv_obj_set_style_radius(o, n, sel);
    else if (strcmp(p, "内边距") == 0) lv_obj_set_style_pad_all(o, n, sel);
    else if (strcmp(p, "阴影宽") == 0) lv_obj_set_style_shadow_width(o, n, sel);
    else if (strcmp(p, "阴影X") == 0) lv_obj_set_style_shadow_offset_x(o, n, sel);
    else if (strcmp(p, "阴影Y") == 0) lv_obj_set_style_shadow_offset_y(o, n, sel);
    else if (strcmp(p, "阴影扩散") == 0) lv_obj_set_style_shadow_spread(o, n, sel);
    else if (strcmp(p, "模糊") == 0) lv_obj_set_style_blur_radius(o, n, sel);
    else if (strcmp(p, "玻璃") == 0) {
        lv_obj_set_style_blur_radius(o, n, sel);
        lv_obj_set_style_blur_backdrop(o, n > 0, sel);
    }
    else if (strcmp(p, "旋转") == 0) lv_obj_set_style_transform_rotation(o, n * 10, sel);
    else xt_nui_fail("状态样式不支持该属性。", "可用:底色/字色/边框色/边框宽/边框不透明度/圆角/底色不透明度/字色不透明度/内边距/渐变底色/阴影宽/阴影X/阴影Y/阴影扩散/阴影色/阴影不透明度/模糊/玻璃/旋转。");
}

// 状态过渡动画:时长(毫秒)+缓动名(linear/ease_in/ease_out/ease_in_out/overshoot)
static const lv_style_prop_t g_trans_props[] = {
    LV_STYLE_BG_COLOR, LV_STYLE_BG_OPA, LV_STYLE_BG_GRAD_COLOR,
    LV_STYLE_TEXT_COLOR, LV_STYLE_TEXT_OPA,
    LV_STYLE_BORDER_COLOR, LV_STYLE_BORDER_OPA, LV_STYLE_BORDER_WIDTH,
    LV_STYLE_RADIUS, LV_STYLE_PAD_TOP, LV_STYLE_PAD_BOTTOM, LV_STYLE_PAD_LEFT, LV_STYLE_PAD_RIGHT,
    LV_STYLE_SHADOW_WIDTH, LV_STYLE_SHADOW_OFFSET_X, LV_STYLE_SHADOW_OFFSET_Y,
    LV_STYLE_SHADOW_SPREAD, LV_STYLE_SHADOW_COLOR, LV_STYLE_SHADOW_OPA,
    LV_STYLE_BLUR_RADIUS,
    LV_STYLE_TRANSFORM_ROTATION,
    0
};
static lv_style_transition_dsc_t g_trans_pool[128];
static int g_trans_next = 0;

void xt_nui_set_transition(uintptr_t h, uintptr_t duration_ms, uintptr_t easing) {
    lv_obj_t* o = xt_nui_obj(h);
    int32_t ms = (int32_t)xt_num(duration_ms);
    if (ms < 0) xt_nui_fail("动画时长不能为负数。", "duration 单位毫秒。");
    if (ms > 10000) xt_nui_fail("动画时长过大。", "duration 最大 10000 毫秒。");
    if (ms == 0) {
        lv_obj_set_style_transition(o, NULL, 0);
        return;
    }
    const char* e = xt_cstr(easing);
    lv_anim_path_cb_t cb = lv_anim_path_linear;
    if (strcmp(e, "linear") == 0 || strcmp(e, "线性") == 0) cb = lv_anim_path_linear;
    else if (strcmp(e, "ease_in") == 0 || strcmp(e, "缓入") == 0) cb = lv_anim_path_ease_in;
    else if (strcmp(e, "ease_out") == 0 || strcmp(e, "缓出") == 0) cb = lv_anim_path_ease_out;
    else if (strcmp(e, "ease_in_out") == 0 || strcmp(e, "缓入缓出") == 0) cb = lv_anim_path_ease_in_out;
    else if (strcmp(e, "overshoot") == 0 || strcmp(e, "回弹") == 0) cb = lv_anim_path_overshoot;
    else xt_nui_fail("动画缓动名无效。", "可用:linear/ease_in/ease_out/ease_in_out/overshoot。");
    if (g_trans_next >= (int)(sizeof(g_trans_pool) / sizeof(g_trans_pool[0]))) {
        xt_nui_fail("状态动画描述符槽位已满。", "同一程序最多 128 个组件配置过渡动画。");
    }
    lv_style_transition_dsc_t* dsc = &g_trans_pool[g_trans_next++];
    lv_style_transition_dsc_init(dsc, g_trans_props, cb, (uint32_t)ms, 0, NULL);
    lv_obj_set_style_transition(o, dsc, 0);
}

// 置字体(控件, 字体)
void xt_nui_set_text_font(uintptr_t h, uintptr_t font_h) {
    lv_obj_t* obj = xt_nui_obj(h);
    lv_font_t* font = xt_nui_font(font_h);
    lv_obj_set_style_text_font(obj, font, 0);
    xt_nui_font_add_user(font_h, h);
    // 按钮文本在子 label 上;主题 label 样式会挡住继承,必须显式设置并登记为字体用户。
    if (lv_obj_has_class(obj, &lv_button_class)) {
        uint32_t cnt = lv_obj_get_child_count(obj);
        for (uint32_t i = 0; i < cnt; i++) {
            lv_obj_t* ch = lv_obj_get_child(obj, (int32_t)i);
            if (ch && lv_obj_has_class(ch, &lv_label_class)) {
                lv_obj_set_style_text_font(ch, font, 0);
                xt_nui_font_add_user(font_h, xt_nui_register(ch));
            }
        }
    }
    // 下拉框弹层挂在 screen 下(不继承 dropdown 的字体),需显式设置列表字体;
    // 箭头是 LV_SYMBOL_DOWN 图标字形,自定义 TTF 通常没有,LV_PART_INDICATOR 保留内置默认字型防变方块。
    if (lv_obj_has_class(obj, &lv_dropdown_class)) {
        lv_obj_set_style_text_font(obj, LV_FONT_DEFAULT, LV_PART_INDICATOR);
        lv_obj_t* list = lv_dropdown_get_list(obj);
        if (list) {
            lv_obj_set_style_text_font(list, font, 0);
            xt_nui_font_add_user(font_h, xt_nui_register(list));
        }
    }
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
    lv_obj_t* o = xt_nui_obj(h);
    const char* s = xt_cstr(text);
    if (g_focus_textarea == o && g_ime_prev[0]) {
        // 预编辑中占位文字保持隐藏,记录新值待组合结束后恢复
        xt_nui_ime_set_saved_placeholder(s);
        if (g_ime_placeholder_hidden) lv_textarea_set_placeholder_text(o, "");
        else lv_textarea_set_placeholder_text(o, s);
    } else {
        lv_textarea_set_placeholder_text(o, s);
    }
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
    lv_obj_add_event_cb(o, xt_nui_ta_focus_cb, LV_EVENT_DELETE, NULL);
    lv_obj_add_event_cb(o, xt_nui_ta_draw_comp_cb, LV_EVENT_DRAW_POST, NULL);
    // 构造函数入默认组时可能已经触发过 FOCUSED(那时回调还没挂上):补做一次获焦处理
    lv_group_t* g = lv_obj_get_group(o);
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
