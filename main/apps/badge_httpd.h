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

#include "esp_err.h"

/* badge_httpd —— 手机传图用的「热点 + 网页」服务。
 *
 * 参考官方电子吧唧的做法：设备自己开一个热点，手机连上去访问网页传图。
 * 官方是把 WS 端点写死在 192.168.4.1:666/ws 给微信小程序用；我们换成普通浏览器页面，
 * 不依赖任何 App、不依赖云端，也不会因为官方改协议而失效。
 *
 * ⚠️ 会切换 Wi-Fi 模式为 AP（平台默认是 STA）：调用前请确认没有别的路径正在用 STA。
 *    退出应用时 badge_httpd_stop() 会把模式切回 STA，不改变平台既有行为。 */

#define BADGE_AP_PASS  "sdgoods8"   /* 至少 8 位，WPA2 */

esp_err_t badge_httpd_start(void);
void      badge_httpd_stop(void);
bool      badge_httpd_running(void);

/* 热点 SSID（形如 SDGOODS-BADGE-A1B2）与访问地址。
 *  - AP 模式：http://192.168.4.1/           （手机直连设备热点）
 *  - STA 模式：http://<设备在路由器上的 IP>/ （手机与设备连同一个 Wi-Fi） */
const char *badge_httpd_ssid(void);
const char *badge_httpd_url(void);

/* 当前是否处于 STA（连路由器）模式；STA 状态下 url 是局域网地址。 */
bool badge_httpd_is_sta(void);

/* STA 状态机与设备在路由器上的 IP。
 * state: 0=没配/未启动 1=正在连 2=已连上（有 IP） 3=连失败。
 * ip 在没连上时是空串。UI 要显示「设备当前 IP」就用它，别用固定的 192.168.4.1。 */
int         badge_httpd_sta_state(void);
const char *badge_httpd_sta_ip(void);

/* 每帧调一次（很便宜）：把 netif 里的真实 IP 抄进状态机。
 * 驱动会在 esp_wifi_start() 时用 NVS 里的凭据自动连网，那条 IP_EVENT 可能
 * 早于本应用订阅事件就发完了 —— 只靠事件会永远停在 192.168.4.1。 */
void        badge_httpd_tick(void);

enum { BADGE_HTTPD_REFRESH = 1, BADGE_HTTPD_UPLOAD = 2 };
unsigned badge_httpd_take_changes(void);

/* 保存并连接一台路由器（APSTA：设备热点同时保留）。
 * 网页里配 Wi-Fi 走的就是这条；串口调试命令 'W' 也用它，方便没有手机时验证。
 * 成功后 badge_httpd_url() 变成 http://<设备 IP>/，并把凭据写进 NVS（下次开机自动连）。 */
esp_err_t badge_httpd_wifi_join(const char *ssid, const char *pass);

/* 用 NVS 里保存的凭据重连一次网络（串口调试 'j' 用）。返回 ESP_ERR_NOT_FOUND 表示没配过。 */
esp_err_t badge_httpd_reconnect_saved(void);

/* 设备热点（AP 接口）单独开关。**关热点不等于关服务**：
 * 已连上路由器（STA）时关掉热点，手机走局域网仍然能打开网页传图。
 * 只有在没有 STA 连接时关热点才会被拒绝（那样谁都连不上了）。 */
esp_err_t badge_httpd_set_ap(bool on);
bool      badge_httpd_ap_on(void);
