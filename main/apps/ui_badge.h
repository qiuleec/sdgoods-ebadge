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

/* 「电子吧唧」：手机连热点传图，屏上轮播显示图片 / GIF。
 * 传图服务见 badge_httpd.h，存储见 badge_store.h。 */

void ui_badge_start(void);
void ui_badge_poll(void);
bool ui_badge_is_open(void);
bool ui_badge_back(void);    /* 电源键短按「一级返回」：返回 true = 已消费 */
void ui_badge_close(void);   /* 退出应用：多应用模式回启动器，单应用模式回到本应用 */
