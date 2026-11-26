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
 * apps_registry.c —— 应用注册表（应用层，单应用直启形态）
 *
 * 这是「应用层 ⇄ 平台层」的唯一接线点。本工程是「单应用固件」：
 * 开机直接进入唯一的应用\uff08ui_badge\uff09，退出（控制中心返回 / app 自身退出）后
 * 也回到该应用 —— 即这台设备就是一台「badge 机」，没有主页 / 演示 / 启动台。
 *
 * 想再加第二个应用（变成「主页 + 多应用」形态）？三步：
 *   1. 复制 main/apps/ui_badge.c/.h 成 ui_另一个.c/.h，改名函数 ui_另一个_start/_poll
 *   2. 本文件：加 #include "ui_另一个.h" → 往 s_apps[] 里加一行
 *   3. main/CMakeLists.txt：往 SRCS 里加一行 "apps/ui_另一个.c"
 *   本工程用 --no-trim 派生：Wi-Fi / BLE 与中文字库都保留（吧唧要开热点传图）。
 *   屏上文案仍刻意只用 ASCII —— 中文字库只有 14/16 号子集，大字号中文会缺字。
 */

#include "apps_registry.h"

#include <stddef.h>

#include "sdgoods_board.h"   /* 平台层：sdgoods_apps_set_poll / sdgoods_ui_set_nav */
#include "ui_badge.h"      /* 本工程唯一应用 */
#include "sdgoods_hooks.h"  /* sdgoods_set_power_short_handler：电源键「一级返回」钩子 */
#include "sdgoods_cc.h"      /* sdgoods_cc_power_short：浮层开着时先关浮层 */

/* ===========================================================================
 * ★ 应用清单 ★
 *
 * 这一份清单是「应用层 ⇄ 平台层」的接线点：每个应用在这里登记 .poll，
 * 由 apps_poll() 每帧调用；.show 由首屏（开机直入）直接调用（ui_badge_start）。
 * 本工程是单应用固件，只有这一款应用。
 *
 *   .label_zh 中文按钮文字 / .label_en 英文按钮文字（按界面语言二选一）
 *   .icon     像素图标键（保留作元数据）
 *   .show     进入应用 / .poll 每帧推进（可为 NULL）
 * =========================================================================== */
static const sdgoods_app_t s_apps[] = {
    { .label_zh = "电子吧唧", .label_en = "E-Badge", .icon = "badge",
      .show = ui_badge_start, .poll = ui_badge_poll },
};

const sdgoods_app_t *const g_sdgoods_app   = s_apps;
const int                  g_sdgoods_app_count = (int)(sizeof(s_apps) / sizeof(s_apps[0]));

/* ---------------------------------------------------------------------------
 * 应用轮询汇总
 *
 * 平台主循环每轮（约 2ms）调用一次。两条硬性要求：
 *   · 每个 *_poll() 必须「自己不是前台就立刻返回」，否则会拖慢整个 UI 刷新；
 *   · 里面**不要**做阻塞操作（vTaskDelay / 等信号量 / 阻塞读串口）。
 *     需要等待的逻辑请放到独立 FreeRTOS 任务里，poll 里只读标志位。
 * ------------------------------------------------------------------------- */
static void apps_poll(void)
{
    for (int i = 0; i < g_sdgoods_app_count; i++) {
        if (s_apps[i].poll) {
            s_apps[i].poll();
        }
    }
}

/* ---------------------------------------------------------------------------
 * 屏幕导航
 * 本工程只有「badge」一个应用：首屏 / 回主页 / 应用退出 都直接进该应用。
 * ui_badge_start() 内部已含「创建 + 绑定外壳 + 切换」，且有 s_scr 守卫，
 * 重建前会先清理旧屏，不会泄漏屏幕对象。
 * ------------------------------------------------------------------------- */
static void home_create_show(void)
{
    ui_badge_start();
}

static void home_show(void)
{
    ui_badge_start();
}

static void apps_show(void)
{
    /* 应用退出后回到本应用，而非主页 */
    ui_badge_start();
}

/* 电源键短按「一级返回」钩子（注册给平台层）。
 *
 * 为什么派生工程必须自己注册：平台只在注册了钩子时才问应用「这一下你要不要消费」，
 * 没注册就一律走默认导航。本工程是单应用直启形态（"这台设备就是一台 吧唧 机"），
 * 于是默认导航的「应用内短按」直接就是退出/熄屏 —— 用户按一下电源键想退一级，
 * 得到的是「退出 + 熄屏同时发生」（m06376 反馈）。这个钩子把顺序改成：
 *   浮层 → 应用内一级 → （返回 false 时才交给平台：MULTI 回启动器 / SINGLE 熄屏）
 */
static bool app_power_short(void)
{
    if (sdgoods_cc_power_short()) {
        return true;        /* ① 控制中心浮层开着：先关浮层 */
    }
    if (ui_badge_back()) {
        return true;        /* ② 应用内还有可回退的一级 */
    }
    return false;           /* ③ 已在应用最外层：交平台默认导航 */
}

void apps_register(void)
{
    sdgoods_apps_set_poll(apps_poll);

    sdgoods_set_power_short_handler(app_power_short);

    static const sdgoods_nav_t nav = {
        .home_create_show = home_create_show,
        .home_show        = home_show,
        .apps_show        = apps_show,
    };
    sdgoods_ui_set_nav(&nav);
}
