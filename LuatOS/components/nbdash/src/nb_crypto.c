// Copyright (c) 2026 ESP32-NBDASH contributors
// SPDX-License-Identifier: GPL-3.0-only
// Ported from NinebotDash NinebotV2Crypto.swift (GPL-3.0-only).

#include "nb_crypto.h"

#include <string.h>

/* ============================ 常量 ============================ */

static const uint8_t NB_SEED[16] = {
    0x97, 0xCF, 0xB8, 0x02, 0x84, 0x41, 0x43, 0xDE,
    0x56, 0x00, 0x2B, 0x3B, 0x34, 0x78, 0x0A, 0x5D,
};

#define NB_APP_BOARD 0x3E

/* ============================ SHA-1 ============================ */

#define ROL32(x, n) (((x) << (n)) | ((x) >> (32 - (n))))

static void sha1_block(uint32_t h[5], const uint8_t blk[64])
{
    uint32_t w[80];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)blk[i * 4] << 24) | ((uint32_t)blk[i * 4 + 1] << 16) |
               ((uint32_t)blk[i * 4 + 2] << 8) | (uint32_t)blk[i * 4 + 3];
    }
    for (int i = 16; i < 80; i++) {
        w[i] = ROL32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    }

    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20) {
            f = (b & c) | ((~b) & d);
            k = 0x5A827999u;
        } else if (i < 40) {
            f = b ^ c ^ d;
            k = 0x6ED9EBA1u;
        } else if (i < 60) {
            f = (b & c) | (b & d) | (c & d);
            k = 0x8F1BBCDCu;
        } else {
            f = b ^ c ^ d;
            k = 0xCA62C1D6u;
        }
        uint32_t tmp = ROL32(a, 5) + f + e + k + w[i];
        e = d;
        d = c;
        c = ROL32(b, 30);
        b = a;
        a = tmp;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
}

void nb_sha1(const uint8_t *data, size_t len, uint8_t out[20])
{
    uint32_t h[5] = { 0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u };
    size_t i = 0;

    for (; i + 64 <= len; i += 64) {
        sha1_block(h, data + i);
    }

    uint8_t tail[128];
    size_t rem = len - i;
    memset(tail, 0, sizeof(tail));
    if (rem) {
        memcpy(tail, data + i, rem);
    }
    tail[rem] = 0x80;
    size_t tail_len = (rem + 1 + 8 <= 64) ? 64 : 128;

    uint64_t bits = (uint64_t)len * 8u;
    for (int k = 0; k < 8; k++) {
        tail[tail_len - 1 - k] = (uint8_t)(bits >> (8 * k));
    }
    for (size_t off = 0; off < tail_len; off += 64) {
        sha1_block(h, tail + off);
    }

    for (int k = 0; k < 5; k++) {
        out[k * 4 + 0] = (uint8_t)(h[k] >> 24);
        out[k * 4 + 1] = (uint8_t)(h[k] >> 16);
        out[k * 4 + 2] = (uint8_t)(h[k] >> 8);
        out[k * 4 + 3] = (uint8_t)(h[k]);
    }
}

/* ============================ AES-128 ============================ */

static const uint8_t AES_SBOX[256] = {
    0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76,
    0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0, 0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0,
    0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f, 0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15,
    0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07, 0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75,
    0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0, 0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84,
    0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf,
    0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8,
    0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5, 0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2,
    0xcd, 0x0c, 0x13, 0xec, 0x5f, 0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73,
    0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88, 0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb,
    0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c, 0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79,
    0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08,
    0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a,
    0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e, 0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e,
    0xe1, 0xf8, 0x98, 0x11, 0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
    0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68, 0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16,
};

static uint8_t xtime(uint8_t x)
{
    return (uint8_t)((x << 1) ^ ((x & 0x80) ? 0x1B : 0x00));
}

static void aes128_expand(const uint8_t key[16], uint8_t rk[176])
{
    memcpy(rk, key, 16);
    uint8_t rcon = 0x01;

    for (int i = 16; i < 176; i += 4) {
        uint8_t t[4];
        memcpy(t, rk + i - 4, 4);

        if (i % 16 == 0) {
            uint8_t tmp = t[0];
            t[0] = (uint8_t)(AES_SBOX[t[1]] ^ rcon);
            t[1] = AES_SBOX[t[2]];
            t[2] = AES_SBOX[t[3]];
            t[3] = AES_SBOX[tmp];
            rcon = xtime(rcon);
        }
        for (int j = 0; j < 4; j++) {
            rk[i + j] = (uint8_t)(rk[i - 16 + j] ^ t[j]);
        }
    }
}

static void add_round_key(uint8_t s[16], const uint8_t *rk)
{
    for (int i = 0; i < 16; i++) {
        s[i] ^= rk[i];
    }
}

static void sub_bytes(uint8_t s[16])
{
    for (int i = 0; i < 16; i++) {
        s[i] = AES_SBOX[s[i]];
    }
}

static void shift_rows(uint8_t s[16])
{
    uint8_t t;
    /* 第 1 行左移 1 */
    t = s[1]; s[1] = s[5]; s[5] = s[9]; s[9] = s[13]; s[13] = t;
    /* 第 2 行左移 2 */
    t = s[2]; s[2] = s[10]; s[10] = t;
    t = s[6]; s[6] = s[14]; s[14] = t;
    /* 第 3 行左移 3 */
    t = s[15]; s[15] = s[11]; s[11] = s[7]; s[7] = s[3]; s[3] = t;
}

static void mix_columns(uint8_t s[16])
{
    for (int c = 0; c < 4; c++) {
        uint8_t *p = s + c * 4;
        uint8_t a0 = p[0], a1 = p[1], a2 = p[2], a3 = p[3];
        p[0] = (uint8_t)(xtime(a0) ^ xtime(a1) ^ a1 ^ a2 ^ a3);
        p[1] = (uint8_t)(a0 ^ xtime(a1) ^ xtime(a2) ^ a2 ^ a3);
        p[2] = (uint8_t)(a0 ^ a1 ^ xtime(a2) ^ xtime(a3) ^ a3);
        p[3] = (uint8_t)(xtime(a0) ^ a0 ^ a1 ^ a2 ^ xtime(a3));
    }
}

void nb_aes128_encrypt_block(const uint8_t key[16], const uint8_t in[16], uint8_t out[16])
{
    uint8_t rk[176];
    uint8_t s[16];

    aes128_expand(key, rk);
    memcpy(s, in, 16);

    add_round_key(s, rk);
    for (int r = 1; r <= 9; r++) {
        sub_bytes(s);
        shift_rows(s);
        mix_columns(s);
        add_round_key(s, rk + r * 16);
    }
    sub_bytes(s);
    shift_rows(s);
    add_round_key(s, rk + 160);

    memcpy(out, s, 16);
}

/* ============================ 密钥派生 ============================ */

static void pad16(const uint8_t *src, size_t n, uint8_t out[16])
{
    if (!src) {
        memcpy(out, NB_SEED, 16);
        return;
    }
    memset(out, 0, 16);
    memcpy(out, src, n >= 16 ? 16 : n);
}

void nb_derive_key(const uint8_t *a, size_t alen,
                   const uint8_t *b, size_t blen,
                   uint8_t out[16])
{
    uint8_t material[32];
    uint8_t digest[20];

    pad16(a, alen, material);
    pad16(b, blen, material + 16);
    nb_sha1(material, sizeof(material), digest);
    memcpy(out, digest, 16);
}

void nb_name_key16(const char *name, uint8_t out[16])
{
    if (!name) {
        pad16(NULL, 0, out);
        return;
    }
    size_t n = strlen(name);
    const uint8_t *p = (const uint8_t *)name;
    size_t off = (n > 16) ? (n - 16) : 0;
    pad16(p + off, n - off, out);
}

/* ============================ 会话上下文 ============================ */

void nb_cipher_precomm(nb_cipher_t *c, const char *ble_name)
{
    uint8_t name16[16];

    memset(c, 0, sizeof(*c));
    nb_name_key16(ble_name, name16);
    nb_derive_key(name16, 16, NULL, 0, c->key);
}

void nb_cipher_session(nb_cipher_t *c, const uint8_t *key, size_t keylen,
                       const uint8_t *ap16, uint32_t base)
{
    uint8_t k[16];

    nb_derive_key(key, keylen, ap16, 16, k);
    memcpy(c->key, k, 16);
    memcpy(c->ap8, ap16, 8);
    c->tx = base;
    c->rx = base;
}

void nb_cipher_swap_key(nb_cipher_t *c, const uint8_t *key, size_t keylen,
                        const uint8_t *ap16)
{
    uint32_t tx = c->tx, rx = c->rx;
    nb_cipher_session(c, key, keylen, ap16, 0);
    c->tx = tx;
    c->rx = rx;
}

/* ============================ 帧加解密 ============================ */

static void make_nonce(uint8_t nonce[12], uint32_t serial, const uint8_t ap8[8])
{
    nonce[0] = (uint8_t)(serial >> 24);
    nonce[1] = (uint8_t)(serial >> 16);
    nonce[2] = (uint8_t)(serial >> 8);
    nonce[3] = (uint8_t)(serial);
    memcpy(nonce + 4, ap8, 8);
}

static void ctr_xor(const uint8_t key[16], const uint8_t nonce[12],
                    uint8_t *buf, size_t len)
{
    uint8_t cb[16];
    uint8_t ks[16];
    size_t off = 0;
    uint8_t idx = 1;

    while (off < len) {
        cb[0] = 0x01;
        memcpy(cb + 1, nonce, 12);
        cb[13] = 0x00;
        cb[14] = 0x00;
        cb[15] = idx;
        nb_aes128_encrypt_block(key, cb, ks);

        size_t chunk = (len - off < 16) ? (len - off) : 16;
        for (size_t j = 0; j < chunk; j++) {
            buf[off + j] ^= ks[j];
        }
        off += chunk;
        idx++;
    }
}

static void cbc_mac4(const uint8_t key[16], const uint8_t nonce[12],
                     const uint8_t hdr[3], const uint8_t *body, size_t blen,
                     uint8_t mac[4])
{
    uint8_t b0[16];
    uint8_t x[16];
    uint8_t aad[16];
    uint8_t s0[16];
    uint8_t cb[16];

    memset(b0, 0, sizeof(b0));
    b0[0] = 0x59;
    memcpy(b0 + 1, nonce, 12);
    b0[13] = 0x00;
    b0[14] = 0x00;
    b0[15] = (uint8_t)blen;
    nb_aes128_encrypt_block(key, b0, x);

    memset(aad, 0, sizeof(aad));
    aad[0] = hdr[0];
    aad[1] = hdr[1];
    aad[2] = hdr[2];
    for (int i = 0; i < 16; i++) {
        x[i] ^= aad[i];
    }
    nb_aes128_encrypt_block(key, x, x);

    size_t off = 0;
    while (off < blen) {
        size_t chunk = (blen - off < 16) ? (blen - off) : 16;
        for (size_t j = 0; j < chunk; j++) {
            x[j] ^= body[off + j];
        }
        nb_aes128_encrypt_block(key, x, x);
        off += chunk;
    }

    memset(cb, 0, sizeof(cb));
    cb[0] = 0x01;
    memcpy(cb + 1, nonce, 12);
    nb_aes128_encrypt_block(key, cb, s0);

    for (int i = 0; i < 4; i++) {
        mac[i] = (uint8_t)(x[i] ^ s0[i]);
    }
}

static uint16_t inv_sum16(const uint8_t *p, size_t n)
{
    uint16_t sum = 0;
    for (size_t i = 0; i < n; i++) {
        sum = (uint16_t)(sum + p[i]);
    }
    return (uint16_t)(~sum);
}

int nb_frame_build(nb_cipher_t *c, uint8_t dst, uint8_t cmd, uint8_t idx,
                   const uint8_t *payload, uint8_t plen,
                   uint8_t *out, size_t cap)
{
    uint8_t body[4 + NB_MAX_PAYLOAD];
    size_t blen;
    uint32_t serial;

    if (!c || !out) {
        return -1;
    }
    if (plen > NB_MAX_PAYLOAD || (size_t)plen + 13 > cap) {
        return -5;
    }

    body[0] = NB_APP_BOARD;
    body[1] = dst;
    body[2] = cmd;
    body[3] = idx;
    if (plen && payload) {
        memcpy(body + 4, payload, plen);
    }
    blen = (size_t)plen + 4;

    if (c->tx == 0 && c->rx == 0) {
        serial = 0;
    } else {
        serial = (c->tx > c->rx ? c->tx : c->rx) + 1;
    }

    out[0] = 0x5A;
    out[1] = 0xA5;
    out[2] = plen;

    if (serial == 0) {
        uint8_t mask[16];
        uint16_t sum;

        nb_aes128_encrypt_block(c->key, NB_SEED, mask);
        for (size_t i = 0; i < blen; i++) {
            out[3 + i] = (uint8_t)(body[i] ^ mask[i % 16]);
        }
        sum = inv_sum16(body, blen);
        size_t t = 3 + blen;
        out[t + 0] = 0x00;
        out[t + 1] = 0x00;
        out[t + 2] = (uint8_t)(sum & 0xFF);
        out[t + 3] = (uint8_t)(sum >> 8);
        out[t + 4] = 0x00;
        out[t + 5] = 0x00;
        return (int)(plen + 13);
    }

    uint8_t nonce[12];
    uint8_t mac[4];

    make_nonce(nonce, serial, c->ap8);
    memcpy(out + 3, body, blen);
    ctr_xor(c->key, nonce, out + 3, blen);
    cbc_mac4(c->key, nonce, out, body, blen, mac);

    size_t t = 3 + blen;
    memcpy(out + t, mac, 4);
    out[t + 4] = (uint8_t)((serial >> 8) & 0xFF);
    out[t + 5] = (uint8_t)(serial & 0xFF);

    c->tx = serial;
    return (int)(plen + 13);
}

int nb_frame_parse(nb_cipher_t *c, const uint8_t *pkt, size_t n, nb_resp_t *out)
{
    uint8_t body[4 + NB_MAX_PAYLOAD];
    uint8_t nonce[12];
    uint8_t exp[4];
    uint8_t plen;
    size_t blen, tail;
    uint32_t serial;

    if (!c || !pkt || !out) {
        return -1;
    }
    if (n < 13) {
        return -4;
    }
    if (pkt[0] != 0x5A || pkt[1] != 0xA5) {
        return -1;
    }
    plen = pkt[2];
    if (plen > NB_MAX_PAYLOAD || n != (size_t)plen + 13) {
        return -1;
    }

    tail = n - 6;
    blen = (size_t)plen + 4;
    /* 帧内只携带 32 位 serial 的低 16 位；高 16 位由本端 rx 计数推断回绕，
       与 NinebotDash NinebotV2SessionCipher.decryptFrame 一致。
       只取 16 位会在连续会话约 6.5 万帧后回绕失效。 */
    {
        uint32_t low = ((uint32_t)pkt[tail + 4] << 8) | (uint32_t)pkt[tail + 5];
        uint32_t high = c->rx & 0xFFFF0000u;

        if ((low & 0x8000u) == 0 && (c->rx & 0x8000u) != 0) {
            if (high >= 0xFFFF0000u) {
                return -2;      /* serial 已耗尽 */
            }
            high += 0x10000u;
        }
        serial = high | low;
    }

    if (serial == 0) {
        uint8_t mask[16];
        if (c->rx != 0 || c->tx != 0) {
            return -2; /* 已进入加密会话，拒绝明文帧降级 */
        }
        nb_aes128_encrypt_block(c->key, NB_SEED, mask);
        for (size_t i = 0; i < blen; i++) {
            body[i] = (uint8_t)(pkt[3 + i] ^ mask[i % 16]);
        }
        uint16_t rx_sum = (uint16_t)(pkt[tail + 2] | (pkt[tail + 3] << 8));
        if (inv_sum16(body, blen) != rx_sum) {
            return -3;
        }
    } else {
        if (serial <= c->rx) {
            return -2;
        }
        uint8_t mac[4];
        make_nonce(nonce, serial, c->ap8);
        memcpy(body, pkt + 3, blen);
        ctr_xor(c->key, nonce, body, blen);
        cbc_mac4(c->key, nonce, pkt, body, blen, exp);
        memcpy(mac, pkt + tail, 4);
        uint8_t diff = 0;
        for (int i = 0; i < 4; i++) {
            diff |= (uint8_t)(mac[i] ^ exp[i]);
        }
        if (diff != 0) {
            return -3;
        }
        c->rx = serial;
    }

    out->src = body[0];
    out->dst = body[1];
    out->cmd = body[2];
    out->idx = body[3];
    out->len = plen;
    out->serial = serial;
    if (plen) {
        memcpy(out->payload, body + 4, plen);
    }
    return 0;
}

int nb_precomm_parse(const uint8_t *pkt, size_t n, const char *ble_name, uint8_t ble_board,
                     uint8_t ap16[16], uint8_t *sn, uint8_t *sn_len, uint8_t *idx)
{
    nb_cipher_t c;
    nb_resp_t r;
    int rc;

    if (!pkt || !ap16 || !sn || !sn_len || !idx) {
        return -1;
    }
    if (n < 13 || (uint8_t)pkt[2] < 16) {
        return -1;
    }
    /* 与原版 NinebotV2ReadOnlySession 一致: payload 上限 80B（authParam 16B + SN ≤ 64B） */
    if ((uint8_t)pkt[2] > 80) {
        return -1;
    }

    nb_cipher_precomm(&c, ble_name);
    rc = nb_frame_parse(&c, pkt, n, &r);
    if (rc != 0) {
        return rc;
    }
    /* 原版严格校验: 回包必须来自车机 BLE 板(0x04) 且发往 App 板(0x3E) */
    if (r.cmd != 0x5B || r.src != ble_board || r.dst != 0x3E) {
        return -1;
    }

    memcpy(ap16, r.payload, 16);
    uint8_t remain = (uint8_t)(r.len - 16);
    if (remain > 64) {
        remain = 64;
    }
    memcpy(sn, r.payload + 16, remain);
    *sn_len = remain;
    *idx = r.idx;
    return 0;
}
