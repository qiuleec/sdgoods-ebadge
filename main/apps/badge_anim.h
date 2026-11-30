/*
 * 谷仓共创计划 · 谷仓 SDGOODS 开放平台基础工程
 * 应用层示例
 * https://github.com/SDGOODS/SDGOODS-ESP32S3
 *
 * Copyright (c) 2026 深圳希德创新网络有限公司 (SDGOODS)
 * SPDX-License-Identifier: Apache-2.0
 *
 * 本文件属于应用层，以 Apache-2.0 发布：可自由商用、可闭源分发，
 * 只需保留本声明并携带 NOTICE 文件。详见 LICENSING.md。
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

/* badge_anim —— 「动图」的预渲染播放（GIF 在设备上转成 .banim 再放）
 *
 * 为什么要有这个东西：
 *   LVGL 的 lv_gif 是**逐帧在线解码**的：每一帧都在 LVGL 线程里跑 LZW，真机实测
 *   540x569 的 GIF（20 帧）**每帧要 397ms**（日志 lvgl jank gap=400ms self=397ms），
 *   一帧占满整个 UI 线程 ⇒ 播放卡、顶部/底部手势失灵、轮播也停住；而且它按原始
 *   分辨率画，540 宽的图在 360 的圆屏上必然被裁。
 *
 * 做法（和静态图那条路一致）：
 *   上传后由后台任务把 GIF 的每一帧解码一次、等比缩放到 360x360 内（contain，黑边填充）、
 *   存成 RGB565 原始帧的 .banim 文件；播放时整份读进 PSRAM，只翻帧指针 ⇒ 零解码，
 *   每帧只剩一次整屏重绘（~15ms）。
 *
 * .banim 文件格式（小端）：
 *     offset 0  char magic[4]  = "BANM"
 *     offset 4  u8   version   = 1
 *     offset 5  u8   reserved  = 0
 *     offset 6  u16  width     = 360
 *     offset 8  u16  height    = 360
 *     offset 10 u16  delay_ms  （每帧间隔，20..500）
 *     offset 12 u16  frames    = 0 表示「由文件长度算出来」
 *     offset 14 起是帧数据：每帧 width*height*2 字节，RGB565（lv_color_t 内存布局）
 *   帧长固定 ⇒ 帧数可以由文件长度反推，转换时不必回头改头。 */

#define BADGE_ANIM_EXT        ".banim"
#define BADGE_ANIM_W          360
#define BADGE_ANIM_H          360
/* 圆屏几何半径：这块屏是直径 360 的圆形显示区，四角被圆边切掉。
 * 内容必须按「四角落在圆上」来贴合，否则图角会被切（见 badge_anim_fit_circle）。 */
#define BADGE_ANIM_RADIUS     180
/* 帧数上限：每帧 360*360*2 = 259200 B。
 * 15 帧 = 3.9MB，播放没问题，但**写盘时**要占 FAT 带宽：ESP32-S3 写 flash 会关掉
 * 指令 cache，实测 3.9MB 写入让 LVGL 线程停 3.85 秒（日志 jank gap=3859ms）。
 * 10 帧 = 2.6MB ⇒ 约 1.9 秒，用户刚点完上传、屏幕上正显示「正在转换」，可以接受。 */
#define BADGE_ANIM_MAX_FRAMES 10
#define BADGE_ANIM_MIN_MS     20
#define BADGE_ANIM_MAX_MS     500

typedef struct {
    char     magic[4];
    uint8_t  version;
    uint8_t  reserved;
    uint16_t width;
    uint16_t height;
    uint16_t delay_ms;
    uint16_t frames;      /* 0 = 由文件长度推导 */
} badge_anim_hdr_t;

#define BADGE_ANIM_HDR_SIZE  ((uint32_t)sizeof(badge_anim_hdr_t))   /* 14 */

/* 把一个 GIF 转成同目录下的 .banim（成功后删掉 .gif）。
 * gif_fs_path: 裸路径（fopen 用的 /appdata/... ）
 * gif_lv_path: LVGL 路径（S:/appdata/...），gifdec 走 LVGL 文件驱动
 * out_name:    输出文件名（含 .banim 后缀，只允许 [A-Za-z0-9._-]）
 * 返回 ESP_OK 表示转换成功。耗时为「帧数 x 每帧解码」，20 帧约 8 秒，必须放后台任务。 */
esp_err_t badge_anim_convert_gif(const char *gif_fs_path, const char *gif_lv_path, const char *out_name);

/* 校验 .banim 头 + 长度。给 badge_store 扫描时判断坏文件用。 */
bool badge_anim_header_ok(const char *fs_path, size_t filesz, uint16_t *w, uint16_t *h, uint16_t *frames);

/* 把「整幅都落在圆屏内」的等比尺寸算出来（四角正好落在圆上）。
 * 方形图最大 254x254；宽图/高图按同一公式收缩。 */
void badge_anim_fit_circle(int src_w, int src_h, int *out_w, int *out_h);

/* 后台队列：上传完一个 .gif 就交给它转（转换要几秒，绝不能占 UI 线程）。
 * 转成功会删掉原 .gif 并置 dirty；UI 轮询 badge_anim_take_dirty() 后重新扫目录。 */
bool badge_anim_queue_gif(const char *gif_fs_path, const char *gif_lv_path, const char *name);
bool badge_anim_busy(void);
bool badge_anim_take_dirty(void);

/* 播放器：整套载入 PSRAM，翻帧零解码。
 * open 之后每帧只做一次整屏重绘；close 释放。 */
typedef struct badge_anim badge_anim_t;

badge_anim_t *badge_anim_open(const char *fs_path);
void          badge_anim_close(badge_anim_t *a);
/* 缓存命中？以及后台预热（0.83 秒的读盘别放在 LVGL 线程里）。 */
bool          badge_anim_is_cached(const char *fs_path);
bool          badge_anim_preload(const char *fs_path);

/* 缓存没被显示时释放它（转换动图前腾 PSRAM）。返回 true = 已释放。 */
bool          badge_anim_cache_clear_if_idle(void);

/* 丢掉缓存里的那份（退出应用时调，别让 3.9MB 跨应用占着 PSRAM）。 */
void          badge_anim_cache_clear(void);

uint16_t      badge_anim_delay_ms(const badge_anim_t *a);
/* 取第 idx 帧的 lv_img_dsc_t（数据指针指向已载入的 PSRAM 缓冲，不拷贝） */
const void   *badge_anim_frame(badge_anim_t *a, int idx);
int           badge_anim_frames(const badge_anim_t *a);