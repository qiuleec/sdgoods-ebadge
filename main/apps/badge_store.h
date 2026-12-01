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
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

/* badge_store —— 「电子吧唧」的媒体仓库。
 *
 * 图片/GIF 存在 appdata 分区里本 app 的私有目录（/appdata/<app_id>/badge），
 * 手机通过热点上传的文件就落在这里；轮播间隔存 NVS。
 *
 * ⚠️ appdata 可能不存在（单应用精简分区表）—— 此时 badge_store_init() 返回
 *    ESP_ERR_NOT_FOUND，界面应显示「本固件没有存储分区」，而不是崩。 */

#define BADGE_MAX_FILES   32
#define BADGE_NAME_MAX    65
#define BADGE_PATH_MAX    164
#define BADGE_MAX_BYTES   (4u * 1024u * 1024u)   /* 单个文件上限 4 MB（appdata 共 16 MB） */

esp_err_t badge_store_init(void);
bool      badge_store_ready(void);

typedef struct {
    char name[BADGE_NAME_MAX];
    bool gif;
    bool anim;
    bool bad;
} badge_file_t;

/* Scan into caller-owned storage. Only the UI updates its playback list. */
int badge_store_scan(badge_file_t files[BADGE_MAX_FILES]);
int badge_store_rescan(void);
int badge_store_count(void);
bool badge_store_file_path(const char *name, char path[BADGE_PATH_MAX]);

/* 第 idx 个文件的 LVGL 路径（"S:/appdata/.../badge/x.png"）与裸文件名。 */
const char *badge_store_path(int idx);
/* 裸文件系统路径 "/appdata/<app_id>/badge/<file>"（给 fopen 用；上面那个是给 LVGL 的 "S:/..."）。 */
const char *badge_store_fs_path(int idx);
const char *badge_store_name(int idx);
bool        badge_store_is_gif(int idx);
/* .banim：上传时把 GIF 预渲染成 360x360 RGB565 连续帧，播放零解码（见 badge_anim.h）。 */
bool        badge_store_is_anim(int idx);
/* .bin 头/长度自校验没通过（历史截断文件）：轮播跳过它，网页上标红提示可删。 */
bool        badge_store_is_bad(int idx);
/* 可用（非 bad）张数，以及从 from 开始找到的下一个非 bad 下标（找不到返回 -1）。 */
int         badge_store_good_count(void);
int         badge_store_next_good(int from);

/* 写入一个文件（name 只允许 [A-Za-z0-9._-]）。已存在则覆盖。 */
esp_err_t badge_store_save(const char *name, const uint8_t *data, size_t len);

/* 删除一个文件。 */
esp_err_t badge_store_delete(const char *name);
esp_err_t badge_store_commit_animation(const char *source, const char *tmp, const char *final);

/* 追加写入用：打开 → 写 → 关闭。上传大文件时按块写，避免整块占内存。 */
typedef struct badge_writer badge_writer_t;
badge_writer_t *badge_store_writer_open(const char *name);
esp_err_t       badge_store_writer_write(badge_writer_t *w, const void *data, size_t len);
esp_err_t       badge_store_writer_close(badge_writer_t *w, bool keep);
size_t          badge_store_writer_size(const badge_writer_t *w);

/* 轮播间隔（秒）。0 = 不自动切换（只显示当前这张）。默认 5 秒。 */
int  badge_store_interval(void);
void badge_store_set_interval(int sec);

/* appdata 剩余空间（MB）。 */
int badge_store_free_mb(void);
