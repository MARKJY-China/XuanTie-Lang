#ifndef LV_CONF_H
#define LV_CONF_H
/* NUI 的 LVGL 配置 —— 对标 LVGL v9.6.0
 *
 * 这里只写与 LVGL 官方模板(lv_conf_template.h)默认值不同的项;
 * 未列出的选项由 lv_conf_internal.h 按模板默认值补齐。
 * 改动本文件后必须重新运行 构建-lvgl.py,并同步重建 NUI桥.o
 * (桥与库必须吃同一份配置,否则结构体布局可能不一致)。
 */

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* 桌面程序:内存与字符串直接用 C 标准库,不用 LVGL 内置的固定内存池 */
#define LV_USE_STDLIB_MALLOC LV_STDLIB_CLIB
#define LV_USE_STDLIB_STRING LV_STDLIB_CLIB
#define LV_USE_STDLIB_SPRINTF LV_STDLIB_CLIB

/* 单线程:LVGL 只在主线程的 NUI 主循环里跑,不起系统线程 */
#define LV_USE_OS LV_OS_NONE

/* 内置 TTF 解析器:运行期加载鸿蒙黑体等 TTF,支撑中文 */
#define LV_USE_TINY_TTF 1
#define LV_TINY_TTF_FILE_SUPPORT 0
#define LV_TINY_TTF_CACHE_GLYPH_CNT 256
#define LV_TINY_TTF_CACHE_KERNING_CNT 256

/* 离屏截图:设计器预览与无窗口测试用 */
#define LV_USE_SNAPSHOT 1

/* 内置 PNG 解码(无外部依赖) */
#define LV_USE_LODEPNG 1

/* 背景多色渐变支持最多 8 个色标(LVGL 默认 2) */
#define LV_GRADIENT_MAX_STOPS 8

/* 任意角度线性渐变(复数渐变路径):默认 0 时 LV_GRAD_DIR_LINEAR 会退化成横向渐变,
   角度与设计器预览不一致;开启后多色标 + 任意角度线性渐变按 start/end 向量正确绘制 */
#define LV_USE_DRAW_SW_COMPLEX_GRADIENTS 1

/* LVGL 刷新周期默认 33ms(约 30fps),窗口/动画明显卡顿;改为 15ms(~66fps) 配合 120Hz 主循环 */
#define LV_DEF_REFR_PERIOD 15

#endif /* LV_CONF_H */
