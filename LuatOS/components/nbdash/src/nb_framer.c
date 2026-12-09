// Copyright (c) 2026 ESP32-NBDASH contributors
// SPDX-License-Identifier: GPL-3.0-only
// Ported from NinebotDash NinebotFrameAccumulator (GPL-3.0-only).

#include "nb_framer.h"

#include <string.h>

#define NB_SYNC0 0x5A
#define NB_SYNC1 0xA5
#define NB_FRAME_OVERHEAD 13
#define NB_MAX_PAYLOAD 242
#define NB_MAX_FRAME (NB_MAX_PAYLOAD + NB_FRAME_OVERHEAD)

void nb_framer_init(nb_framer_t *f)
{
    if (!f) {
        return;
    }
    f->len = 0;
    f->dropped_bytes = 0;
    f->resync_count = 0;
}

void nb_framer_reset(nb_framer_t *f)
{
    if (!f) {
        return;
    }
    f->len = 0;
}

void nb_framer_feed(nb_framer_t *f, const uint8_t *data, size_t n)
{
    if (!f || !data || n == 0) {
        return;
    }

    if (n >= NB_RX_BUF) {
        /* 单次超过整个缓冲：只保留尾部 */
        f->dropped_bytes += (uint32_t)(f->len + n - NB_RX_BUF);
        memcpy(f->buf, data + (n - NB_RX_BUF), NB_RX_BUF);
        f->len = NB_RX_BUF;
        return;
    }

    if (f->len + n > NB_RX_BUF) {
        size_t drop = f->len + n - NB_RX_BUF;
        memmove(f->buf, f->buf + drop, f->len - drop);
        f->len -= drop;
        f->dropped_bytes += (uint32_t)drop;
    }

    memcpy(f->buf + f->len, data, n);
    f->len += n;
}

/* 在缓冲中查找同步头，返回下标；未找到返回 -1 */
static int find_sync(const uint8_t *buf, size_t len)
{
    if (len < 2) {
        return -1;
    }
    for (size_t i = 0; i + 1 < len; i++) {
        if (buf[i] == NB_SYNC0 && buf[i + 1] == NB_SYNC1) {
            return (int)i;
        }
    }
    return -1;
}

int nb_framer_pop(nb_framer_t *f, uint8_t *out, size_t cap)
{
    if (!f || !out || cap < NB_MAX_FRAME) {
        return 0;
    }

    while (f->len >= 3) {
        int sync = find_sync(f->buf, f->len);
        if (sync < 0) {
            /* 无同步头：仅保留可能是半个同步头的尾字节 */
            if (f->buf[f->len - 1] == NB_SYNC0) {
                f->buf[0] = NB_SYNC0;
                f->len = 1;
            } else {
                f->len = 0;
            }
            return 0;
        }
        if (sync > 0) {
            memmove(f->buf, f->buf + sync, f->len - (size_t)sync);
            f->len -= (size_t)sync;
        }
        if (f->len < 3) {
            return 0;
        }

        uint8_t plen = f->buf[2];
        if (plen > NB_MAX_PAYLOAD) {
            /* 假同步头：前移 1 字节重新寻找 */
            memmove(f->buf, f->buf + 1, f->len - 1);
            f->len -= 1;
            f->resync_count++;
            continue;
        }

        size_t total = (size_t)plen + NB_FRAME_OVERHEAD;
        if (f->len < total) {
            return 0; /* 等待余下分片 */
        }

        memcpy(out, f->buf, total);
        memmove(f->buf, f->buf + total, f->len - total);
        f->len -= total;
        return (int)total;
    }
    return 0;
}
