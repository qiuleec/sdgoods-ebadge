/*
 * 谷仓共创计划 · 谷仓 SDGOODS 开放平台基础工程
 * 应用层示例
 * https://github.com/SDGOODS/SDGOODS-ESP32S3
 *
 * Copyright (c) 2026 深圳希德创新网络有限公司 (SDGOODS)
 * 「谷仓共创计划」与「谷仓 SDGOODS 开放平台」项目、谷仓次元屏（谷仓电子徽章）设备，
 *   以及本基础代码的著作权与相关权利，均归深圳希德创新网络有限公司所有。
 * SPDX-License-Identifier: Apache-2.0
 *
 * 本文件属于应用层，以 Apache-2.0 发布：可自由商用、可闭源分发，
 * 只需保留本声明并携带 NOTICE 文件。详见 LICENSING.md。
 */

/*
 * main.c —— 应用层装配点（Application entry）
 *
 * 这个文件属于**应用层**：它决定「用哪些应用、首屏是什么、怎么接线」。
 * 平台能力（屏 / 触摸 / 电源键 / 音频 / WiFi·BLE 扫描 / 应用框架 / 字体）
 * 全部来自 components/sdgoods_board，用一行 `#include "sdgoods_board.h"` 拿到。
 *
 * 想加自己的应用？（在本仓库内加演示应用）照着 main/apps/app_template.c 手写，
 * 再参考 main/apps/apps_registry.c 的「新增一个应用」三步；要独立开发并上架自己的应用，
 * 用 `python3 tools/new_app_project.py <name>` 派生一个 PLANE 形单应用直启工程（见 skill sdgoods-new-app）。
 */

#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "sdgoods_board.h"    /* 平台层：板级支持包总入口 */
#include "sdgoods_launcher.h" /* 平台层：多应用动态插槽（开机自校验 + 孤儿清理） */
#include "apps_registry.h"    /* 应用层：应用清单与首屏接线 */
#include "ui_badge.h"         /* 串口调试命令 'e'：直接进吧唧应用（见 sdgoods_console_ext_cmd） */
#include "badge_store.h"      /* 串口调试命令 'i'：把轮播间隔设 0，便于单独验证横滑 */
#include "badge_httpd.h"      /* 串口调试命令 'j'：用已保存的凭据重连路由器 */
#include "sdgoods_tap.h"      /* sdgoods_tap_synth：串口手势自检（覆盖弱符号时要原样补回） */
#include "sdgoods_input.h"    /* sdgoods_power_key_short_action：串口 'P' 走真实电源键路径 */
#include "sdgoods_power.h"    /* sdgoods_power_enter_deep_sleep：串口 'p' */
#include "sdgoods_lcd.h"      /* LCD_WIDTH / LCD_HEIGHT：手势自检的默认坐标 */
#include "app_data_store.h"   /* 应用层：持久化数据示例（appdata 优先，退 NVS） */
#include "build_version.h"    /* 自动生成：版本号 + SDGOODS 品牌信息 */
#include "lvgl.h"              /* lv_refr_now：创建首屏后立刻刷新一帧，避免背光点亮时的白屏闪烁 */

static const char *TAG = "SDGOODS";

/* 平台层的串口命令扩展点（sdgoods_console.c 的弱符号）。
 *
 * 为什么需要：截屏只能拿「当前那一屏」，而传图这类功能必须先**进应用**才能验证；
 * 平台默认那套 '0'..'9' 只能点几个固定坐标，首页 8 个按钮的中间格子（吧唧）
 * 恰好落在按钮缝里，点不中。
 *
 * ⚠️ 覆盖这个弱符号会**整体替换**平台默认实现（不是叠加），所以 '1'..'5' 的
 *    手势自检要在这里照原样补一遍 —— 否则以前能用的调试手段会静默失效。
 *    平台原实现见 components/sdgoods_board/src/sdgoods_console.c:90-112。 */
void sdgoods_console_ext_cmd(char c)
{
    switch (c) {
    case 'e':   /* 直接进「吧唧」应用（传图 / 轮播） */
        ESP_LOGI(TAG, "'e': open badge app");
        ui_badge_start();
        break;
    case '1':   /* 点按屏心（与平台默认一致）：验证按钮命中 / 点按判定 */
        sdgoods_tap_synth(LCD_WIDTH / 2, LCD_HEIGHT / 2, 0, 0, 1);
        break;
    case '2':   /* 顶部下划 75px：打开控制中心 */
        sdgoods_tap_synth(LCD_WIDTH / 2, 40, 0, 25, 3);
        break;
    case '3':   /* 底部上划 75px：返回主页 / 关闭系统浮层 */
        sdgoods_tap_synth(LCD_WIDTH / 2, LCD_HEIGHT - 40, 0, -25, 3);
        break;
    case '4':   /* 左缘右滑 75px：返回上级 */
        sdgoods_tap_synth(20, LCD_HEIGHT / 2, 25, 0, 3);
        break;
    case '6':   /* 点按底部 (180,300)：吧唧应用里正好落在 AP 开关上 */
        sdgoods_tap_synth(LCD_WIDTH / 2, 300, 0, 0, 1);
        break;
    case '7':   /* 点按左缘 (20,180) */
        sdgoods_tap_synth(20, LCD_HEIGHT / 2, 0, 0, 1);
        break;
    case '8':   /* 正控：点按顶部 (180,55)，刚好在 TOP_ZONE 之下 */
        sdgoods_tap_synth(LCD_WIDTH / 2, 55, 0, 0, 1);
        break;
    case '9':   /* 阴性对照：点按顶部 (180,45)，落在 TOP_ZONE 里 */
        sdgoods_tap_synth(LCD_WIDTH / 2, 45, 0, 0, 1);
        break;
    case 'l':   /* 吧唧应用内：向左横滑 75px（期望「下一张」） */
        ESP_LOGI(TAG, "'l': synth swipe LEFT 75px");
        sdgoods_tap_synth(LCD_WIDTH / 2, LCD_HEIGHT / 2, -25, 0, 3);
        break;
    case 'k':   /* 吧唧应用内：向右横滑 75px（期望「上一张」） */
        ESP_LOGI(TAG, "'k': synth swipe RIGHT 75px");
        sdgoods_tap_synth(LCD_WIDTH / 2, LCD_HEIGHT / 2, 25, 0, 3);
        break;
    case 'i':   /* 吧唧应用内：轮播间隔设 0（关自动切），便于单独验证横滑 */
        ESP_LOGI(TAG, "'i': badge interval -> 0");
        badge_store_set_interval(0);
        break;
    case 'o':   /* 吧唧应用内：轮播间隔恢复默认 5 秒（调试用 'i' 之后复位，别留在 NVS 里） */
        ESP_LOGI(TAG, "'o': badge interval -> 5");
        badge_store_set_interval(5);
        break;
    case 'P':   /* 电源键「短按」生产路径（平台默认实现，覆盖弱符号时必须补回） */
        ESP_LOGI(TAG, "'P': power key short-press action (production path)");
        sdgoods_power_key_short_action();
        break;
    case 'p':   /* 主页短按电源键的最终效果：熄屏 + 深度睡眠（覆盖弱符号时补回） */
        ESP_LOGI(TAG, "'p': enter deep sleep (simulate home short power press)");
        sdgoods_power_enter_deep_sleep();
        break;
    case 'w':   /* 点按首页「WIFI」格子 (102,96)：验证 WiFi 扫描页 */
        ESP_LOGI(TAG, "'w': tap home WIFI cell (102,96)");
        sdgoods_tap_synth(102, 96, 0, 0, 1);
        break;
    case 'b':   /* 点按首页「蓝牙」格子 (182,96)：验证 BLE 扫描页 */
        ESP_LOGI(TAG, "'b': tap home BLE cell (182,96)");
        sdgoods_tap_synth(182, 96, 0, 0, 1);
        break;
    case 'H':   /* 调试：屏幕中央长按 1.6 秒（吧唧里 = 退出应用）。
                 * 为什么需要：长按退出只能靠真手指按住 1.2 s，串口没有别的办法造出
                 * 「按住不动」—— sdgoods_tap_synth 按帧计时（一帧几十 ms），
                 * 必须用 sdgoods_tap_synth_hold 的毫秒级保持。 */
        ESP_LOGI(TAG, "'H': synth long press 1600 ms at screen center");
        sdgoods_tap_synth_hold(LCD_WIDTH / 2, LCD_HEIGHT / 2, 1600);
        break;
    case 'j':   /* 调试：用**已保存**的路由器凭据重连（凭据由网页配 Wi-Fi 时写进 NVS）。
                 * 不在源码里放任何 Wi-Fi 密码；没配过就只会打印一句提示。 */
        ESP_LOGI(TAG, "'j': reconnect Wi-Fi using saved credentials");
        if (badge_httpd_reconnect_saved() != ESP_OK) {
            ESP_LOGW(TAG, "'j': no saved Wi-Fi credentials (configure it from the web page first)");
        }
        break;
    default:
        break;
    }
}

void app_main(void)
{
    /* 品牌与版本横幅 —— 固件自带的「身份证」。
       看串口日志或 dump 固件都能看出源头与授权状态。
       文案统一从 build_version.h 取，不要在别处另写一份字面量。 */
    ESP_LOGI(TAG, "========================================================");
    ESP_LOGI(TAG, " %s：%s", SDGOODS_PROGRAM, SDGOODS_PLATFORM);
    ESP_LOGI(TAG, " %s（%s）", SDGOODS_PRODUCT, SDGOODS_BRAND);
    ESP_LOGI(TAG, " %s", SDGOODS_VENDOR);
    ESP_LOGI(TAG, " 固件版本 %s", BUILD_VERSION_STR);
    ESP_LOGI(TAG, " %s", SDGOODS_LICENSE_TAG);
    ESP_LOGI(TAG, " %s", SDGOODS_HOMEPAGE);
    ESP_LOGI(TAG, " 联系 %s", SDGOODS_CONTACT_EMAIL);
    ESP_LOGI(TAG, "========================================================");

    /* 静音噪音大的子系统日志（只留 warn 以上），让串口日志聚焦在自己的代码上。
       调试某个子系统时，把它改成 ESP_LOG_INFO 或 DEBUG。 */
    esp_log_level_set("wifi", ESP_LOG_WARN);
    esp_log_level_set("wifi_init", ESP_LOG_WARN);
    esp_log_level_set("gpio", ESP_LOG_WARN);
    esp_log_level_set("phy_init", ESP_LOG_WARN);
    esp_log_level_set("phy", ESP_LOG_WARN);
    esp_log_level_set("coexist", ESP_LOG_WARN);
    esp_log_level_set("pp", ESP_LOG_WARN);
    esp_log_level_set("net80211", ESP_LOG_WARN);
    esp_log_level_set("esp_netif_handlers", ESP_LOG_WARN);
    esp_log_level_set("BLE_INIT", ESP_LOG_WARN);
    esp_log_level_set("BT_BTC", ESP_LOG_WARN);
    esp_log_level_set("BT_BTM", ESP_LOG_WARN);
    esp_log_level_set("BT_APPL", ESP_LOG_WARN);
    esp_log_level_set("i2c", ESP_LOG_ERROR);

    /* 电池供电自锁：拉高保持上电，关机时由平台层 sdgoods_power_off.c 释放 */
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << BOARD_BAT_CONTROL_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);
    gpio_set_level(BOARD_BAT_CONTROL_GPIO, BOARD_BAT_CONTROL_LATCH_LEVEL);

    /* 屏控制器上电初始化（此时背光仍关着，见下） */
    sdgoods_lcd_init_panel();
    sdgoods_lcd_apply_vendor_madctl();
    /* 背光刻意延迟到开机动画首帧画好之后再点亮：
       LCD 复位后的默认帧是白屏，提前点亮会看到「先白屏再跳主页」的闪烁。 */

    sdgoods_key_init();

    /* 界面语言：出厂默认英文，用户可在 DEMO 页切换（存 NVS，重启保留）。
       必须在任何界面创建之前调用 —— 首屏是在 sdgoods_ui_home_create_show() 里创建的。 */
    sdg_i18n_init();

    /* LVGL 移植 + 触摸 + 硬件信息 */
    sdgoods_lvgl_init();
    ESP_ERROR_CHECK(sdgoods_touch_init());
    ESP_ERROR_CHECK(sdgoods_hw_info_init());

    /* ⚠️ 板载服务（WiFi/BLE/Audio）刻意排在 LVGL/触摸之后 —— 内存原因，勿提前：
     *   本工程内部可分配 RAM 只有 ~156KiB（heap_init 日志），而 WiFi+BLE+I2S 的
     *   驱动缓冲会把其中的相当一部分吃掉。LVGL 的绘制缓冲虽然放在 PSRAM（全屏双块），
     *   但 PSRAM 不能直接 DMA，每个 SPI 分片仍需要一块**内部 DMA 弹跳缓冲**
     *   （见 sdgoods_lcd.h 的弹跳预算说明）。若 WiFi/BLE 先于 LVGL 初始化，
     *   LVGL 建缓冲时内部 DMA 最大连续块只剩 ~10KB，随后界面一建就掉到 ~1.4KB，
     *   整屏 flush 分片分配失败 -> 屏幕不更新（「下滑没有控制中心」「打不开 app0」）。 */
    /* ⚡ 启动耗时优化（2026-11-26）：本工程**只用音频**。
     *   老代码在这里同步 wifi_init + ble_init，开机要等这两套栈全部起完（BLE 尤其贵，
     *   要 BT controller + bluedroid init）才画首屏 —— 用户看到的「进应用慢」大半来自这里，
     *   而吧唧开机时根本不需要射频：热点/传图是**用户点屏幕之后**才起的事。
     *   ⇒ 热点的初始化走 badge_httpd 自己的懒初始化（badge_httpd_start → ap_radio_up →
     *     sdgoods_wifi_init，本来就存在，入口是 svc_start_task 独立任务，不阻塞 UI）。
     *   BLE 吧唧完全不用（没有蓝牙扫描页），直接不初始化。
     *   ⚠️ 音频仍必须排在 LVGL/触摸之后（内存/DMA 预算见上）。 */
    ESP_ERROR_CHECK(sdgoods_audio_init());

    /* 中文 fallback 已在编译期写入 si_yuan 图标字体的 .fallback 字段
       （见 components/sdgoods_board/fonts/si_yuan_black_icon_*.c），
       不可在运行时写 const 字体结构体，否则会触发 ESP32 flash Cache 错误。 */

    /* ★ 接线：把应用层的「轮询汇总 + 首屏 + 导航」注册给平台层。
       必须放在 sdgoods_ui_home_create_show() 之前 —— 它会回调首屏创建函数。 */
    apps_register();

    /* 直接进入首屏：本工程(app0)不再单独播开机动画 —— 设备开机动画由 Launcher 在上电时
       负责，从 Launcher 启动 app0 时若再播一遍会重复。先建好首屏并刷新一帧，再点亮背光，
       避免 LCD 复位后的白屏闪烁。 */
    sdgoods_ui_home_create_show();
    lv_refr_now(NULL);
    sdgoods_lcd_set_backlight(60);   /* 出厂默认亮度 60%（与 sdgoods_cc.c 的 s_bri_user 一致） */

    /* ⚠️ 这里**不要**调 sdgoods_launcher_boot_check()（2026-09-19 移除，别再加回来）。
     *    它是**启动器宿主**的职责：扫槽 → 以 flash 为准校正 manifest → 清理孤儿 appdata。
     *    app 固件在两种模式下都不该做，而且会真出事：
     *      · MULTI（被启动器装进 ota_N）：manifest 是启动器的簿记对象，app 改写它 = 越权，
     *        还会与 otadata 错位；
     *      · SINGLE（自己就是主机固件）：本机没有「已装槽」⇒ 孤儿清理把**本 app 自己的
     *        appdata 目录**当成孤儿删掉（每次开机删一次）。
     *    平台层已加权限闸门（`deny_unless_host`）兜底：非宿主调用会返回
     *    ESP_ERR_INVALID_STATE 并打一条 ERROR 日志，所以留着也只会刷一条错误日志。
     *    启动器自己的 main.c（launcher_main.c）里有这个调用，那才是正确位置。 */

    sdgoods_app_shell_init();   /* 应用标准框架（共享音量等），须在 sdgoods_audio_init 之后 */

    /* ⚡ 启动耗时优化（2026-11-26）：原来这里调 app_data_store_init()（平台示例：
     *   挂载 appdata FAT + 写一次开机计数）。吧唧自己的数据由 badge_store 直接管理
     *   （ui_badge_start → badge_store_init 里挂载 + 扫目录），与控制中心 Data 页
     *   读的是同一份 FAT，且这里的开机计数没有任何界面或逻辑在读 ⇒ 去掉。
     *   对照实现仍留在 main/app_data_store.c，要用再调。 */
    /* app_data_store_init(); */

    sdgoods_lvgl_loop();      /* 永不返回：sdgoods_power_key_poll + lv_timer_handler + apps_poll */
}
