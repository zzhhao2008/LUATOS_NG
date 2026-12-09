// Copyright (c) 2026 ESP32-NBDASH contributors
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include <stdio.h>

#if defined(ESP_PLATFORM)

#include "esp_log.h"

#define NB_LOGI(tag, fmt, ...) ESP_LOGI(tag, fmt, ##__VA_ARGS__)
#define NB_LOGW(tag, fmt, ...) ESP_LOGW(tag, fmt, ##__VA_ARGS__)
#define NB_LOGE(tag, fmt, ...) ESP_LOGE(tag, fmt, ##__VA_ARGS__)

#else /* host 测试 */

#define NB_LOGI(tag, fmt, ...) printf("I/%s: " fmt "\n", tag, ##__VA_ARGS__)
#define NB_LOGW(tag, fmt, ...) printf("W/%s: " fmt "\n", tag, ##__VA_ARGS__)
#define NB_LOGE(tag, fmt, ...) printf("E/%s: " fmt "\n", tag, ##__VA_ARGS__)

#endif

/** 十六进制打印辅助（调试用） */
static inline void nb_hex_dump(char *out, size_t cap, const uint8_t *data, size_t len)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;
    if (!out || cap == 0) {
        return;
    }
    for (size_t i = 0; i < len && o + 3 < cap; i++) {
        if (i) {
            out[o++] = ' ';
        }
        out[o++] = hex[(data[i] >> 4) & 0x0F];
        out[o++] = hex[data[i] & 0x0F];
    }
    out[o] = '\0';
}
