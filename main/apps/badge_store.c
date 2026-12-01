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

/*
 * badge_store.c —— 「电子吧唧」媒体仓库（appdata 上的一个目录 + 一个 NVS 间隔值）
 *
 * 目录布局：
 *     /appdata/<app_id>/badge/<时间戳>_<原名>.jpg|.png|.gif
 *
 * 为什么自己注册一个 LVGL 文件驱动（字母 S）：
 *   本工程 sdkconfig 里 LV_USE_FS_FATFS / STDIO 全是关的（平台层没用过文件型图片），
 *   打开它们要改 sdkconfig（会牵动平台既有配置）。而 lv_fs_drv_register() 是运行时
 *   注册，只要实现 open/read/seek/tell，就能让 lv_img_set_src(..., "S:/appdata/...") 与
 *   lv_gif_create + lv_gif_set_src(..., "S:/...") 直接读 FAT 上的文件 —— 一个字母就能解决，
 *   不动平台配置。
 */

#include "badge_store.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_app_desc.h"   /* esp_app_get_description：取本工程 project_name 当 app_id */
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "lvgl.h"
#include "nvs.h"

#include "badge_anim.h"          /* badge_anim_header_ok：.banim 自校验 */
#include "sdgoods_app_sdk.h"   /* sdgoods_appdata_begin */

static const char *TAG = "badge_store";

#define NVS_NS       "badge"
#define NVS_KEY_SEC  "interval"
#define NVS_KEY_SEQ  "seq"       /* 单调递增的上传序号（跨重启） */
#define SUBDIR       "badge"
#define FS_LETTER    (char)0x53   /* 0x53 = S：LVGL 侧路径 S:/appdata/<app>/badge/x.png */

/* ⚠️ app_id 必须**动态取 esp_app_desc.project_name**，不要写死。
 * 平台按 app_id（= project_name）做 appdata 隔离、卸载清理与孤儿回收；
 * 这里若写死一个常量（本工程曾写成 "badge"），数据会落到 /appdata/badge，
 * 而启动器眼里的 app_id 是 "EBADGE" ⇒ 卸载时清不掉、开机孤儿清理也认不出来。 */
static const char *my_app_id(void)
{
    const esp_app_desc_t *d = esp_app_get_description();
    return (d && d->project_name[0]) ? d->project_name : "EBADGE";
}

static char     s_dir[96];        /* /appdata/<app_id>/badge ，无尾斜杠 */
static char     s_appdir[80];     /* /appdata/<app_id> */
static bool     s_ready;
static int      s_interval = 5;
static uint32_t s_seq;              /* 下一个文件序号，从 NVS 恢复 */

static badge_file_t s_files[BADGE_MAX_FILES];
static int          s_count;
static StaticSemaphore_t s_mutation_mutex;
static SemaphoreHandle_t s_mutation_lock;

/* ===========================================================================
 * LVGL 文件驱动（字母 S）
 * ========================================================================= */

typedef struct {
    FILE *fp;
} lv_file_ctx_t;

static bool fs_ready_cb(lv_fs_drv_t *drv)
{
    (void)drv;
    return s_ready;
}

static void *fs_open_cb(lv_fs_drv_t *drv, const char *path, lv_fs_mode_t mode)
{
    (void)drv;
    if (mode != LV_FS_MODE_RD) {
        return NULL;                       /* 只读：写入走 badge_store_writer_* */
    }
    const char *p = path;
    if (p[0] && p[1] == 0x3A) {            /* 跳过 "S:" */
        p += 2;
    }
    FILE *fp = fopen(p, "rb");
    if (!fp) {
        return NULL;
    }
    lv_file_ctx_t *ctx = malloc(sizeof(*ctx));
    if (!ctx) {
        fclose(fp);
        return NULL;
    }
    ctx->fp = fp;
    return ctx;
}

static lv_fs_res_t fs_close_cb(lv_fs_drv_t *drv, void *file_p)
{
    (void)drv;
    lv_file_ctx_t *ctx = file_p;
    if (ctx) {
        if (ctx->fp) {
            fclose(ctx->fp);
        }
        free(ctx);
    }
    return LV_FS_RES_OK;
}

static lv_fs_res_t fs_read_cb(lv_fs_drv_t *drv, void *file_p, void *buf, uint32_t btr, uint32_t *br)
{
    (void)drv;
    lv_file_ctx_t *ctx = file_p;
    if (!ctx || !ctx->fp) {
        return LV_FS_RES_FS_ERR;
    }
    const size_t n = fread(buf, 1, btr, ctx->fp);
    if (br) {
        *br = (uint32_t)n;
    }
    return LV_FS_RES_OK;
}

static lv_fs_res_t fs_seek_cb(lv_fs_drv_t *drv, void *file_p, uint32_t pos, lv_fs_whence_t whence)
{
    (void)drv;
    lv_file_ctx_t *ctx = file_p;
    if (!ctx || !ctx->fp) {
        return LV_FS_RES_FS_ERR;
    }
    int w = SEEK_SET;
    if (whence == LV_FS_SEEK_CUR) {
        w = SEEK_CUR;
    } else if (whence == LV_FS_SEEK_END) {
        w = SEEK_END;
    }
    return fseek(ctx->fp, (long)pos, w) == 0 ? LV_FS_RES_OK : LV_FS_RES_FS_ERR;
}

static lv_fs_res_t fs_tell_cb(lv_fs_drv_t *drv, void *file_p, uint32_t *pos_p)
{
    (void)drv;
    lv_file_ctx_t *ctx = file_p;
    if (!ctx || !ctx->fp) {
        return LV_FS_RES_FS_ERR;
    }
    const long p = ftell(ctx->fp);
    if (p < 0) {
        return LV_FS_RES_FS_ERR;
    }
    if (pos_p) {
        *pos_p = (uint32_t)p;
    }
    return LV_FS_RES_OK;
}

static void fs_drv_register_once(void)
{
    static lv_fs_drv_t drv;
    static bool inited;
    if (inited) {
        return;
    }
    inited = true;
    lv_fs_drv_init(&drv);
    drv.letter = FS_LETTER;
    drv.ready_cb = fs_ready_cb;
    drv.open_cb = fs_open_cb;
    drv.close_cb = fs_close_cb;
    drv.read_cb = fs_read_cb;
    drv.seek_cb = fs_seek_cb;
    drv.tell_cb = fs_tell_cb;
    /* ★ 必须开缓存：GIF 解码器（gifdec）是**逐字节** lv_fs_read 的，而 FATFS 一次
     * 读一个字节要过一次 VFS + 文件系统层，实测把 240x240 GIF 拖到 80ms/帧以上，
     * 屏幕每隔一帧就卡 80ms（日志 lvgl jank gap=80ms），连截屏都被饿死。
     * 512 字节缓存只花 512B 内部 RAM，但把逐字节读变成按块读。 */
    drv.cache_size = 512;
    lv_fs_drv_register(&drv);
}

/* ===========================================================================
 * 文件名规整：只收 [A-Za-z0-9._-]，防止路径穿越 / 非法字符进 FAT
 * ========================================================================= */

static bool safe_name_char(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
}

static bool has_ext(const char *name, const char *ext)
{
    const size_t n = strlen(name);
    const size_t e = strlen(ext);
    if (n < e) {
        return false;
    }
    for (size_t i = 0; i < e; i++) {
        char a = name[n - e + i];
        if (a >= 0x41 && a <= 0x5A) {
            a = (char)(a - 0x41 + 0x61);
        }
        if (a != ext[i]) {
            return false;
        }
    }
    return true;
}

/* 校验 .bin（LVGL 原生位图）的 4 字节自描述头与真实字节数是否对得上。
 *
 * 真机踩过白屏：设备上三个 .bin 头里都写着 360x360，实际只有 4096 字节
 * （= 上传分块大小），LVGL 读不满像素就画一块白底 "No data" —— 用户看到的是
 * 「整个应用坏了」。所以：写盘后必须回读校验，不合格的直接删掉并报错；
 * 扫描目录时也标出来，轮播跳过它，别让它把屏幕占成白屏。
 *
 * 头格式（lv_img_header_t 的位域，小端 32 位）：
 *     cf 5 | always_zero 3 | reserved 2 | w 11 | h 11
 * cf 必须是 4 = LV_IMG_CF_TRUE_COLOR（3 是 RAW_CHROMA_KEYED，内置解码器不认）。 */
static bool bin_header_ok(const char *fspath, size_t filesz, uint32_t *out_w, uint32_t *out_h)
{
    if (!fspath || filesz < 4u) {
        return false;
    }
    FILE *fp = fopen(fspath, "rb");
    if (!fp) {
        return false;
    }
    uint8_t hdr[4] = {0, 0, 0, 0};
    const size_t got = fread(hdr, 1, sizeof(hdr), fp);
    fclose(fp);
    if (got != sizeof(hdr)) {
        return false;
    }
    const uint32_t v = (uint32_t)hdr[0] | ((uint32_t)hdr[1] << 8) |
                       ((uint32_t)hdr[2] << 16) | ((uint32_t)hdr[3] << 24);
    const uint32_t cf = v & 0x1Fu;
    const uint32_t w  = (v >> 10) & 0x7FFu;
    const uint32_t h  = (v >> 21) & 0x7FFu;
    if (out_w) {
        *out_w = w;
    }
    if (out_h) {
        *out_h = h;
    }
    if (cf != 4u || w == 0 || h == 0) {
        return false;
    }
    const size_t need = 4u + (size_t)w * (size_t)h * sizeof(lv_color_t);
    return filesz >= need;
}

static bool is_supported(const char *name)
{
    /* 支持三种：
     *   .gif → LVGL 动画解码器（CONFIG_LV_USE_GIF）
     *   .png → LVGL PNG 解码器（CONFIG_LV_USE_PNG），保留给老页面/第三方脚本
     *   .bin → **LVGL 原生位图**（4 字节 lv_img_header_t + 原始像素），显示时零解码。
     *          正常上传都走这个：网页在手机上就把图缩到 360px 内并转好，
     *          设备端 lv_img_set_src 直接按行读文件 —— 翻页从 1.2 秒降到 ~1ms。
     * .jpg/.jpeg 仍然不收：CONFIG_LV_USE_SJPG 未开且 lv_sjpg 只认 .sjpg 分片格式，
     * 曾经收过，用户传 .jpeg 后界面全黑（对象在、解不出像素）。 */
    return has_ext(name, ".bin") || has_ext(name, ".png") ||
           has_ext(name, ".gif") || has_ext(name, BADGE_ANIM_EXT);
}

bool badge_store_file_path(const char *name, char path[BADGE_PATH_MAX])
{
    if (!s_ready || !name || name[0] == '.' || strlen(name) >= BADGE_NAME_MAX ||
        !is_supported(name)) {
        return false;
    }
    for (const char *p = name; *p; p++) {
        if (!safe_name_char((unsigned char)*p)) {
            return false;
        }
    }
    snprintf(path, BADGE_PATH_MAX, "%s/%s", s_dir, name);
    return true;
}

/* ===========================================================================
 * 目录扫描
 * ========================================================================= */

int badge_store_scan(badge_file_t files[BADGE_MAX_FILES])
{
    if (!s_ready) {
        return 0;
    }
    xSemaphoreTake(s_mutation_lock, portMAX_DELAY);
    DIR *d = opendir(s_dir);
    if (!d) {
        xSemaphoreGive(s_mutation_lock);
        ESP_LOGW(TAG, "opendir(%s) failed", s_dir);
        return 0;
    }
    int count = 0;
    struct dirent *e;
    while (count < BADGE_MAX_FILES && (e = readdir(d)) != NULL) {
        char full[BADGE_PATH_MAX];
        if (!badge_store_file_path(e->d_name, full)) {
            continue;
        }
        struct stat st;
        if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) {
            continue;
        }
        badge_file_t *f = &files[count];
        strlcpy(f->name, e->d_name, sizeof(f->name));
        f->gif = has_ext(e->d_name, ".gif");
        f->anim = has_ext(e->d_name, BADGE_ANIM_EXT);
        /* .bin 必须自校验：真机上出现过「头写 360x360、实际只存了 4096 字节」的
         * 截断文件，LVGL 读不满像素就整屏白底 "No data"。坏文件留在目录里
         * （让用户在网页上能看到并删掉），但轮播要跳过它。 */
        f->bad = false;
        if (has_ext(e->d_name, ".bin")) {
            uint32_t bw = 0, bh = 0;
            if (!bin_header_ok(full, (size_t)st.st_size, &bw, &bh)) {
                f->bad = true;
                ESP_LOGW(TAG, "bad bin (truncated/bad header): %s (%u bytes)",
                         e->d_name, (unsigned)st.st_size);
            }
        } else if (f->anim) {
            uint16_t aw = 0, ah = 0, af = 0;
            if (!badge_anim_header_ok(full, (size_t)st.st_size, &aw, &ah, &af)) {
                f->bad = true;
                ESP_LOGW(TAG, "bad banim (truncated/bad header): %s (%u bytes)",
                         e->d_name, (unsigned)st.st_size);
            }
        }
        count++;
    }
    closedir(d);
    xSemaphoreGive(s_mutation_lock);

    /* 按文件名排序：上传时写 <时间戳>_<原名>，于是天然按上传顺序轮播 */
    for (int i = 0; i < count; i++) {
        for (int j = i + 1; j < count; j++) {
            if (strcmp(files[i].name, files[j].name) > 0) {
                badge_file_t t = files[i];
                files[i] = files[j];
                files[j] = t;
            }
        }
    }
    return count;
}

int badge_store_rescan(void)
{
    s_count = badge_store_scan(s_files);
    return s_count;
}

int badge_store_count(void)
{
    return s_count;
}

const char *badge_store_path(int idx)
{
    static char path[BADGE_PATH_MAX + 2];
    path[0] = FS_LETTER;
    path[1] = ':';
    return badge_store_file_path(badge_store_name(idx), path + 2) ? path : NULL;
}

const char *badge_store_fs_path(int idx)
{
    static char path[BADGE_PATH_MAX];
    return badge_store_file_path(badge_store_name(idx), path) ? path : NULL;
}

const char *badge_store_name(int idx)
{
    return (idx >= 0 && idx < s_count) ? s_files[idx].name : NULL;
}

bool badge_store_is_gif(int idx)
{
    return (idx >= 0 && idx < s_count) ? s_files[idx].gif : false;
}

bool badge_store_is_anim(int idx)
{
    return (idx >= 0 && idx < s_count) ? s_files[idx].anim : false;
}

bool badge_store_is_bad(int idx)
{
    return (idx >= 0 && idx < s_count) ? s_files[idx].bad : false;
}

int badge_store_good_count(void)
{
    int n = 0;
    for (int i = 0; i < s_count; i++) {
        if (!s_files[i].bad) {
            n++;
        }
    }
    return n;
}

int badge_store_next_good(int from)
{
    if (s_count <= 0) {
        return -1;
    }
    int i = (from < 0) ? 0 : from;
    for (int k = 0; k < s_count; k++) {
        const int idx = (i + k) % s_count;
        if (!s_files[idx].bad) {
            return idx;
        }
    }
    return -1;
}

bool badge_store_ready(void)
{
    return s_ready;
}

int badge_store_free_mb(void)
{
    if (!s_ready) {
        return 0;
    }
    uint64_t total = 0, freeb = 0;
    if (esp_vfs_fat_info("/appdata", &total, &freeb) != ESP_OK) {
        return 0;
    }
    return (int)(freeb / (1024u * 1024u));
}

/* ===========================================================================
 * 写入
 * ========================================================================= */

/* 下一个文件序号：读 NVS、加一、立刻写回（掉电最多丢一个号，不影响顺序）。 */
static uint32_t badge_store_next_seq(void)
{
    const uint32_t v = s_seq;
    s_seq = v + 1;
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        (void)nvs_set_i32(h, NVS_KEY_SEQ, (int32_t)s_seq);
        (void)nvs_commit(h);
        nvs_close(h);
    }
    return v;
}

/* 把序号推到「目录里已有文件名前缀的最大值 + 1」之上。
 * 兼容早期用开机秒数命名的文件（34_/36_ 这种），否则新序号从 1 开始会排到它们前面。 */
static void badge_store_sync_seq(void)
{
    uint32_t max = 0;
    for (int i = 0; i < s_count; i++) {
        uint32_t v = 0;
        bool any = false;
        for (const char *q = s_files[i].name; *q >= (char)0x30 && *q <= (char)0x39; q++) {
            v = v * 10u + (uint32_t)(*q - (char)0x30);
            any = true;
        }
        if (any && v > max) {
            max = v;
        }
    }
    if (s_seq <= max) {
        s_seq = max + 1;
    }
}

struct badge_writer {
    FILE    *fp;
    char     final_path[BADGE_PATH_MAX];
    char     tmp_path[BADGE_PATH_MAX + sizeof(".part")];
    size_t   written;
    bool     ok;
};

badge_writer_t *badge_store_writer_open(const char *name)
{
    if (!s_ready || !name || !is_supported(name)) {
        return NULL;
    }
    const char *base = strrchr(name, '/');
    base = base ? base + 1 : name;
    const char *ext = strrchr(base, '.');
    if (!ext) {
        return NULL;
    }
    /* Reserve room on FAT for the sequence prefix and a converted .banim.part. */
    char stem[BADGE_NAME_MAX - sizeof("0000000000_") - sizeof(".banim.part") + 1];
    size_t stem_len = 0;
    for (const char *p = base; p < ext && stem_len + 1 < sizeof(stem); p++) {
        if (safe_name_char((unsigned char)*p) || *p == ' ') {
            stem[stem_len++] = *p == ' ' ? '_' : *p;
        }
    }
    stem[stem_len] = 0;

    badge_writer_t *w = calloc(1, sizeof(*w));
    if (!w) {
        return NULL;
    }
    /* 文件名前缀 = **跨重启单调递增的序号**，补零到 10 位。
     *
     * 曾经用过 esp_timer_get_time()/1e6（开机秒数），踩了两次坑：
     *   ① 不补零时 "100_x" 字典序排在 "27_x" 前面 —— 开机 100 秒后新图跑到第一张；
     *   ② 补零也没用 —— 秒数**每次重启归零**，重启后传的图（18_）排在上次开机传的
     *      （36_）之前，新图永远排在旧图后面（真机实测：刚传的 GIF 显示成 3/3 而不是 4/4）。
     * 所以序号必须存 NVS，且开新文件时就地把 s_seq 往前推。 */
    const uint32_t seq = badge_store_next_seq();
    char stored_name[BADGE_NAME_MAX];
    snprintf(stored_name, sizeof(stored_name), "%010lu_%s%.6s", (unsigned long)seq,
             stem_len ? stem : "image", ext);
    if (!badge_store_file_path(stored_name, w->final_path)) {
        free(w);
        return NULL;
    }
    snprintf(w->tmp_path, sizeof(w->tmp_path), "%s.part", w->final_path);

    w->fp = fopen(w->tmp_path, "wb");
    if (!w->fp) {
        ESP_LOGE(TAG, "fopen(%s) failed", w->tmp_path);
        free(w);
        return NULL;
    }
    w->ok = true;
    return w;
}

esp_err_t badge_store_writer_write(badge_writer_t *w, const void *data, size_t len)
{
    if (!w || !w->fp || !w->ok) {
        return ESP_ERR_INVALID_STATE;
    }
    if (w->written + len > BADGE_MAX_BYTES) {
        ESP_LOGE(TAG, "file too large: > %u bytes", (unsigned)BADGE_MAX_BYTES);
        w->ok = false;
        return ESP_ERR_INVALID_SIZE;
    }
    if (fwrite(data, 1, len, w->fp) != len) {
        w->ok = false;
        return ESP_FAIL;
    }
    w->written += len;
    return ESP_OK;
}

size_t badge_store_writer_size(const badge_writer_t *w)
{
    return w ? w->written : 0;
}

esp_err_t badge_store_writer_close(badge_writer_t *w, bool keep)
{
    if (!w) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = ESP_OK;
    if (w->fp) {
        if (fflush(w->fp) != 0) {
            w->ok = false;
        }
        if (fclose(w->fp) != 0) {
            w->ok = false;
        }
        w->fp = NULL;
    }
    if (!keep || !w->ok || w->written == 0) {
        remove(w->tmp_path);
        if (keep) {
            err = ESP_FAIL;
        }
    } else {
        /* ★ .bin 一定要在「临时文件已经落盘」之后自校验再改名。
         * 真机踩过：文件头写着 360x360，实际只写进 4096 字节，改名成功、日志还打
         * "saved"，然后屏幕上是一整块白底 "No data" —— 用户只会说「应用坏了」。
         * 这里宁可判失败（删临时文件、回 500），也不要留一个坏文件在目录里。 */
        if (has_ext(w->final_path, ".bin")) {
            uint32_t bw = 0, bh = 0;
            if (!bin_header_ok(w->tmp_path, w->written, &bw, &bh)) {
                ESP_LOGE(TAG, "reject bad bin: %s (%u bytes, header %ux%u)",
                         w->final_path, (unsigned)w->written, (unsigned)bw, (unsigned)bh);
                remove(w->tmp_path);
                free(w);
                return ESP_ERR_INVALID_SIZE;
            }
        }
        xSemaphoreTake(s_mutation_lock, portMAX_DELAY);
        const int renamed = rename(w->tmp_path, w->final_path);
        xSemaphoreGive(s_mutation_lock);
        if (renamed != 0) {
            remove(w->tmp_path);
            err = ESP_FAIL;
        } else {
            ESP_LOGI(TAG, "saved %s (%u bytes)", w->final_path, (unsigned)w->written);
        }
    }
    free(w);
    return err;
}

esp_err_t badge_store_save(const char *name, const uint8_t *data, size_t len)
{
    badge_writer_t *w = badge_store_writer_open(name);
    if (!w) {
        return ESP_FAIL;
    }
    const esp_err_t err = badge_store_writer_write(w, data, len);
    const esp_err_t cerr = badge_store_writer_close(w, err == ESP_OK);
    return (err != ESP_OK) ? err : cerr;
}

esp_err_t badge_store_delete(const char *name)
{
    char full[BADGE_PATH_MAX];
    if (!badge_store_file_path(name, full)) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_mutation_lock, portMAX_DELAY);
    int rc = unlink(full);
    if (rc != 0 && errno == ENOENT && has_ext(name, ".gif")) {
        /* The browser may still hold the name from before conversion completed. */
        char *ext = strrchr(full, '.');
        strcpy(ext, BADGE_ANIM_EXT);
        rc = unlink(full);
    }
    const int fs_error = rc == 0 ? 0 : errno;
    xSemaphoreGive(s_mutation_lock);
    if (!fs_error) {
        return ESP_OK;
    }
    if (fs_error == ENOENT) {
        return ESP_ERR_NOT_FOUND;
    }
    ESP_LOGW(TAG, "delete %s failed: errno=%d", full, fs_error);
    return fs_error == EACCES || fs_error == EBUSY ? ESP_ERR_TIMEOUT : ESP_FAIL;
}

esp_err_t badge_store_commit_animation(const char *source, const char *tmp, const char *final)
{
    xSemaphoreTake(s_mutation_lock, portMAX_DELAY);
    struct stat st;
    esp_err_t err = ESP_ERR_NOT_FOUND;
    if (stat(source, &st) == 0) {
        err = ESP_FAIL;
        if (rename(tmp, final) == 0) {
            if (unlink(source) == 0) {
                err = ESP_OK;
            } else {
                unlink(final);
            }
        }
    }
    xSemaphoreGive(s_mutation_lock);
    return err;
}

/* ===========================================================================
 * 轮播间隔
 * ========================================================================= */

int badge_store_interval(void)
{
    return s_interval;
}

void badge_store_set_interval(int sec)
{
    if (sec < 0) {
        sec = 0;
    }
    if (sec > 3600) {
        sec = 3600;
    }
    s_interval = sec;
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        (void)nvs_set_i32(h, NVS_KEY_SEC, sec);
        (void)nvs_commit(h);
        nvs_close(h);
    }
}

/* ===========================================================================
 * 初始化
 * ========================================================================= */

esp_err_t badge_store_init(void)
{
    if (s_ready) {
        return ESP_OK;
    }

    fs_drv_register_once();

    const esp_err_t err = sdgoods_appdata_begin(my_app_id(), s_appdir, sizeof(s_appdir));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "appdata unavailable (%s) - this firmware has no data partition",
                 esp_err_to_name(err));
        return err;
    }
    snprintf(s_dir, sizeof(s_dir), "%s/%s", s_appdir, SUBDIR);

    struct stat st;
    if (stat(s_dir, &st) != 0) {
        if (mkdir(s_dir, 0775) != 0) {
            ESP_LOGE(TAG, "mkdir(%s) failed", s_dir);
            return ESP_FAIL;
        }
    }
    s_mutation_lock = xSemaphoreCreateMutexStatic(&s_mutation_mutex);
    s_ready = true;

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        int32_t v = 0;
        if (nvs_get_i32(h, NVS_KEY_SEC, &v) == ESP_OK && v >= 0) {
            s_interval = (int)v;
        }
        nvs_close(h);
    }

    /* 序号从 NVS 单调恢复：重启不清零，否则新传的图会排到旧图前面去。 */
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        int32_t seq = 0;
        if (nvs_get_i32(h, NVS_KEY_SEQ, &seq) == ESP_OK && seq > 0) {
            s_seq = (uint32_t)seq;
        }
        nvs_close(h);
    }

    badge_store_rescan();
    badge_store_sync_seq();
    ESP_LOGI(TAG, "ready: dir=%s free=%dMB interval=%ds seq=%lu", s_dir, badge_store_free_mb(),
             s_interval, (unsigned long)s_seq);
    return ESP_OK;
}
