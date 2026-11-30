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
 * ui_badge.c ——「电子吧唧」应用
 *
 * 交互（全部由 ui_badge_poll 轮询触摸缓存判定，不依赖 LVGL 事件派发）：
 *   · 左右滑动：向左 = 下一张，向右 = 上一张
 *   · 轻点整屏任意处：开/关「传图服务」并把 SSID + 网址浮层亮出来（原来那个
 *     底部小圆点太小、真机点不到，已删除 —— 现在整块屏幕就是按钮）
 *   · 长按 1.2 秒：退出应用回主页（不用去找电源键，也不怕把设备按成睡眠）
 *   · 有图片时按「轮播间隔」自动切换（间隔在手机网页里改，0 = 不自动切）
 *   · 顶部小字：第几张 / 总数，只在切换图片后显示 1.8 秒，之后自隐
 *
 * 为什么改成轮询而不是 lv_obj_add_event_cb：
 *   真机反馈「滑动没生效」。用合成触摸（sdgoods_tap_synth）能稳定复现成功，
 *   但真实手指快速一划只有 1~3 个采样点，且 LVGL 在位移超过 scroll_limit(24px)
 *   之后会走滚动分支（scroll_obj），事件路径随手指速度而变 —— 事件式写在实验室
 *   里过、到手上就时灵时不灵。平台的触摸缓存（sdgoods_touch_get_state/point）
 *   是驱动每 10~30ms 直接写入的，轮询它等价于自己读硬件，最稳。
 *
 * 文字一律 ASCII：这颗芯片的中文字体是**子集字体**（只含仓库里出现过的汉字），
 * 这里写中文会出现方框。要中文就得重跑 tools/gen_fonts.py，属于另一件事。
 */

#include "ui_badge.h"

#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"   /* heap_caps_malloc：静态图/动图缓冲都放 PSRAM */
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"

#include "sdgoods_board.h"    /* 平台层：屏 / 外壳 / 触摸缓存（sdgoods_touch_get_*） */
#include "sdgoods_cc.h"       /* sdgoods_cc_is_open：控制中心浮层开着时本应用不判手势 */
#include "badge_anim.h"     /* 动图：上传时预渲染成 .banim，播放零解码 */
#include "badge_httpd.h"
#include "badge_store.h"

LV_FONT_DECLARE(si_yuan_black_icon_14);
LV_FONT_DECLARE(si_yuan_black_icon_16);

static const char *TAG = "ui_badge";

static lv_obj_t *s_scr;
static lv_obj_t *s_img;      /* 静态图片 */
static lv_obj_t *s_gif;      /* 老式在线解码 GIF（兜底：转换失败时才用） */
static badge_anim_t *s_anim;  /* 预渲染动图播放器（.banim，零解码） */
static uint32_t s_anim_frame;
static uint32_t s_anim_last_ms;
static lv_obj_t *s_hint;     /* 没图时的提示 */
static lv_obj_t *s_apinfo;   /* 热点开着时显示的 SSID / 网址 */
static uint32_t   s_apinfo_shown_at; /* 热点提示条开始显示的时刻（0 = 未计时） */
static bool       s_apinfo_dismissed; /* 提示条已自动隐藏：轮播重画时别再弹出来 */
static volatile bool s_svc_starting;   /* 传图服务正在异步启动（见 toggle_service） */
static char       s_apinfo_text[96];   /* 上一次写进提示条的文字（内容没变就不重设，避免每帧重绘） */
static int        s_last_sta_state = -1;  /* 上一拍看到的 STA 状态 / IP，用来发现「刚连上 Wi-Fi」 */
static char       s_last_sta_ip[20];

static int     s_index;
static int64_t s_last_switch_us;
/* 当前这张是还没转好的 .gif：屏上只写 CONVERTING，绝不去 lv_gif 解码它。 */
static bool s_pending_gif;
/* 静态 .bin 的像素缓冲：显示前**一次性**读进 PSRAM，之后每帧只是内存取像素。
 *
 * 为什么必须自己读：.bin 是 LVGL 原生格式，走 lv_img_set_src("S:/...") 时由 LVGL
 * 的文件解码器负责读 —— 而本工程 CONFIG_LV_IMG_CACHE_DEF_SIZE=0（不缓存），
 * 于是**每一帧重绘都把整份 259KB 重新读一遍**。真机日志就是这个：
 *   lvgl jank: gap=241ms self=236ms px=129600/1f (ui self work)
 * 更糟的是它一直在 FatFs 里读（还占着 CONFIG_FATFS_FS_LOCK 的锁），
 * 同时 HTTP 上传要写同一个卷 ⇒ 上传被饿死，259KB 传了 102 秒。
 * 自己读一次进 PSRAM 之后：显示零 I/O，上传不再被抢，两边都快。 */
static uint8_t     *s_static_buf;
static lv_img_dsc_t s_static_dsc;
static char         s_static_path[BADGE_NAME_MAX];
/* 转失败的那一张（太大 / 内存不够）。记下来别再排队 —— 否则每 2ms 重试一次，
 * 会开一串任务把 PSRAM 吃光（真机踩过：设备假死、HTTP 全超时）。
 * 换一张图/重新上传时清空。 */
static char s_gif_giveup[BADGE_NAME_MAX];
static int     s_known_count = -1;

static void show_current(void);
static void next_image(void);
static void prev_image(void);
static void toggle_service(void);

/* ---- 触摸轮询（不依赖 LVGL 事件派发）---------------------------------------
 * 为什么自己读触摸缓存：真机「滑动没生效」。合成触摸能稳定复现，但真实手指
 * 快速一划只有 1~3 个采样点，LVGL 在位移超过 scroll_limit(24px) 后走滚动分支，
 * 事件路径随手指速度而变 —— 事件式写法在实验室过、到手上时灵时不灵。
 * sdgoods_touch_get_state()/get_point() 是触摸驱动每 10~30ms 直接写入的缓存，
 * 轮询它等于自己读硬件，行为只取决于手指轨迹本身。
 *
 * 判定（松手时结算）：
 *   |dx| ≥ 40 且 |dx| > |dy|   → 横滑：向左 = 下一张，向右 = 上一张
 *   其余且按下时长 ≤ 600ms    → 轻点：开/关传图服务
 *   按住 ≥ 1200ms             → 长按：退出应用（回主页），期间不再结算成点按
 * 起点在屏幕最上面 55px 的按下**整段忽略**：那是外壳的控制中心下划区，
 * 在这里再判一次会和「下滑开控制中心」抢手势。 */
#define BADGE_SWIPE_MIN_PX   30
#define BADGE_TAP_MAX_MS     600
#define BADGE_LONGPRESS_MS  1200
#define BADGE_TOP_ZONE       55
static bool      s_touch_down;
static bool      s_gesture_done;   /* 本轮按下已经消费（长按）*/
static lv_point_t s_down_pt;
static lv_point_t s_last_pt;
static uint32_t  s_down_ms;
static int32_t   s_swipe_dx;
static int32_t   s_swipe_dy;

/* ===========================================================================
 * 状态文字
 * ========================================================================= */


/* 提示条文字只在内容真的变了才写：ui_badge_poll 每 ~8ms 调一次，无条件
 * lv_label_set_text 会让 LVGL 一直重排/重绘，真机上表现为整体卡顿。 */
static void set_apinfo_text(const char *txt)
{
    if (!s_apinfo) {
        return;
    }
    if (strcmp(s_apinfo_text, txt) == 0) {
        return;
    }
    snprintf(s_apinfo_text, sizeof(s_apinfo_text), "%s", txt);
    lv_label_set_text(s_apinfo, s_apinfo_text);
    /* 文字变了就重新贴回最前：整屏图片是后建的，不提前会被盖住（真机踩过）。 */
    lv_obj_move_foreground(s_apinfo);
}

/* 设备在路由器上的地址。连上 Wi-Fi 后必须显示这个，不能再显示热点默认的
 * 192.168.4.1 —— 手机连同一个路由器时，192.168.4.1 是打不开的。 */
static bool sta_has_ip(void)
{
    return badge_httpd_sta_state() == 2 && badge_httpd_sta_ip()[0] != 0;
}

/* 屏幕上该显示的访问地址：连上路由器就是设备 IP，否则才是热点地址。 */
static const char *display_url(void)
{
    static char buf[24];
    if (sta_has_ip()) {
        snprintf(buf, sizeof(buf), "http://%s/", badge_httpd_sta_ip());
        return buf;
    }
    return badge_httpd_url();
}

static void update_hint(void)
{
    if (!s_hint) {
        return;
    }
    /* 热点正在起（异步任务在跑）时不要动提示条：这时 badge_httpd_running() 还是 false，
     * 下面会把它判成「关热点」而把 STARTING 提示立刻抹掉，用户就看不到任何反馈了。 */
    if (s_svc_starting) {
        return;
    }

    /* 有图 + 热点开着：图片照常铺满，只在底部压一行「连哪个、开哪个网址」，
     * 传完图关掉热点这行就消失，不长期挡画面。 */
    if (badge_httpd_running() && badge_store_count() > 0 && s_apinfo) {
        char buf[96];
        if (sta_has_ip()) {
            /* 连上路由器：直接给设备在局域网里的 IP —— 这是手机真正要打开的地址 */
            snprintf(buf, sizeof(buf), "DEVICE IP\nhttp://%s/", badge_httpd_sta_ip());
        } else if (badge_httpd_sta_state() == 1) {
            /* 正在连 Wi-Fi：先说清楚在连，地址等拿到 IP 会自动换成局域网地址 */
            snprintf(buf, sizeof(buf), "CONNECTING WIFI...\n%s", badge_httpd_url());
        } else if (badge_httpd_ap_on()) {
            snprintf(buf, sizeof(buf), "%s\n%s", badge_httpd_ssid(), badge_httpd_url());
        } else {
            /* 热点关着、只走局域网：别再把 SSID 亮出来，只给地址 */
            snprintf(buf, sizeof(buf), "LAN\n%s", badge_httpd_url());
        }
        set_apinfo_text(buf);
        if (s_apinfo_dismissed) {
            /* 已经自动收起了（或者这次是轮播/刷新重画），别再弹出来 */
            lv_obj_add_flag(s_apinfo, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_clear_flag(s_apinfo, LV_OBJ_FLAG_HIDDEN);
            if (s_apinfo_shown_at == 0u) {
                s_apinfo_shown_at = lv_tick_get();
            }
        }
    } else if (s_apinfo) {
        lv_obj_add_flag(s_apinfo, LV_OBJ_FLAG_HIDDEN);
        s_apinfo_shown_at = 0u;
        s_apinfo_dismissed = false;   /* 关热点后清位，下次开再弹 */
    }

    /* 正在把 GIF 转成 .banim：屏幕上明确告诉用户，别让它看着像卡死
     * （转换要写 2.6MB 到 FAT，写 flash 期间 cache 关闭，画面会冻住约 2 秒）。 */
    if (badge_anim_busy() || s_pending_gif) {
        lv_obj_clear_flag(s_hint, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(s_hint);
        /* 转换失败且不再重试时要说清楚，否则屏上永远停在 PLEASE WAIT。 */
        if (s_pending_gif && !badge_anim_busy()) {
            lv_label_set_text(s_hint, "ANIMATION\nTOO LARGE\n\nUSE A SHORTER GIF");
        } else {
            lv_label_set_text(s_hint, "CONVERTING\nANIMATION...\n\nPLEASE WAIT");
        }
        return;
    }

    /* 只有「有能显示的图」时才藏提示；全是坏文件（历史截断）要显式告诉用户
     * 去网页上删掉，否则屏幕上是一片黑/白，没人知道该干什么。 */
    if (badge_store_good_count() > 0) {
        lv_obj_add_flag(s_hint, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_obj_clear_flag(s_hint, LV_OBJ_FLAG_HIDDEN);

    if (!badge_store_ready()) {
        lv_label_set_text(s_hint, "NO DATA\nPARTITION");
        return;
    }
    /* 目录里有文件但全都过不了自校验（历史截断的 .bin）：不能画 —— 画出来就是一屏
     * 白底 "No data"。直接告诉用户去网页删掉那几张。 */
    if (badge_store_count() > 0) {
        lv_label_set_text(s_hint, "IMAGE FILE BROKEN\n\nOPEN THE WEB PAGE\nAND DELETE IT");
        return;
    }
    /* 提示分三种：热点直连 / 局域网（同一个路由器）/ 服务没开。
     * 局域网这一档必须打设备真实 IP —— 手机连着同一个路由器时 192.168.4.1 打不开。 */
    if (badge_httpd_running() && sta_has_ip()) {
        char buf[96];
        snprintf(buf, sizeof(buf), "SAME WIFI AS\nTHE BADGE\n\nOPEN\n%s", display_url());
        lv_label_set_text(s_hint, buf);
        return;
    }
    if (badge_httpd_running() && badge_httpd_sta_state() == 1) {
        lv_label_set_text(s_hint, "CONNECTING WIFI...\n\nPLEASE WAIT");
        return;
    }
    if (badge_httpd_running()) {
        char buf[128];
        snprintf(buf, sizeof(buf), "JOIN WIFI\n%s\n\nOPEN\n%s",
                 badge_httpd_ssid(), badge_httpd_url());
        lv_label_set_text(s_hint, buf);
    } else {
        lv_label_set_text(s_hint, "NO IMAGE\n\nTAP SCREEN\nTO UPLOAD");
    }
}

/* ===========================================================================
 * 显示
 * ========================================================================= */

static void stop_media(void)
{
    if (s_anim) {
        badge_anim_close(s_anim);     /* 只减引用：3.9MB 留在缓存里，轮播回来免重读 */
        s_anim = NULL;
    }
    if (s_gif) {
        lv_obj_del(s_gif);
        s_gif = NULL;
    }
    if (s_img) {
        lv_obj_del(s_img);
        s_img = NULL;
    }
    if (s_static_buf) {
        free(s_static_buf);
        s_static_buf = NULL;
        s_static_path[0] = 0;
    }
}

/* 只清屏上的对象，**不动** s_anim / s_static_buf 的缓冲（轮播回来免重读，见 show_current） */
static void detach_media(void)
{
    if (s_gif) {
        lv_obj_del(s_gif);
        s_gif = NULL;
    }
    if (s_img) {
        lv_obj_del(s_img);
        s_img = NULL;
    }
}

/* 把 .bin 一次性读进 PSRAM，返回 lv_img_dsc_t 指针（数据指针指向 s_static_buf）。
 * 头部 4 字节位域：cf 5 | always_zero 3 | reserved 2 | w 11 | h 11（小端）。 */
static const lv_img_dsc_t *load_static_bin(const char *fs_path, const char *name)
{
    if (s_static_buf && strcmp(s_static_path, name) == 0) {
        return &s_static_dsc;            /* 已经在内存里（轮播转回来，零 I/O） */
    }
    if (s_static_buf) {
        free(s_static_buf);
        s_static_buf = NULL;
        s_static_path[0] = 0;
    }
    FILE *f = fopen(fs_path, "rb");
    if (!f) {
        return NULL;
    }
    uint8_t hdr[4];
    if (fread(hdr, 1, 4, f) != 4) {
        fclose(f);
        return NULL;
    }
    const uint32_t v = (uint32_t)hdr[0] | ((uint32_t)hdr[1] << 8) | ((uint32_t)hdr[2] << 16) |
                       ((uint32_t)hdr[3] << 24);
    const uint32_t w = (v >> 10) & 0x7FFu;
    const uint32_t h = (v >> 21) & 0x7FFu;
    if (w == 0 || h == 0 || w > 1024 || h > 1024) {
        fclose(f);
        return NULL;
    }
    const size_t px = (size_t)w * h * 2u;
    s_static_buf = heap_caps_malloc(px, MALLOC_CAP_SPIRAM);
    if (!s_static_buf) {
        fclose(f);
        ESP_LOGE(TAG, "no psram for %s (%u bytes)", name, (unsigned)px);
        return NULL;
    }
    const size_t got = fread(s_static_buf, 1, px, f);
    fclose(f);
    if (got != px) {
        ESP_LOGW(TAG, "short read %u/%u for %s", (unsigned)got, (unsigned)px, name);
        free(s_static_buf);
        s_static_buf = NULL;
        return NULL;
    }
    s_static_dsc.header.always_zero = 0;
    s_static_dsc.header.cf = LV_IMG_CF_TRUE_COLOR;
    s_static_dsc.header.w = (uint32_t)w;
    s_static_dsc.header.h = (uint32_t)h;
    s_static_dsc.data_size = (uint32_t)px;
    s_static_dsc.data = s_static_buf;
    snprintf(s_static_path, sizeof(s_static_path), "%s", name);
    return &s_static_dsc;
}

static void show_current(void)
{
    detach_media();

    const int n = badge_store_count();
    if (n <= 0) {
        update_hint();
        return;
    }
    /* 当前下标可能指向坏文件（历史截断的 .bin）：换成下一个可用的，
     * 一个可用都没有就当作「没有图」处理，只显示上传提示，绝不去解码它。 */
    if (s_index < 0 || s_index >= n || badge_store_is_bad(s_index)) {
        const int idx = badge_store_next_good(s_index < 0 ? 0 : s_index);
        if (idx < 0) {
            update_hint();
            return;
        }
        s_index = idx;
    }
    s_pending_gif = false;
    update_hint();

    const char *path = badge_store_path(s_index);
    if (!path) {
        return;
    }

    /* 预渲染动图（.banim）：帧已经在文件里是 360x360 RGB565，播放只是换 src 指针。
     * 真机对比：lv_gif 逐帧解码 397ms/帧（UI 线程占满、手势与轮播全停），
     * 这条路每帧只有一次整屏重绘（~15ms），而且尺寸在上传时就规整成 360x360。 */
    if (badge_store_is_anim(s_index)) {
        /* badge_anim_open 内部带缓存：同一张再次打开不读盘（3.9MB 读一次 0.8 秒），
         * 换一张时才真正从 FAT 载入。 */
        if (s_anim) {
            badge_anim_close(s_anim);
            s_anim = NULL;
        }
        s_anim = badge_anim_open(badge_store_fs_path(s_index));
        if (s_anim && badge_anim_frames(s_anim) > 0) {
            s_img = lv_img_create(s_scr);
            lv_img_set_src(s_img, badge_anim_frame(s_anim, 0));
            lv_obj_center(s_img);
            s_anim_frame = 0;
            s_anim_last_ms = lv_tick_get();
        } else {
            badge_anim_close(s_anim);
            s_anim = NULL;
        }
        if (s_apinfo) {
            lv_obj_move_foreground(s_apinfo);
        }
        ESP_LOGI(TAG, "show %d/%d: %s (anim %d frame(s), %u ms)", s_index + 1, n,
                 badge_store_name(s_index), s_anim ? badge_anim_frames(s_anim) : 0,
                 s_anim ? (unsigned)badge_anim_delay_ms(s_anim) : 0u);
        return;
    }

    if (badge_store_is_gif(s_index)) {
        /* ★ 不再用 lv_gif 播原始 .gif。
         * 真机实测：lv_gif 每帧在 LVGL 线程里做一次 LZW，360x360 就是
         * 397ms/帧（日志 lvgl jank gap=400ms self=397ms px=129600/1f）——
         * 手感上就是「卡死 + 滑动失灵 + 轮播停」，而且它一帧还没解完，
         * 后台的 .banim 转换就跟它抢 CPU，两件事互相拖。
         * 现在：新传的 GIF 直接排队转成 .banim，转换期间屏上明确写
         * CONVERTING，转完（badge_anim_take_dirty）自动换成零解码的动画。
         * 代价是传完要等几秒才动，换来的是全程 60fps 的手感。 */
        s_pending_gif = true;
        update_hint();
        return;
    } else {
        /* 静态 .bin：自己读进 PSRAM 再用内存 dsc 显示，不走 LVGL 文件解码器。
         * 理由见 s_static_buf 的注释（不缓存 ⇒ 每帧重读整份 + 抢 FatFs 锁卡住上传）。
         * 浏览器端已把图缩成「四角落在圆上」的尺寸并居中填黑，所以这里**不缩放、
         * 不 zoom**（zoom 会走 LVGL 8 的 transform 分支，真机对 .bin 画不出来），
         * 直接居中贴即可。 */
        const lv_img_dsc_t *dsc = load_static_bin(badge_store_fs_path(s_index),
                                                 badge_store_name(s_index));
        if (dsc) {
            s_img = lv_img_create(s_scr);
            lv_img_set_src(s_img, dsc);
            lv_obj_center(s_img);
        } else {
            /* 读不出来（头部坏/内存不够）：当坏图处理，别画 "No data" 白屏 */
            ESP_LOGW(TAG, "cannot load %s", badge_store_name(s_index));
            update_hint();
            return;
        }
    }

    /* ⚠️ 图片/动图是整屏铺满的，创建在底部控件**之后** ⇒ 层级更高，会把热点
     * 点击区和提示文字整个盖住。真机上表现为「点到图片上、切了下一张，热点却
     * 毫无反应」（日志里只有 gesture synth，没有 badge_httpd 任何输出）。
     * 每次画完媒体都把这两个提到最前面。 */
    if (s_apinfo) {
        lv_obj_move_foreground(s_apinfo);
    }

    ESP_LOGI(TAG, "show %d/%d: %s", s_index + 1, n, badge_store_name(s_index));
}

/* 没有动图在屏上时，把库里的动图**后台**预热进 PSRAM。
 * 一份 .banim 读盘 0.83 秒 —— 等轮播切到它才读，就是一次肉眼可见的卡顿；
 * 趁现在显示的是静态图，先读完。缓存只有一格，所以只在没动图显示时做。 */
static void preload_idle_anim(void)
{
    if (s_anim || !badge_store_ready()) {
        return;
    }
    for (int i = 0; i < badge_store_count(); i++) {
        if (badge_store_is_anim(i) && !badge_store_is_bad(i)) {
            const char *fp = badge_store_fs_path(i);
            if (fp && !badge_anim_is_cached(fp)) {
                (void)badge_anim_preload(fp);
            }
            return;                 /* 缓存一格：只预热第一张 */
        }
    }
}

/* 还有没有人没转完：目录里任何一张 .gif 都应该变成 .banim。
 * 为什么要在每帧兜这一下：用户库里已有的 GIF 是旧固件传的，只靠 /upload 钩子转不掉；
 * 另外转换偶尔会失败（内存不够），留着重试的机会比留一张卡顿的 GIF 好。 */
static void queue_pending_gifs(void)
{
    if (badge_anim_busy() || !badge_store_ready()) {
        return;
    }
    for (int i = 0; i < badge_store_count(); i++) {
        if (!badge_store_is_gif(i) || badge_store_is_bad(i)) {
            continue;
        }
        const char *fn = badge_store_name(i);
        if (!fn) {
            return;
        }
        if (s_gif_giveup[0] && strcmp(s_gif_giveup, fn) == 0) {
            continue;           /* 这张已经转失败过，别再排队（见 s_gif_giveup 注释） */
        }
        char out_name[BADGE_NAME_MAX];
        snprintf(out_name, sizeof(out_name), "%s", fn);
        char *dot = strrchr(out_name, '.');
        if (dot) {
            *dot = 0;
        }
        strlcat(out_name, BADGE_ANIM_EXT, sizeof(out_name));
        if (badge_anim_queue_gif(badge_store_fs_path(i), badge_store_path(i), out_name)) {
            ESP_LOGI(TAG, "queued gif conversion: %s", fn);
            return;             /* 一次只转一个（转换任务自己串行） */
        }
    }
}

/* ===========================================================================
 * 交互
 * ========================================================================= */

/* 翻页要跳过「坏文件」（.bin 头校验不通过的历史截断文件）。
 * 这类文件显示出来就是整屏白底 "No data"，看着像应用坏了 —— 不能让它占住画面，
 * 但也不能悄悄删掉用户的数据：留在目录里，网页上标出来让人自己删。 */
static void next_image(void)
{
    if (badge_store_count() <= 0) {
        return;
    }
    const int idx = badge_store_next_good((s_index + 1) % badge_store_count());
    if (idx < 0) {
        return;
    }
    s_index = idx;
    s_last_switch_us = esp_timer_get_time();
    show_current();
}

static void prev_image(void)
{
    const int n = badge_store_count();
    if (n <= 0) {
        return;
    }
    /* next_good 只往前走，回退就从前面 n-1 个里挑最后一个可用的 */
    int idx = -1;
    for (int k = 1; k <= n; k++) {
        const int cand = (s_index + n - k) % n;
        if (!badge_store_is_bad(cand)) {
            idx = cand;
            break;
        }
    }
    if (idx < 0) {
        return;
    }
    s_index = idx;
    s_last_switch_us = esp_timer_get_time();
    show_current();
}

/* ---- 手势识别（轮询触摸缓存）----------------------------------------------
 * 每个 ui_badge_poll（约 2ms 一次）读一次触摸状态，自己维护按下 → 移动 → 松手
 * 的过程。松手时一次性结算，不做任何"边滑边判"，因此不受采样率影响：
 *   · 位移取「松手点 - 按下点」，与中间丢了多少帧无关
 *   · 长按在按住期间就触发并标记 s_gesture_done，松手不再结算成点按
 * 起点落在最上面 55px 的按下整段丢弃（那是外壳的控制中心下划区）。 */
static void gesture_poll(void)
{
    /* 控制中心是盖在整个屏上的浮层，它自己有点按语义。它开着时本应用一律不判手势，
     * 否则「在 CC 上点 Settings」会被这里当成「轻点开传图服务」。 */
    if (sdgoods_cc_is_open()) {
        s_touch_down = false;
        s_gesture_done = false;
        return;
    }

    lv_indev_state_t st = sdgoods_touch_get_state();
    lv_point_t p;
    sdgoods_touch_get_point(&p);

    if (st == LV_INDEV_STATE_PRESSED) {
        if (!s_touch_down) {
            s_touch_down = true;
            s_gesture_done = false;
            s_down_pt = p;
            s_last_pt = p;
            s_down_ms = lv_tick_get();
            s_swipe_dx = 0;
            s_swipe_dy = 0;
            if (p.y < BADGE_TOP_ZONE) {
                s_gesture_done = true;   /* 顶部区域归外壳（下滑开控制中心） */
            }
            return;
        }
        s_swipe_dx = (int32_t)p.x - (int32_t)s_down_pt.x;
        s_swipe_dy = (int32_t)p.y - (int32_t)s_down_pt.y;
        s_last_pt = p;
        const int32_t adx = s_swipe_dx < 0 ? -s_swipe_dx : s_swipe_dx;
        const int32_t ady = s_swipe_dy < 0 ? -s_swipe_dy : s_swipe_dy;

        /* ★ 滑动**在按住期间就结算**，不等松手。
         * 为什么改：真机反馈「滑动页不生效」。松手才判的话，用户滑完手指离开、
         * 界面还要再花 200ms~1.2s 解码 PNG，整段时间看着像「没反应」；而且很多
         * 人滑一下手指只走 40~60px，落在阈值边缘时松手瞬间的坐标抖动还会把
         * |dx| 抹掉。现在只要横向位移到达阈值就立刻翻页并把这一轮标记为已消费，
         * 松手时不再重复结算 —— 手指还没抬起来图就已经换了。 */
        if (!s_gesture_done && adx >= BADGE_SWIPE_MIN_PX && adx > ady &&
            badge_store_count() > 0) {
            s_gesture_done = true;
            ESP_LOGI(TAG, "swipe %s (%d px, %ums, during press)",
                     s_swipe_dx < 0 ? "left -> next" : "right -> prev",
                     (int)s_swipe_dx, (unsigned)lv_tick_elaps(s_down_ms));
            if (s_swipe_dx < 0) {
                next_image();
            } else {
                prev_image();
            }
            return;
        }

        /* 长按：按住够久就退出应用（一次性，松手不再触发别的动作） */
        if (!s_gesture_done && lv_tick_elaps(s_down_ms) >= BADGE_LONGPRESS_MS) {
            s_gesture_done = true;
            ESP_LOGI(TAG, "long press -> exit badge app");
            ui_badge_close();
        }
        return;
    }

    /* 松手 */
    if (!s_touch_down) {
        return;
    }
    s_touch_down = false;
    if (s_gesture_done) {
        s_gesture_done = false;
        return;
    }

    const int32_t adx = s_swipe_dx < 0 ? -s_swipe_dx : s_swipe_dx;
    const int32_t ady = s_swipe_dy < 0 ? -s_swipe_dy : s_swipe_dy;
    const uint32_t held = lv_tick_elaps(s_down_ms);

    if (adx >= BADGE_SWIPE_MIN_PX && adx > ady) {
        if (badge_store_count() <= 0) {
            return;
        }
        ESP_LOGI(TAG, "swipe %s (%d px, %ums)", s_swipe_dx < 0 ? "left -> next" : "right -> prev",
                 (int)s_swipe_dx, (unsigned)held);
        if (s_swipe_dx < 0) {
            next_image();           /* 手指向左 = 看下一张 */
        } else {
            prev_image();           /* 手指向右 = 看上一张 */
        }
        return;
    }

    if (held <= BADGE_TAP_MAX_MS && adx < BADGE_SWIPE_MIN_PX && ady < BADGE_SWIPE_MIN_PX) {
        ESP_LOGI(TAG, "tap (%d,%d) -> toggle transfer service", (int)s_down_pt.x, (int)s_down_pt.y);
        toggle_service();
    }
}

/* 起热点/起 httpd 是**阻塞**的：sdgoods_wifi_init + esp_wifi_start + httpd_start
 * 真机实测 1.0~1.4 秒。原来直接在 LVGL 线程里同步调，于是：
 *   · 点下去之后 1 秒多界面完全没反应（用户反馈「要等很久 1-2 秒」）；
 *   · 这段时间里触摸轮询也停了，紧接着的第二次点击被判成「上一次还没结束」，
 *     表现就是「只有第一次点击生效」。
 * 现在丢给独立任务去起，LVGL 线程立刻返回并在屏幕上打出 STARTING 提示，
 * 起来之后再用 sdgoods_lvgl_post 回到 LVGL 线程更新提示条。 */
static void svc_started_cb(void *arg)
{
    (void)arg;
    s_svc_starting = false;
    update_hint();
}

static void svc_start_task(void *arg)
{
    (void)arg;
    const esp_err_t err = badge_httpd_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "start AP failed: %s", esp_err_to_name(err));
    }
    /* 回 LVGL 线程改 UI（本任务绝不能碰 LVGL） */
    if (!sdgoods_lvgl_post(svc_started_cb, NULL)) {
        s_svc_starting = false;
    }
    vTaskDelete(NULL);
}

/* 轻点整屏 = 开关「传图服务」（原来的底部小圆点，太小点不到，已删）：
 *   · 服务没起 → 起服务（顺带开热点），并把 SSID / 网址浮层亮出来
 *   · 服务已在跑 → 只把浮层重新亮出来（用户就是想再看一眼地址），不关服务。
 *     关服务改成连点两下太容易误触，也让「点一下看 IP」这个最常见的诉求变成关机。 */
static void toggle_service(void)
{
    if (!badge_httpd_running()) {
        if (s_svc_starting) {
            ESP_LOGI(TAG, "AP is already starting, ignore tap");
            return;
        }
        /* 每次手动开热点都重新弹一次 SSID/网址，然后照样自隐 */
        s_apinfo_dismissed = false;
        s_apinfo_shown_at = 0u;
        s_svc_starting = true;
        /* 立刻给反馈：热点还在起，屏幕上就已经有字了 */
        if (s_apinfo) {
            snprintf(s_apinfo_text, sizeof(s_apinfo_text), "%s", "STARTING HOTSPOT...");
            lv_label_set_text(s_apinfo, s_apinfo_text);
            lv_obj_clear_flag(s_apinfo, LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_foreground(s_apinfo);
        }
        if (xTaskCreate(svc_start_task, "badge_svc", 6144, NULL, 5, NULL) != pdPASS) {
            ESP_LOGE(TAG, "cannot create svc task");
            s_svc_starting = false;
            (void)badge_httpd_start();     /* 退路：同步起（慢但能用） */
        }
        return;
    }
    /* 已经开着 → 只把地址浮层重新亮出来（并重新计时 5 秒自隐）。
     * 真机反馈的诉求是「点一下看设备当前 IP」，不是「点一下就关掉服务」；
     * 以前点一下直接 badge_httpd_stop()，地址没看清服务就没了。 */
    s_apinfo_dismissed = false;
    s_apinfo_shown_at = lv_tick_get();
    update_hint();
    if (s_apinfo) {
        lv_obj_clear_flag(s_apinfo, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(s_apinfo);
    }
    ESP_LOGI(TAG, "tap: show address (%s)", display_url());
    return;
}

/* ===========================================================================
 * 生命周期
 * ========================================================================= */

static void on_menu_exit(void)
{
    badge_httpd_stop();          /* 退出应用一定关热点：省电，也不长期占射频 */
    stop_media();
    badge_anim_cache_clear();    /* 退出应用就把 3.9MB 动图缓存还给 PSRAM */
    if (s_scr) {
        lv_obj_del(s_scr);
        s_scr = NULL;
    }
    s_img = NULL;
    s_gif = NULL;
    s_hint = NULL;
    s_apinfo = NULL;
    s_touch_down = false;
    s_gesture_done = false;
    ESP_LOGI(TAG, "closed");
}

void ui_badge_start(void)
{
    if (s_scr) {
        lv_scr_load(s_scr);
        return;
    }

    (void)badge_store_init();

    s_scr = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_scr, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_scr, 0, 0);
    lv_obj_clear_flag(s_scr, LV_OBJ_FLAG_SCROLLABLE);

    s_hint = lv_label_create(s_scr);
    lv_label_set_text(s_hint, "");
    lv_obj_set_style_text_font(s_hint, &si_yuan_black_icon_16, 0);
    lv_obj_set_style_text_color(s_hint, lv_color_hex(0xB0B0B0), 0);
    lv_obj_set_style_text_align(s_hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(s_hint);


    /* 热点开着时压在底部的「连哪个 / 开哪个网址」，关掉热点就消失。
     * 原来的 44x44 透明点击区 + 10x10 小圆点已删除：真机反馈「按钮太小，点不到」，
     * 现在整块屏幕就是按钮（见 gesture_poll 的轻点判定）。 */
    s_apinfo = lv_label_create(s_scr);
    lv_label_set_text(s_apinfo, "");
    lv_obj_set_style_text_font(s_apinfo, &si_yuan_black_icon_14, 0);
    lv_obj_set_style_text_color(s_apinfo, lv_color_hex(0xE8E8EC), 0);
    lv_obj_set_style_text_align(s_apinfo, LV_TEXT_ALIGN_CENTER, 0);
    /* 半透明底，压在图上也能看清；只显示几秒就走（见 ui_badge_poll），不长期挡画面 */
    lv_obj_set_style_bg_color(s_apinfo, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_apinfo, (lv_opa_t)150, 0);
    lv_obj_set_style_radius(s_apinfo, 10, 0);
    lv_obj_set_style_pad_all(s_apinfo, 8, 0);
    lv_obj_align(s_apinfo, LV_ALIGN_BOTTOM_MID, 0, -70);
    lv_obj_clear_flag(s_apinfo, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_apinfo, LV_OBJ_FLAG_HIDDEN);

    /* 不绑任何 LVGL 触摸事件：手势全部由 gesture_poll() 轮询触摸缓存完成。
     * 这里只把屏的 CLICKABLE 清掉，免得 LVGL 自己去抢按下/滚动状态
     * （抢了会让 s_hint / s_apinfo 这些 label 的分支行为随手指速度变化，
     *  正是上一版「滑动时灵时不灵」的来源）。 */
    lv_obj_clear_flag(s_scr, LV_OBJ_FLAG_CLICKABLE);

    lv_scr_load(s_scr);

    /* ★ 接入标准应用框架（bind 必须在 lv_scr_load 之后） */
    sdgoods_app_shell_bind(s_scr);
    sdgoods_app_shell_set_exit_cb(on_menu_exit);

    s_index = 0;
    s_last_switch_us = esp_timer_get_time();
    s_known_count = badge_store_count();
    s_touch_down = false;
    s_gesture_done = false;
    show_current();
    ESP_LOGI(TAG, "start (%d image(s), interval=%ds)", s_known_count, badge_store_interval());
}

void ui_badge_poll(void)
{
    if (!s_scr) {
        return;
    }

    gesture_poll();

    /* 先把 netif 里的真实 IP 抄进状态机：驱动可能在订阅 Wi-Fi 事件之前
     * 就已经连上网了（设备在启动器里配过网），只靠事件会永远停在 192.168.4.1。 */
    badge_httpd_tick();

    /* Wi-Fi 状态变化（正在连 → 拿到 IP / 掉线）要立刻反映到提示条上：
     * 连上路由器后屏幕给的地址必须是设备真实 IP，不能停在 192.168.4.1。 */
    if (badge_httpd_running()) {
        const int st = badge_httpd_sta_state();
        const char *ip = badge_httpd_sta_ip();
        if (st != s_last_sta_state || strcmp(ip, s_last_sta_ip) != 0) {
            const bool just_got_ip = (st == 2 && ip[0] != 0 && s_last_sta_state != 2);
            s_last_sta_state = st;
            snprintf(s_last_sta_ip, sizeof(s_last_sta_ip), "%s", ip);
            ESP_LOGI(TAG, "wifi state %d ip='%s'", st, ip);
            update_hint();
            if (just_got_ip) {
                /* 刚连上：把地址亮 5 秒，用户不用点也能看到 IP */
                s_apinfo_dismissed = false;
                s_apinfo_shown_at = lv_tick_get();
                if (s_apinfo) {
                    lv_obj_clear_flag(s_apinfo, LV_OBJ_FLAG_HIDDEN);
                    lv_obj_move_foreground(s_apinfo);
                }
            }
        }
    }

    /* 手机上传 / 删除后刷新列表。
     * ⚠️ 判据必须用 s_known_count（上一次**画出来**的数量），不能用「rescan 前后」——
     *    badge_store_writer_close() 里已经 rescan 过一次，上传成功时这里 before 就已经是新值，
     *    "after != before" 恒为假 ⇒ 界面停在提示页不刷新（真机踩过：上传成功但屏上没图）。 */
    /* 后台把 GIF 转成 .banim 完成后要重新扫目录（原 .gif 会被删掉）。 */
    if (badge_anim_take_dirty()) {
        badge_store_rescan();
        const int after = badge_store_count();
        /* 转换任务结束但当前这张还是 .gif ⇒ 转失败（原 GIF 没被删）。
         * 记下名字不再重试：不然 queue_pending_gifs 每帧重排队。 */
        if (s_index >= 0 && s_index < after && badge_store_is_gif(s_index)) {
            const char *fn = badge_store_name(s_index);
            if (fn) {
                snprintf(s_gif_giveup, sizeof(s_gif_giveup), "%s", fn);
                ESP_LOGW(TAG, "gif conversion failed, not retrying: %s", fn);
            }
        }
        ESP_LOGI(TAG, "anim converted: shown=%d now=%d", s_known_count, after);
        if (after <= 0) {
            s_index = 0;
        } else {
            /* 转到当前这张动图时，转换会把它从 .gif 换成 .banim（序号不变，排位不变），
             * 停在原地重画即可；否则会被跳到别的位置。 */
            if (s_index >= after) {
                s_index = after - 1;
            }
        }
        show_current();
        s_known_count = after;
        s_last_switch_us = esp_timer_get_time();
    }

    if (badge_httpd_take_dirty()) {
        badge_store_rescan();
        const int after = badge_store_count();
        /* 有新上传/删除 ⇒ 用户换内容了，把「转失败别再试」的记性清掉，
         * 这样重传同一张 GIF 还能再试一次。 */
        s_gif_giveup[0] = 0;
        ESP_LOGI(TAG, "list changed: shown=%d now=%d", s_known_count, after);
        if (after <= 0) {
            s_index = 0;
        } else if (after > s_known_count && s_known_count >= 0) {
            /* 刚传完就切到刚传的那张（排在最后）：上传完立刻能看到结果，
             * 不用等轮播转一圈，也不用反复点屏幕。 */
            s_index = after - 1;
        } else if (s_index >= after) {
            s_index = after - 1;
        }
        show_current();
        s_known_count = after;
        s_last_switch_us = esp_timer_get_time();
    }

    /* 热点提示条显示 5 秒后自隐：SSID 看一眼就够，之后只留那个金色小圆点 */
    if (s_apinfo && s_apinfo_shown_at != 0u && lv_tick_elaps(s_apinfo_shown_at) >= 5000u) {
        lv_obj_add_flag(s_apinfo, LV_OBJ_FLAG_HIDDEN);
        s_apinfo_shown_at = 0u;
        s_apinfo_dismissed = true;
    }

    queue_pending_gifs();
    preload_idle_anim();

    /* 动图翻帧：只换 lv_img 的 src 指针（像素早就在 PSRAM 里），解码为零。
     * 时间基准用 lv_tick（LVGL 自己的节拍），每帧只多一次整屏重绘。 */
    if (s_anim) {
        const uint16_t delay = badge_anim_delay_ms(s_anim);
        if (lv_tick_elaps(s_anim_last_ms) >= delay) {
            s_anim_last_ms = lv_tick_get();
            s_anim_frame++;
            if (s_anim_frame >= (uint32_t)badge_anim_frames(s_anim)) {
                s_anim_frame = 0;          /* 循环播放：常驻显示不该停在最后一帧 */
            }
            lv_img_set_src(s_img, badge_anim_frame(s_anim, (int)s_anim_frame));
        }
    }

    /* 自动轮播：动图**也参与**轮播（用户反馈「不会自动连播其它图片了」——
     * 原来的判据把 GIF 整个排除在外，看起来就像轮播坏了）。播完自己的整轮后被切走，
     * 下次转回来重新从第 0 帧播放。 */
    const int n = badge_store_count();
    const int iv = badge_store_interval();
    if (n > 1 && iv > 0) {
        if (esp_timer_get_time() - s_last_switch_us >= (int64_t)iv * 1000000) {
            next_image();
        }
    }
}

bool ui_badge_is_open(void)
{
    /* ★ 必须判「当前活动屏是不是我」，不能只判 s_scr 非空。
     * 上一版只判非空，于是：电源键短按 → 回主页，但 s_scr 对象还在（只是没被显示），
     * ui_app_power_short_handler 里 ui_badge_is_open() 仍返回 true ⇒ 之后每一次短按
     * 都被这个应用吃掉，永远到不了「主页深睡」那一级 —— 这就是用户说的
     * 「点返回总要点很多次」。判活动屏后，一次返回即彻底退出。 */
    return s_scr != NULL && lv_scr_act() == s_scr;
}

/* 电源键短按「应用内一级返回」：地址浮层亮着 → 先收起它（不退出应用）。
 * 其余情况返回 false，把短按交给平台默认导航
 * （多应用模式下 = 退出到启动器，这正是用户想要的「按一下回启动器」）。 */
bool ui_badge_back(void)
{
    if (!ui_badge_is_open()) {
        return false;
    }
    if (s_apinfo && s_apinfo_shown_at != 0u) {
        lv_obj_add_flag(s_apinfo, LV_OBJ_FLAG_HIDDEN);
        s_apinfo_shown_at = 0u;
        s_apinfo_dismissed = true;
        ESP_LOGI(TAG, "power short: hide address overlay");
        return true;
    }
    return false;
}

/* 退出应用。
 * ⚠️ 单应用固件里「主页」就是本应用自己（apps_registry 的 home_show/apps_show 都指向
 *    ui_badge_start），所以 sdgoods_app_shell_leave(true) 只是「回到同一屏」——
 *    紧接着 on_menu_exit 又把 s_scr 删掉，屏上什么都没变（真机反馈的「长按退出失效」）。
 *    被启动器装进 ota 槽运行时（MULTI），正确退出是回启动器：写 otadata + 重启，成功不返回。 */
void ui_badge_close(void)
{
    if (!s_scr) {
        return;
    }
    if (sdgoods_device_is_multi_app_mode()) {
        if (sdgoods_multi_app_exit_to_launcher()) {
            return;         /* 已重启回启动器（正常不返回） */
        }
    }
    sdgoods_app_shell_leave(true);   /* 单应用/宿主模式：回到本应用（语义上无上级） */
}