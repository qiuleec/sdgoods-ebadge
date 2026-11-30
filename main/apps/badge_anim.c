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
 * badge_anim.c —— 动图的「上传时预渲染 + 播放时零解码」
 *
 * 真机实测（用户上传的 540x569 / 20 帧 GIF）：
 *   lvgl jank: gap=400ms self=397ms px=129600/1f
 * 也就是说 lv_gif 每帧在 LVGL 线程里花 397ms 做 LZW 解码 —— 一帧占满整个 UI 线程。
 * 后果是三个症状同时出现，用户一次报了三个：
 *   ① 540 宽的图按原始分辨率画在 360 的圆屏上 ⇒ 被裁得厉害；
 *   ② 每帧 400ms ⇒ 只有约 2fps，看着「很卡」；
 *   ③ UI 线程被解码占满 ⇒ 顶部下滑/底部上滑手势失灵、轮播也停住（滑动无法切换）。
 *
 * 所以设备和静态图一样，只做「把像素搬到屏幕」这件事：
 * 上传后由后台任务把 GIF 逐帧解一次，等比缩到 360x360（contain + 黑边），
 * 存成 .banim（连续 RGB565 原始帧）；播放时整份读进 PSRAM，只换帧指针。
 * 每帧开销从 397ms 降到一次整屏重绘（~15ms），且与图大小无关。
 *
 * 为什么不用 LVGL 的 lv_img_set_zoom 在屏幕上缩小 GIF：
 *   真机验证过 .bin 走 zoom（transform 分支）直接画不出来（全黑），GIF 同理；
 *   而且缩放不解决 397ms 的解码开销 —— 那条路治不了卡顿。
 */

#include "badge_anim.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lvgl.h"

#include "src/extra/libs/gif/gifdec.h"   /* gd_open_gif_file / gd_get_frame / gd_render_frame */

#include "badge_store.h"

static const char *TAG = "badge_anim";

/* 转换完成的信号（给 UI 用：UI 线程只会读这一个 bool，不与转换任务抢别的状态）。 */
static volatile bool s_dirty;

struct badge_anim {
    uint8_t       *buf;        /* frames * W * H * 2（PSRAM） */
    int            frames;
    uint16_t       delay_ms;
    lv_img_dsc_t  *dsc;        /* frames 个描述符，每帧一个（lv_img_set_src 用） */
    lv_img_header_t hdr;
    int            refs;       /* 打开计数：缓存条目被复用时不重复读盘 */
    char           path[160];  /* 来自哪个文件（缓存命中判据） */
};

/* 单条目缓存：整份 .banim 是 3.9 MB，从 FAT 读要 0.8 秒。
 * 轮播转回来、以及"后台预热"都靠它 —— 缓存里那一份由 preload 持有（refs 恒 ≥1），
 * UI 打开时只是 refs++，关掉 refs--，真正的读盘只发生一次。 */
static badge_anim_t *s_cache;
static SemaphoreHandle_t s_cache_mu;

static void cache_lock(void)
{
    if (!s_cache_mu) {
        s_cache_mu = xSemaphoreCreateMutex();
    }
    if (s_cache_mu) {
        (void)xSemaphoreTake(s_cache_mu, portMAX_DELAY);
    }
}

static void cache_unlock(void)
{
    if (s_cache_mu) {
        (void)xSemaphoreGive(s_cache_mu);
    }
}

/* ===========================================================================
 * GIF 结构解析：只是为了数出帧数与每帧延时（不解 LZW，几乎不耗时）
 * ========================================================================= */

#define GIF_MAX_SCAN 64

typedef struct {
    int count;
    uint16_t delay[GIF_MAX_SCAN];   /* 毫秒 */
} gif_meta_t;

static bool gif_scan(const char *fs_path, gif_meta_t *m)
{
    memset(m, 0, sizeof(*m));
    FILE *f = fopen(fs_path, "rb");
    if (!f) {
        return false;
    }
    uint8_t hdr[13];
    if (fread(hdr, 1, 13, f) != 13 || memcmp(hdr, "GIF", 3) != 0) {
        fclose(f);
        return false;
    }
    const bool gct = (hdr[10] & 0x80) != 0;
    if (gct) {
        fseek(f, 3L * (1L << ((hdr[10] & 0x07) + 1)), SEEK_CUR);
    }

    uint16_t cur_delay = 0;
    for (;;) {
        const int c = fgetc(f);
        if (c == EOF) {
            break;
        }
        if (c == 0x3B) {                      /* trailer */
            break;
        }
        if (c == 0x21) {                      /* extension */
            const int label = fgetc(f);
            if (label == 0xF9) {              /* graphic control：读延时 */
                uint8_t sz = 0;
                if (fread(&sz, 1, 1, f) != 1) {
                    break;
                }
                uint8_t blk[8] = {0};
                const size_t n = (sz <= sizeof(blk)) ? sz : sizeof(blk);
                if (fread(blk, 1, n, f) != n) {
                    break;
                }
                if (sz == 4) {
                    /* 单位 1/100 秒 */
                    cur_delay = (uint16_t)((blk[1] | (blk[2] << 8)) * 10u);
                }
                if (sz) {
                    fseek(f, (long)sz - (long)n, SEEK_CUR);
                }
            }
            /* 跳过所有数据子块（包括 F9 之后的块结束符） */
            for (;;) {
                const int sz = fgetc(f);
                if (sz <= 0) {
                    break;
                }
                fseek(f, sz, SEEK_CUR);
            }
            continue;
        }
        if (c == 0x2C) {                      /* image descriptor */
            uint8_t d[9];
            if (fread(d, 1, 9, f) != 9) {
                break;
            }
            if (m->count < GIF_MAX_SCAN) {
                m->delay[m->count] = cur_delay;
            }
            m->count++;
            cur_delay = 0;
            if (d[8] & 0x80) {                /* local color table */
                fseek(f, 3L * (1L << ((d[8] & 0x07) + 1)), SEEK_CUR);
            }
            fgetc(f);                         /* LZW min code size */
            for (;;) {                        /* image data sub-blocks */
                const int sz = fgetc(f);
                if (sz <= 0) {
                    break;
                }
                fseek(f, sz, SEEK_CUR);
            }
            continue;
        }
        /* 其它字节：丢掉，继续找下一个块 */
    }
    fclose(f);
    return m->count > 0;
}

/* ===========================================================================
 * GIF → .banim 转换
 * ========================================================================= */

/* 计算「整幅图都落在圆屏内」的等比缩放尺寸。
 *
 * 这块屏是直径 360 的**圆形**显示区（见 sdgoods_ui.h: 四角会被圆边切掉）。
 * 把图铺满 360x360 方形画布，四个角就在圆外，真机看到的就是「图被切得很厉害」。
 * 唯一能保证一点都不被切的贴合方式是让图的四个角落在圆上：
 *     (sw/2)^2 + (sh/2)^2 = R^2,   sw/sh = 源图宽高比 a
 * 解得  sh = 2R / sqrt(a^2 + 1),  sw = a * sh
 * 方形图因此最大只能到 254x254（2*180/sqrt(2)），宽图按同一公式收缩。
 * 返回内容区尺寸；画布仍是 360x360，四周留黑。 */
void badge_anim_fit_circle(int src_w, int src_h, int *out_w, int *out_h)
{
    if (src_w <= 0 || src_h <= 0) {
        *out_w = 0;
        *out_h = 0;
        return;
    }
    /* 用定点数避免依赖 libm 的 double（本文件不需要浮点）。 */
    const uint32_t a2 = ((uint32_t)src_w * (uint32_t)src_w) + ((uint32_t)src_h * (uint32_t)src_h);
    /* sh = 2R * src_h / sqrt(a2)  ... 等价于 sh = 2R*src_h/sqrt(w^2+h^2) */
    const uint32_t diameter = 2u * BADGE_ANIM_RADIUS;
    /* 手工开方够用：只需要 1 像素精度 */
    uint32_t root = 0;
    while ((root + 1u) * (root + 1u) <= a2) {
        root++;
    }
    if (root == 0) {
        *out_w = 0;
        *out_h = 0;
        return;
    }
    uint32_t w = (uint32_t)(((uint64_t)diameter * (uint32_t)src_w) / root);
    uint32_t h = (uint32_t)(((uint64_t)diameter * (uint32_t)src_h) / root);
    if (w < 1u) {
        w = 1u;
    }
    if (h < 1u) {
        h = 1u;
    }
    if (w > BADGE_ANIM_W) {
        w = BADGE_ANIM_W;
    }
    if (h > BADGE_ANIM_H) {
        h = BADGE_ANIM_H;
    }
    *out_w = (int)w;
    *out_h = (int)h;
}

esp_err_t badge_anim_convert_gif(const char *gif_fs_path, const char *gif_lv_path, const char *out_name)
{
    if (!gif_fs_path || !gif_lv_path || !out_name) {
        return ESP_ERR_INVALID_ARG;
    }

    gif_meta_t meta;
    if (!gif_scan(gif_fs_path, &meta)) {
        ESP_LOGE(TAG, "not a readable gif: %s", gif_fs_path);
        return ESP_ERR_INVALID_RESPONSE;
    }
    ESP_LOGI(TAG, "gif has %d frame(s), converting to %s", meta.count, out_name);

    gd_GIF *gif = gd_open_gif_file(gif_lv_path);
    if (!gif) {
        ESP_LOGE(TAG, "gifdec open failed: %s", gif_lv_path);
        return ESP_FAIL;
    }

    /* 帧数上限：每帧 360*360*2 = 259200 B。13 帧 ≈ 3.2 MB，留在单文件 4MB 上限内，
     * 也不会把 8MB PSRAM 吃掉。超过就等间隔抽帧（总时长仍按原速，动作略跳）。 */
    int stride = 1;
    if (meta.count > BADGE_ANIM_MAX_FRAMES) {
        stride = (meta.count + BADGE_ANIM_MAX_FRAMES - 1) / BADGE_ANIM_MAX_FRAMES;
        ESP_LOGW(TAG, "gif too long (%d frames): keep every %dth frame", meta.count, stride);
    }

    /* 帧尺寸直接按「贴合圆屏」的尺寸存，**不存 360x360 画布**。
     * 为什么：这块 flash 上写 FAT 实测只有 ~70 KB/s（写 259204 B 要 3.5 秒，
     * 日志 badge_store: saved ... (259204 bytes)），2.6 MB 的动图要 37 秒 ——
     * 用户传完一个 GIF 要盯着 CONVERTING 半分钟，这就是「传个 GIF 好卡」的真因。
     * 方形图贴合圆屏后是 254x254（129 KB/帧），直接省掉一半写入。
     * 播放侧只按头的 w/h 居中贴（lv_obj_center），不缩放，所以小画布照样居中对齐。 */
    int fit_w = 0;
    int fit_h = 0;
    badge_anim_fit_circle(gif->width, gif->height, &fit_w, &fit_h);
    if (fit_w < 1 || fit_h < 1) {
        fit_w = BADGE_ANIM_W;
        fit_h = BADGE_ANIM_H;
    }
    const size_t fb = (size_t)fit_w * (size_t)fit_h * 2u;
    const size_t src_bytes = (size_t)gif->width * gif->height * 2u;

    /* 只留一帧的工作缓冲（259 KB）+ gif 自己的画布。
     * 不做「先攒满再写」：20 帧攒起来就是 5 MB PSRAM，和播放期缓冲叠加会挤爆 8 MB；
     * 逐帧解码 → 缩放 → 直接追加到 .part 文件，内存占用与帧数无关。 */
    uint8_t *tmp = heap_caps_malloc(src_bytes, MALLOC_CAP_SPIRAM);
    uint8_t *out = heap_caps_malloc(fb, MALLOC_CAP_SPIRAM);
    if (!tmp || !out) {
        ESP_LOGE(TAG, "no memory: tmp=%p out=%p (need %u + %u)",
                 (void *)tmp, (void *)out, (unsigned)src_bytes, (unsigned)fb);
        free(tmp);
        free(out);
        gd_close_gif(gif);
        return ESP_ERR_NO_MEM;
    }

    const char *dir = badge_store_dir();
    if (!dir) {
        free(tmp);
        free(out);
        gd_close_gif(gif);
        return ESP_ERR_INVALID_STATE;
    }
    char final_path[160];
    char tmp_path[168];
    snprintf(final_path, sizeof(final_path), "%.140s/%s", dir, out_name);
    snprintf(tmp_path, sizeof(tmp_path), "%.164s.part", final_path);

    FILE *f = fopen(tmp_path, "wb");
    if (!f) {
        free(tmp);
        free(out);
        gd_close_gif(gif);
        ESP_LOGE(TAG, "fopen(%s) failed", tmp_path);
        return ESP_FAIL;
    }
    /* 头先占位：帧数要等解完才知道，最后回填。 */
    badge_anim_hdr_t h;
    memcpy(h.magic, "BANM", 4);
    h.version = 1;
    h.reserved = 0;
    h.width = (uint16_t)fit_w;
    h.height = (uint16_t)fit_h;
    h.delay_ms = 100;
    h.frames = 0;
    bool ok = fwrite(&h, 1, sizeof(h), f) == sizeof(h);

    int kept = 0;
    uint32_t delay_sum = 0;
    int idx = 0;
    const int64_t t0 = esp_timer_get_time();
    /* ⚠️ 必须用 meta.count 封顶，不能只靠 BADGE_ANIM_MAX_FRAMES。
     * gifdec 对循环 GIF 会一直返回帧（播完自动回第 0 帧），只按 10 帧截断的话，
     * 一个 6 帧的 GIF 会被存成 10 帧 —— 后半段是重复内容，白占 flash 和转换时间
     * （真机实测：6 帧的 GIF 存了 10 帧、写了 1.26MB、转换 18.8 秒）。 */
    while (ok && kept < BADGE_ANIM_MAX_FRAMES && idx < meta.count) {
        const int has = gd_get_frame(gif);
        if (has <= 0) {
            break;
        }
        gd_render_frame(gif, tmp);
        const uint32_t this_delay = (uint32_t)gif->gce.delay * 10u;
        if (idx % stride == 0) {
            delay_sum += this_delay;

            /* 缩到贴合圆屏的尺寸（整幅图落进圆内，四角不碰圆边）。
             * 画布就是 fit_w x fit_h，没有黑边 —— 播放时居中贴，四周本来就是黑的。 */
            const uint32_t dw = (uint32_t)fit_w;
            const uint32_t dh = (uint32_t)fit_h;
            for (uint32_t y = 0; y < dh; y++) {
                const uint32_t sy = (uint32_t)(((uint64_t)y * gif->height) / dh);
                const uint8_t *srow = tmp + (size_t)sy * gif->width * 2u;
                uint8_t *drow = out + (size_t)y * dw * 2u;
                for (uint32_t x = 0; x < dw; x++) {
                    const uint32_t sx = (uint32_t)(((uint64_t)x * gif->width) / dw);
                    drow[x * 2u] = srow[sx * 2u];
                    drow[x * 2u + 1] = srow[sx * 2u + 1];
                }
            }
            if (fwrite(out, 1, fb, f) != fb) {
                ok = false;
                break;
            }
            kept++;
        }
        idx++;
    }

    free(tmp);
    gd_close_gif(gif);

    if (kept <= 0) {
        free(out);
        fclose(f);
        remove(tmp_path);
        ESP_LOGE(TAG, "no frame decoded: %s", gif_fs_path);
        return ESP_FAIL;
    }

    /* 平均帧间隔：抽帧时按 stride 放大，整体播放时长不变。
     * GIF 的 delay 常见 40~100ms，个别是 0（= 尽快画），钳到 20..500 避免空转或卡住。 */
    uint32_t avg = delay_sum / (uint32_t)kept;
    avg *= (uint32_t)stride;
    if (avg < BADGE_ANIM_MIN_MS) {
        avg = BADGE_ANIM_MIN_MS;
    }
    if (avg > BADGE_ANIM_MAX_MS) {
        avg = BADGE_ANIM_MAX_MS;
    }
    h.delay_ms = (uint16_t)avg;
    h.frames = (uint16_t)kept;

    /* 回填头 */
    if (ok && fseek(f, 0, SEEK_SET) == 0) {
        ok = fwrite(&h, 1, sizeof(h), f) == sizeof(h);
    } else {
        ok = false;
    }
    if (fflush(f) != 0) {
        ok = false;
    }
    if (fclose(f) != 0) {
        ok = false;
    }
    free(out);

    if (!ok) {
        remove(tmp_path);
        ESP_LOGE(TAG, "write failed: %s", tmp_path);
        return ESP_FAIL;
    }
    remove(final_path);
    if (rename(tmp_path, final_path) != 0) {
        remove(tmp_path);
        ESP_LOGE(TAG, "rename failed: %s", final_path);
        return ESP_FAIL;
    }

    const int64_t dt = (esp_timer_get_time() - t0) / 1000;
    ESP_LOGI(TAG, "converted %s -> %s (%d frame(s), %u ms/frame, %lld ms)",
             gif_fs_path, final_path, kept, (unsigned)avg, (long long)dt);
    return ESP_OK;
}

/* ===========================================================================
 * 校验（badge_store 扫描时用）
 * ========================================================================= */

bool badge_anim_header_ok(const char *fs_path, size_t filesz, uint16_t *w, uint16_t *h, uint16_t *frames)
{
    if (!fs_path || filesz < BADGE_ANIM_HDR_SIZE) {
        return false;
    }
    FILE *f = fopen(fs_path, "rb");
    if (!f) {
        return false;
    }
    badge_anim_hdr_t hd;
    const size_t got = fread(&hd, 1, sizeof(hd), f);
    fclose(f);
    if (got != sizeof(hd) || memcmp(hd.magic, "BANM", 4) != 0 || hd.version != 1) {
        return false;
    }
    if (w) {
        *w = hd.width;
    }
    if (h) {
        *h = hd.height;
    }
    const size_t fb = (size_t)hd.width * hd.height * 2u;
    if (fb == 0) {
        return false;
    }
    const size_t body = filesz - BADGE_ANIM_HDR_SIZE;
    const uint32_t n = (hd.frames != 0) ? hd.frames : (uint32_t)(body / fb);
    if (n == 0 || body < fb * (size_t)n) {
        return false;
    }
    if (frames) {
        *frames = (uint16_t)n;
    }
    return true;
}

/* ===========================================================================
 * 播放
 * ========================================================================= */

static badge_anim_t *load_from_disk(const char *fs_path)
{
    FILE *f = fopen(fs_path, "rb");
    if (!f) {
        return NULL;
    }
    badge_anim_hdr_t hd;
    if (fread(&hd, 1, sizeof(hd), f) != sizeof(hd) || memcmp(hd.magic, "BANM", 4) != 0 ||
        hd.version != 1 || hd.width == 0 || hd.height == 0) {
        fclose(f);
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    const long total = ftell(f);
    const size_t fb = (size_t)hd.width * hd.height * 2u;
    if (total < (long)BADGE_ANIM_HDR_SIZE || fb == 0) {
        fclose(f);
        return NULL;
    }
    const int frames = hd.frames ? (int)hd.frames : (int)(((size_t)total - BADGE_ANIM_HDR_SIZE) / fb);
    if (frames <= 0 || frames > 600) {
        fclose(f);
        return NULL;
    }
    fseek(f, (long)BADGE_ANIM_HDR_SIZE, SEEK_SET);

    badge_anim_t *a = calloc(1, sizeof(*a));
    if (!a) {
        fclose(f);
        return NULL;
    }
    a->buf = heap_caps_malloc(fb * (size_t)frames, MALLOC_CAP_SPIRAM);
    a->dsc = calloc((size_t)frames, sizeof(*a->dsc));
    if (!a->buf || !a->dsc) {
        fclose(f);
        free(a->buf);
        free(a->dsc);
        free(a);
        return NULL;
    }
    const size_t want = fb * (size_t)frames;
    const size_t got = fread(a->buf, 1, want, f);
    fclose(f);
    if (got != want) {
        ESP_LOGE(TAG, "anim truncated: %u/%u", (unsigned)got, (unsigned)want);
        free(a->buf);
        free(a->dsc);
        free(a);
        return NULL;
    }

    a->frames = frames;
    a->delay_ms = hd.delay_ms;
    if (a->delay_ms < BADGE_ANIM_MIN_MS) {
        a->delay_ms = BADGE_ANIM_MIN_MS;
    }
    if (a->delay_ms > BADGE_ANIM_MAX_MS) {
        a->delay_ms = BADGE_ANIM_MAX_MS;
    }
    a->hdr.cf = LV_IMG_CF_TRUE_COLOR;
    a->hdr.w = hd.width;
    a->hdr.h = hd.height;
    for (int i = 0; i < frames; i++) {
        a->dsc[i].header = a->hdr;
        a->dsc[i].data = a->buf + (size_t)i * fb;
        a->dsc[i].data_size = (uint32_t)fb;
    }
    snprintf(a->path, sizeof(a->path), "%s", fs_path);
    ESP_LOGI(TAG, "anim load: %d frame(s), %u ms, %ux%u (%u KB)", a->frames,
             (unsigned)a->delay_ms, (unsigned)hd.width, (unsigned)hd.height,
             (unsigned)(want / 1024));
    return a;
}

badge_anim_t *badge_anim_open(const char *fs_path)
{
    if (!fs_path) {
        return NULL;
    }
    cache_lock();
    if (s_cache && strcmp(s_cache->path, fs_path) == 0) {
        s_cache->refs++;
        cache_unlock();
        return s_cache;               /* 命中缓存：不读盘（3.9MB 读一次要 0.8 秒） */
    }
    cache_unlock();

    badge_anim_t *fresh = load_from_disk(fs_path);
    if (!fresh) {
        return NULL;
    }
    cache_lock();
    if (s_cache && strcmp(s_cache->path, fs_path) == 0) {
        /* 竞态：刚好有人先载入了同一张 */
        free(fresh->buf);
        free(fresh->dsc);
        free(fresh);
        s_cache->refs++;
        cache_unlock();
        return s_cache;
    }
    if (s_cache && s_cache->refs > 0) {
        /* 旧缓存正被画着：不能释放。新载入的直接用，但不占缓存位。 */
        ESP_LOGW(TAG, "cache busy (refs=%d): serving uncached copy", s_cache->refs);
        fresh->refs = 1;
        cache_unlock();
        return fresh;
    }
    if (s_cache) {
        free(s_cache->buf);
        free(s_cache->dsc);
        free(s_cache);
    }
    s_cache = fresh;
    s_cache->refs = 1;
    cache_unlock();
    return fresh;
}

void badge_anim_close(badge_anim_t *a)
{
    if (!a) {
        return;
    }
    cache_lock();
    if (a != s_cache) {
        /* 非缓存副本（缓存正忙时的临时拷贝）：直接释放 */
        cache_unlock();
        free(a->buf);
        free(a->dsc);
        free(a);
        return;
    }
    if (a->refs > 0) {
        a->refs--;
    }
    /* refs 归零**不释放**：整份 3.9MB 留在缓存里，轮播转回来直接命中。
     * 真正的释放发生在「换成另一张动图」或退出应用（badge_anim_cache_clear）。 */
    cache_unlock();
}

bool badge_anim_is_cached(const char *fs_path)
{
    if (!fs_path) {
        return false;
    }
    cache_lock();
    const bool hit = (s_cache != NULL) && (strcmp(s_cache->path, fs_path) == 0);
    cache_unlock();
    return hit;
}

/* 后台预热：先从 FAT 读进 PSRAM，UI 之后打开就是命中缓存（0ms）。
 * 为什么必须异步：一份 3.9MB 的 .banim 读盘要 0.83 秒，在 LVGL 线程里做
 * 就是一次明显的卡顿（真机日志 lvgl jank gap=840ms）。
 *
 * ⚠️ 必须防重入：调用方是 ui_badge_poll（约每 8ms 一次），而一次预热要 0.8 秒。
 *    真机踩过：没有 s_preloading 闸门时，这 0.8 秒里会连开上百个任务，
 *    每个都 malloc 3.9MB ⇒ 几秒内 PSRAM 耗尽，设备直接卡死、连 HTTP 都不响应。 */
static volatile bool s_preloading;

static void preload_task(void *arg)
{
    char *path = (char *)arg;        /* 用参数传路径，别用共享全局变量（会和下一轮调用打架） */
    cache_lock();
    const bool already = (s_cache != NULL) && (strcmp(s_cache->path, path) == 0);
    const int busy_refs = s_cache ? s_cache->refs : 0;
    cache_unlock();
    if (!already && busy_refs == 0) {
        badge_anim_t *a = load_from_disk(path);
        if (a) {
            cache_lock();
            if (!s_cache) {
                s_cache = a;
                s_cache->refs = 0;   /* 预热不持有引用：UI 打开时 refs 变 1 */
            } else {
                free(a->buf);
                free(a->dsc);
                free(a);
            }
            cache_unlock();
        }
    }
    free(path);
    s_preloading = false;
    vTaskDelete(NULL);
}

bool badge_anim_preload(const char *fs_path)
{
    if (!fs_path || s_preloading || badge_anim_is_cached(fs_path)) {
        return false;
    }
    char *path = strdup(fs_path);
    if (!path) {
        return false;
    }
    s_preloading = true;
    if (xTaskCreate(preload_task, "anim_pre", 6144, path, 3, NULL) != pdPASS) {
        free(path);
        s_preloading = false;
        return false;
    }
    return true;
}

bool badge_anim_cache_clear_if_idle(void)
{
    cache_lock();
    badge_anim_t *a = s_cache;
    if (a && a->refs > 0) {
        cache_unlock();
        return false;         /* 正在显示：绝不能释放 */
    }
    s_cache = NULL;
    cache_unlock();
    if (a) {
        free(a->buf);
        free(a->dsc);
        free(a);
    }
    return true;
}

void badge_anim_cache_clear(void)
{
    cache_lock();
    badge_anim_t *a = s_cache;
    s_cache = NULL;
    cache_unlock();
    if (a) {
        free(a->buf);
        free(a->dsc);
        free(a);
    }
}

uint16_t badge_anim_delay_ms(const badge_anim_t *a)
{
    return a ? a->delay_ms : 100;
}

int badge_anim_frames(const badge_anim_t *a)
{
    return a ? a->frames : 0;
}

const void *badge_anim_frame(badge_anim_t *a, int idx)
{
    if (!a || a->frames <= 0) {
        return NULL;
    }
    if (idx < 0) {
        idx = 0;
    }
    return &a->dsc[idx % a->frames];
}

/* ===========================================================================
 * 后台转换任务（上传完一个 .gif 就排队转，转完删原图）
 * ========================================================================= */

static volatile bool s_busy;
static char s_pending_fs[160];
static char s_pending_lv[176];
static char s_pending_name[48];

static void anim_task(void *arg)
{
    (void)arg;
    /* 转换要额外 ~1.8MB PSRAM（GIF 画布 + 缩放缓冲）。如果缓存里那份动图此刻没在显示，
     * 先还回去，避免 8MB PSRAM 撞上限（撞上就是 malloc 失败 + 转换失败）。 */
    (void)badge_anim_cache_clear_if_idle();
    const esp_err_t err = badge_anim_convert_gif(s_pending_fs, s_pending_lv, s_pending_name);
    if (err == ESP_OK) {
        /* 转换成功才删原 GIF：设备上从此没有任何在线解码的动图。 */
        if (remove(s_pending_fs) == 0) {
            ESP_LOGI(TAG, "removed source gif: %s", s_pending_fs);
        }
    } else {
        ESP_LOGW(TAG, "convert failed (%s), keep gif as-is", esp_err_to_name(err));
    }
    s_busy = false;
    s_dirty = true;      /* 让 UI 重新扫描目录 */
    vTaskDelete(NULL);
}

bool badge_anim_queue_gif(const char *gif_fs_path, const char *gif_lv_path, const char *name)
{
    if (!gif_fs_path || !gif_lv_path || !name || s_busy) {
        return false;
    }
    s_busy = true;
    snprintf(s_pending_fs, sizeof(s_pending_fs), "%s", gif_fs_path);
    snprintf(s_pending_lv, sizeof(s_pending_lv), "%s", gif_lv_path);
    snprintf(s_pending_name, sizeof(s_pending_name), "%s", name);
    if (xTaskCreate(anim_task, "badge_anim", 8192, NULL, 4, NULL) != pdPASS) {
        s_busy = false;
        return false;
    }
    return true;
}

bool badge_anim_busy(void)
{
    return s_busy;
}

bool badge_anim_take_dirty(void)
{
    if (!s_dirty) {
        return false;
    }
    s_dirty = false;
    return true;
}