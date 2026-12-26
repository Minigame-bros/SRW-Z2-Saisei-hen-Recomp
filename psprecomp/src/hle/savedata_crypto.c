/* psprecomp — PSP Savedata encryption/decryption (AES-128 + Chnnlsv + SFO). */

#include "savedata_crypto.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

/* ---- Minimal AES-128 ----------------------------------------------------- */

static const uint8_t sbox[256] = {
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
    0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
    0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
    0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
    0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
    0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
    0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
    0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16
};

static const uint8_t rsbox[256] = {
    0x52,0x09,0x6a,0xd5,0x30,0x36,0xa5,0x38,0xbf,0x40,0xa3,0x9e,0x81,0xf3,0xd7,0xfb,
    0x7c,0xe3,0x39,0x82,0x9b,0x2f,0xff,0x87,0x34,0x8e,0x43,0x44,0xc4,0xde,0xe9,0xcb,
    0x54,0x7b,0x94,0x32,0xa6,0xc2,0x23,0x3d,0xee,0x4c,0x95,0x0b,0x42,0xfa,0xc3,0x4e,
    0x08,0x2e,0xa1,0x66,0x28,0xd9,0x24,0xb2,0x76,0x5b,0xa2,0x49,0x6d,0x8b,0xd1,0x25,
    0x72,0xf8,0xf6,0x64,0x86,0x68,0x98,0x16,0xd4,0xa4,0x5c,0xcc,0x5d,0x65,0xb6,0x92,
    0x6c,0x70,0x48,0x50,0xfd,0xed,0xb9,0xda,0x5e,0x15,0x46,0x57,0xa7,0x8d,0x9d,0x84,
    0x90,0xd8,0xab,0x00,0x8c,0xbc,0xd3,0x0a,0xf7,0xe4,0x58,0x05,0xb8,0xb3,0x45,0x06,
    0xd0,0x2c,0x1e,0x8f,0xca,0x3f,0x0f,0x02,0xc1,0xaf,0xbd,0x03,0x01,0x13,0x8a,0x6b,
    0x3a,0x91,0x11,0x41,0x4f,0x67,0xdc,0xea,0x97,0xf2,0xcf,0xce,0xf0,0xb4,0xe6,0x73,
    0x96,0xac,0x74,0x22,0xe7,0xad,0x35,0x85,0xe2,0xf9,0x37,0xe8,0x1c,0x75,0xdf,0x6e,
    0x47,0xf1,0x1a,0x71,0x1d,0x29,0xc5,0x89,0x6f,0xb7,0x62,0x0e,0xaa,0x18,0xbe,0x1b,
    0xfc,0x56,0x3e,0x4b,0xc6,0xd2,0x79,0x20,0x9a,0xdb,0xc0,0xfe,0x78,0xcd,0x5a,0xf4,
    0x1f,0xdd,0xa8,0x33,0x88,0x07,0xc7,0x31,0xb1,0x12,0x10,0x59,0x27,0x80,0xec,0x5f,
    0x60,0x51,0x7f,0xa9,0x19,0xb5,0x4a,0x0d,0x2d,0xe5,0x7a,0x9f,0x93,0xc9,0x9c,0xef,
    0xa0,0xe0,0x3b,0x4d,0xae,0x2a,0xf5,0xb0,0xc8,0xeb,0xbb,0x3c,0x83,0x53,0x99,0x61,
    0x17,0x2b,0x04,0x7e,0xba,0x77,0xd6,0x26,0xe1,0x69,0x14,0x63,0x55,0x21,0x0c,0x7d
};

static const uint8_t rcon[11] = {
    0x8d, 0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1b, 0x36
};

typedef struct {
    uint8_t rk[176];
} aes128_ctx;

static uint8_t xtime(uint8_t x) {
    return (uint8_t)((x << 1) ^ (((x >> 7) & 1) * 0x1b));
}

static uint8_t gf_mul(uint8_t x, uint8_t y) {
    uint8_t r = 0;
    for (int i = 0; i < 8; i++) {
        if (y & 1) r ^= x;
        x = xtime(x);
        y >>= 1;
    }
    return r;
}

static void aes128_init(aes128_ctx *ctx, const uint8_t key[16]) {
    memcpy(ctx->rk, key, 16);
    for (int i = 4; i < 44; i++) {
        uint8_t t[4];
        memcpy(t, &ctx->rk[(i - 1) * 4], 4);
        if (i % 4 == 0) {
            uint8_t k = t[0];
            t[0] = (uint8_t)(sbox[t[1]] ^ rcon[i / 4]);
            t[1] = sbox[t[2]];
            t[2] = sbox[t[3]];
            t[3] = sbox[k];
        }
        for (int j = 0; j < 4; j++) {
            ctx->rk[i * 4 + j] = (uint8_t)(ctx->rk[(i - 4) * 4 + j] ^ t[j]);
        }
    }
}

static void add_round_key(uint8_t s[16], const uint8_t *rk) {
    for (int i = 0; i < 16; i++) s[i] ^= rk[i];
}

static void aes128_encrypt_block(const aes128_ctx *ctx, uint8_t s[16]) {
    add_round_key(s, ctx->rk);
    for (int round = 1; round <= 10; round++) {
        for (int i = 0; i < 16; i++) s[i] = sbox[s[i]];
        uint8_t t;
        t = s[1]; s[1] = s[5]; s[5] = s[9]; s[9] = s[13]; s[13] = t;
        t = s[2]; s[2] = s[10]; s[10] = t;
        t = s[6]; s[6] = s[14]; s[14] = t;
        t = s[15]; s[15] = s[11]; s[11] = s[7]; s[7] = s[3]; s[3] = t;
        if (round < 10) {
            for (int c = 0; c < 4; c++) {
                uint8_t *col = &s[c * 4];
                uint8_t a = col[0], b = col[1], cc = col[2], d = col[3];
                uint8_t u = (uint8_t)(a ^ b ^ cc ^ d);
                col[0] ^= (uint8_t)(u ^ xtime((uint8_t)(a ^ b)));
                col[1] ^= (uint8_t)(u ^ xtime((uint8_t)(b ^ cc)));
                col[2] ^= (uint8_t)(u ^ xtime((uint8_t)(cc ^ d)));
                col[3] ^= (uint8_t)(u ^ xtime((uint8_t)(d ^ a)));
            }
        }
        add_round_key(s, ctx->rk + round * 16);
    }
}

static void aes128_decrypt_block(const aes128_ctx *ctx, uint8_t s[16]) {
    add_round_key(s, ctx->rk + 160);
    for (int round = 9; round >= 0; round--) {
        uint8_t t;
        t = s[13]; s[13] = s[9]; s[9] = s[5]; s[5] = s[1]; s[1] = t;
        t = s[2]; s[2] = s[10]; s[10] = t;
        t = s[6]; s[6] = s[14]; s[14] = t;
        t = s[3]; s[3] = s[7]; s[7] = s[11]; s[11] = s[15]; s[15] = t;
        for (int i = 0; i < 16; i++) s[i] = rsbox[s[i]];
        add_round_key(s, ctx->rk + round * 16);
        if (round > 0) {
            for (int c = 0; c < 4; c++) {
                uint8_t *col = &s[c * 4];
                uint8_t a = col[0], b = col[1], cc = col[2], d = col[3];
                col[0] = (uint8_t)(gf_mul(a, 0x0e) ^ gf_mul(b, 0x0b) ^ gf_mul(cc, 0x0d) ^ gf_mul(d, 0x09));
                col[1] = (uint8_t)(gf_mul(a, 0x09) ^ gf_mul(b, 0x0e) ^ gf_mul(cc, 0x0b) ^ gf_mul(d, 0x0d));
                col[2] = (uint8_t)(gf_mul(a, 0x0d) ^ gf_mul(b, 0x09) ^ gf_mul(cc, 0x0e) ^ gf_mul(d, 0x0b));
                col[3] = (uint8_t)(gf_mul(a, 0x0b) ^ gf_mul(b, 0x0d) ^ gf_mul(cc, 0x09) ^ gf_mul(d, 0x0e));
            }
        }
    }
}

static void memxor(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; i++) d[i] ^= s[i];
}

static void aes128_cbc_iv0_encrypt(const uint8_t key[16], const uint8_t *in,
                                   uint8_t *out, int len) {
    aes128_ctx ctx;
    aes128_init(&ctx, key);
    uint8_t iv[16] = {0};
    for (int off = 0; off < len; off += 16) {
        uint8_t blk[16];
        memcpy(blk, in + off, 16);
        memxor(blk, iv, 16);
        aes128_encrypt_block(&ctx, blk);
        memcpy(out + off, blk, 16);
        memcpy(iv, blk, 16);
    }
}

static void aes128_cbc_iv0_decrypt(const uint8_t key[16], const uint8_t *in,
                                   uint8_t *out, int len) {
    aes128_ctx ctx;
    aes128_init(&ctx, key);
    uint8_t iv[16] = {0};
    for (int off = 0; off < len; off += 16) {
        uint8_t cblk[16], pblk[16];
        memcpy(cblk, in + off, 16);
        memcpy(pblk, cblk, 16);
        aes128_decrypt_block(&ctx, pblk);
        memxor(pblk, iv, 16);
        memcpy(out + off, pblk, 16);
        memcpy(iv, cblk, 16);
    }
}

/* ---- Kirk keys for sceChnnlsv -------------------------------------------- */

static const uint8_t *kirk_get_key(int id) {
    static const uint8_t k3[16]   = {0x98,0x02,0xC4,0xE6,0xEC,0x9E,0x9E,0x2F,0xFC,0x63,0x4C,0xE4,0x2F,0xBB,0x46,0x68};
    static const uint8_t k4[16]   = {0x99,0x24,0x4C,0xD2,0x58,0xF5,0x1B,0xCB,0xB0,0x61,0x9C,0xA7,0x38,0x30,0x07,0x5F};
    static const uint8_t k5[16]   = {0x02,0x25,0xD7,0xBA,0x63,0xEC,0xB9,0x4A,0x9D,0x23,0x76,0x01,0xB3,0xF6,0xAC,0x17};
    static const uint8_t k12[16]  = {0x84,0x85,0xC8,0x48,0x75,0x08,0x43,0xBC,0x9B,0x9A,0xEC,0xA7,0x9C,0x7F,0x60,0x18};
    static const uint8_t k13[16]  = {0xB5,0xB1,0x6E,0xDE,0x23,0xA9,0x7B,0x0E,0xA1,0x7C,0xDB,0xA2,0xDC,0xDE,0xC4,0x6E};
    static const uint8_t k14[16]  = {0xC8,0x71,0xFD,0xB3,0xBC,0xC5,0xD2,0xF2,0xE2,0xD7,0x72,0x9D,0xDF,0x82,0x68,0x82};
    static const uint8_t k16[16]  = {0x32,0x29,0x5B,0xD5,0xEA,0xF7,0xA3,0x42,0x16,0xC8,0x8E,0x48,0xFF,0x50,0xD3,0x71};
    static const uint8_t k17[16]  = {0x46,0xF2,0x5E,0x8E,0x4D,0x2A,0xA5,0x40,0x73,0x0B,0xC4,0x6E,0x47,0xEE,0x6F,0x0A};
    static const uint8_t k18[16]  = {0x5D,0xC7,0x11,0x39,0xD0,0x19,0x38,0xBC,0x02,0x7F,0xDD,0xDC,0xB0,0x83,0x7D,0x9D};
    static const uint8_t k83[16]  = {0xAF,0xFE,0x8E,0xB1,0x3D,0xD1,0x7E,0xD8,0x0A,0x61,0x24,0x1C,0x95,0x92,0x56,0xB6};
    static const uint8_t k87[16]  = {0x1C,0x9B,0xC4,0x90,0xE3,0x06,0x64,0x81,0xFA,0x59,0xFD,0xB6,0x00,0xBB,0x28,0x70};
    static const uint8_t k100[16] = {0x03,0xB3,0x02,0xE8,0x5F,0xF3,0x81,0xB1,0x3B,0x8D,0xAA,0x2A,0x90,0xFF,0x5E,0x61};
    switch (id) {
    case 3:   return k3;
    case 4:   return k4;
    case 5:   return k5;
    case 12:  return k12;
    case 13:  return k13;
    case 14:  return k14;
    case 16:  return k16;
    case 17:  return k17;
    case 18:  return k18;
    case 83:  return k83;
    case 87:  return k87;
    case 100: return k100;
    default:  return NULL;
    }
}

/* ---- sceChnnlsv port ----------------------------------------------------- */

static const uint8_t hash198C[16] = {0xFA,0xAA,0x50,0xEC,0x2F,0xDE,0x54,0x93,0xAD,0x14,0xB2,0xCE,0xA5,0x30,0x05,0xDF};
static const uint8_t hash19BC[16] = {0xCB,0x15,0xF4,0x07,0xF9,0x6A,0x52,0x3C,0x04,0xB9,0xB2,0xEE,0x5C,0x53,0xFA,0x86};
static const uint8_t key19CC[16]  = {0x70,0x44,0xA3,0xAE,0xEF,0x5D,0xA5,0xF2,0x85,0x7F,0xF2,0xD6,0x94,0xF5,0x36,0x3B};
static const uint8_t key19DC[16]  = {0xEC,0x6D,0x29,0x59,0x26,0x35,0xA5,0x7F,0x97,0x2A,0x0D,0xBC,0xA3,0x26,0x33,0x00};
static const uint8_t key199C[16]  = {0x36,0xA5,0x3E,0xAC,0xC5,0x26,0x9E,0xA3,0x83,0xD9,0xEC,0x25,0x6C,0x48,0x48,0x72};
static const uint8_t key19AC[16]  = {0xD8,0xC0,0xB0,0xF3,0x3E,0x6B,0x76,0x85,0xFD,0xFB,0x4D,0x7D,0x45,0x1E,0x92,0x03};

typedef struct {
    int mode;
    uint8_t result[16];
    uint8_t key[16];
    int key_len;
} sd_ctx1;

typedef struct {
    int mode;
    int unkn;
    uint8_t crypted[16];
} sd_ctx2;

static int num_from_mode(int mode) {
    switch (mode) {
    case 1: return 3;
    case 2: return 5;
    case 3: return 12;
    case 4: return 13;
    case 6: return 17;
    default: return 16;
    }
}

static int num_from_mode2(int mode) {
    if (mode == 1) return 4;
    if (mode == 3) return 14;
    return 18;
}

static int type_from_mode(int mode) {
    if (mode == 1 || mode == 2) return 83;
    if (mode == 3 || mode == 4) return 87;
    return 100;
}

static int kirk_send_cmd(uint8_t *buf, int len, int key_id, int encrypt) {
    const uint8_t *k = kirk_get_key(key_id);
    if (!k) return -257;
    if (encrypt) {
        aes128_cbc_iv0_encrypt(k, buf + 20, buf + 20, len);
    } else {
        aes128_cbc_iv0_decrypt(k, buf + 20, buf, len);
    }
    return 0;
}

static void sd_mac_init(sd_ctx1 *ctx, int mode) {
    ctx->mode = mode;
    memset(ctx->result, 0, 16);
    memset(ctx->key, 0, 16);
    ctx->key_len = 0;
}

static int sd_mac_block(uint8_t *buf, int size, uint8_t *result, int num) {
    memxor(buf + 20, result, 16);
    int res = kirk_send_cmd(buf, size, num, 1);
    if (res) return res;
    memcpy(result, buf + size + 4, 16);
    return 0;
}

static int sd_mac_update(sd_ctx1 *ctx, const uint8_t *data, int length) {
    if (ctx->key_len < 0 || ctx->key_len >= 17) return -1026;
    if (ctx->key_len + length < 17) {
        memcpy(ctx->key + ctx->key_len, data, (size_t)length);
        ctx->key_len += length;
        return 0;
    }
    int num = num_from_mode(ctx->mode);
    uint8_t buf[20 + 2048];
    uint8_t *p = buf + 20;
    memset(p, 0, 2048);
    memcpy(p, ctx->key, (size_t)ctx->key_len);

    int len = (ctx->key_len + length) & 0xF;
    if (len == 0) len = 16;

    int new_size = ctx->key_len;
    ctx->key_len = len;
    int diff = length - len;
    memcpy(ctx->key, data + diff, (size_t)len);

    for (int i = 0; i < diff; i++) {
        if (new_size == 2048) {
            int res = sd_mac_block(buf, 2048, ctx->result, num);
            if (res) return res;
            new_size = 0;
        }
        p[new_size++] = data[i];
    }
    if (new_size > 0) {
        int res = sd_mac_block(buf, new_size, ctx->result, num);
        if (res) return res;
    }
    return 0;
}

static int sd_mac_final(sd_ctx1 *ctx, uint8_t *out_hash, const uint8_t *in_key) {
    if (ctx->key_len < 0 || ctx->key_len >= 17) return -1026;
    int num = num_from_mode(ctx->mode);
    uint8_t buf[20 + 16];
    memset(buf, 0, sizeof(buf));

    int res = kirk_send_cmd(buf, 16, num, 1);
    if (res) return res;

    uint8_t data1[16], data2[16];
    memcpy(data1, buf + 20, 16);

    int tmp1 = (data1[0] & 0x80) ? 135 : 0;
    for (int i = 0; i < 15; i++) {
        data1[i] = (uint8_t)((data1[i] << 1) | (data1[i + 1] >> 7));
    }
    data1[15] = (uint8_t)((data1[15] << 1) ^ tmp1);

    if (ctx->key_len < 16) {
        tmp1 = ((int8_t)data1[0] < 0) ? 135 : 0;
        for (int i = 0; i < 15; i++) {
            data1[i] = (uint8_t)((data1[i] << 1) | (data1[i + 1] >> 7));
        }
        data1[15] = (uint8_t)((data1[15] << 1) ^ tmp1);

        ctx->key[ctx->key_len] = 0x80;
        if (ctx->key_len + 1 < 16) {
            memset(ctx->key + ctx->key_len + 1, 0, (size_t)(15 - ctx->key_len));
        }
    }

    memxor(ctx->key, data1, 16);
    memcpy(buf + 20, ctx->key, 16);
    memcpy(data2, ctx->result, 16);

    res = sd_mac_block(buf, 16, data2, num);
    if (res) return res;

    if (ctx->mode == 3 || ctx->mode == 4) memxor(data2, hash198C, 16);
    else if (ctx->mode == 5 || ctx->mode == 6) memxor(data2, hash19BC, 16);

    if (in_key) {
        memxor(data2, in_key, 16);
        memcpy(buf + 20, data2, 16);
        res = kirk_send_cmd(buf, 16, num, 1);
        if (res) return res;
        memcpy(data2, buf + 20, 16);
    }

    memcpy(out_hash, data2, 16);
    sd_mac_init(ctx, 0);
    return 0;
}

static void fill_random_iv(uint8_t out[16]) {
    uint32_t seed = (uint32_t)time(NULL);
#ifdef _WIN32
    seed ^= GetTickCount();
#endif
    for (int i = 0; i < 16; i++) {
        seed = seed * 1664525u + 1013904223u;
        out[i] = (uint8_t)(seed >> 24);
    }
}

static int sd_cipher_init(sd_ctx2 *ctx2, int mode, int dir, uint8_t *iv_data,
                          const uint8_t *cryptkey) {
    ctx2->mode = mode;
    ctx2->unkn = 1;
    if (dir == 2) {
        memcpy(ctx2->crypted, iv_data, 16);
        if (cryptkey) memxor(ctx2->crypted, cryptkey, 16);
        return 0;
    }

    uint8_t kirk_buf[36];
    memset(kirk_buf, 0, sizeof(kirk_buf));
    fill_random_iv(kirk_buf + 20);
    memset(kirk_buf + 32, 0, 4);

    int type = type_from_mode(mode);
    if (type == 87) memxor(kirk_buf + 20, key199C, 16);
    else if (type == 100) memxor(kirk_buf + 20, key19CC, 16);

    int res = kirk_send_cmd(kirk_buf, 16, num_from_mode2(mode), 1);
    if (res) return res;

    if (type == 87) memxor(kirk_buf + 20, key19AC, 16);
    else if (type == 100) memxor(kirk_buf + 20, key19DC, 16);

    memcpy(ctx2->crypted, kirk_buf + 20, 16);
    memcpy(iv_data, kirk_buf + 20, 16);
    if (cryptkey) memxor(ctx2->crypted, cryptkey, 16);
    return 0;
}

static int sd_cipher_chunk(uint8_t *kirk_buf, uint8_t *data, int aligned_len,
                           const uint8_t *seed, int *unkn, int mode) {
    memcpy(kirk_buf + 20, seed, 16);
    int type = type_from_mode(mode);
    if (type == 87) memxor(kirk_buf + 20, key19AC, 16);
    else if (type == 100) memxor(kirk_buf + 20, key19DC, 16);

    int res = kirk_send_cmd(kirk_buf, 16, num_from_mode2(mode), 0);
    if (res) return res;

    if (type == 87) memxor(kirk_buf, key199C, 16);
    else if (type == 100) memxor(kirk_buf, key19CC, 16);

    uint8_t sp0[16], sp16[16];
    memcpy(sp16, kirk_buf, 16);
    if (*unkn == 1) {
        memset(sp0, 0, 16);
    } else {
        memcpy(sp0, sp16, 12);
        uint32_t prev = (uint32_t)(*unkn - 1);
        memcpy(sp0 + 12, &prev, 4);
    }

    for (int i = 20; i < aligned_len + 20; i += 16) {
        memcpy(kirk_buf + i, sp16, 12);
        uint32_t cur = (uint32_t)(*unkn);
        memcpy(kirk_buf + i + 12, &cur, 4);
        (*unkn)++;
    }

    uint8_t next_xor[16];
    memcpy(next_xor, kirk_buf + aligned_len + 4, 16);
    res = kirk_send_cmd(kirk_buf, aligned_len, type, 0);
    if (res) return res;

    memxor(kirk_buf, sp0, 16);
    (void)next_xor;
    if (aligned_len > 0) memxor(data, kirk_buf, (size_t)aligned_len);
    return 0;
}

static int sd_cipher_update(sd_ctx2 *ctx, uint8_t *data, int aligned_len) {
    if (aligned_len == 0) return 0;
    if ((aligned_len & 0xF) != 0) return -1025;
    uint8_t kirk_buf[20 + 2048];
    int i = 0;
    while (aligned_len >= 2048) {
        int res = sd_cipher_chunk(kirk_buf, data + i, 2048, ctx->crypted,
                                  &ctx->unkn, ctx->mode);
        if (res) return res;
        i += 2048;
        aligned_len -= 2048;
    }
    if (aligned_len > 0) {
        return sd_cipher_chunk(kirk_buf, data + i, aligned_len, ctx->crypted,
                               &ctx->unkn, ctx->mode);
    }
    return 0;
}

/* ---- Public Savedata Crypto API ------------------------------------------ */

int psp_sd_determine_mode(uint32_t param_size, uint32_t secure_version,
                          const uint8_t key[16]) {
    if (param_size < 1536) return 1;
    int has_key = 0;
    if (key) {
        for (int i = 0; i < 16; i++) {
            if (key[i] != 0) { has_key = 1; break; }
        }
    }
    if (!has_key || secure_version == 1) return 1;
    if (secure_version == 2) return 3;
    return 5;
}

int psp_sd_decrypt_buffer(int mode, uint8_t *buf, size_t file_size,
                          const uint8_t key[16], const uint8_t expected_hash[16],
                          size_t *out_len) {
    if (file_size <= 16) return -1;
    size_t data_len = file_size - 16;
    size_t aligned_len = (data_len + 15u) & ~15u;
    const uint8_t *use_key = (mode > 1) ? key : NULL;

    uint8_t *work = buf;
    uint8_t *alloc_buf = NULL;
    if (aligned_len > data_len) {
        alloc_buf = (uint8_t *)calloc(1, 16u + aligned_len);
        if (!alloc_buf) return -2;
        memcpy(alloc_buf, buf, file_size);
        work = alloc_buf;
    }

    sd_ctx1 ctx1;
    sd_ctx2 ctx2;
    sd_mac_init(&ctx1, mode);
    if (sd_cipher_init(&ctx2, mode, 2, work, use_key) < 0) {
        free(alloc_buf);
        return -3;
    }
    if (sd_mac_update(&ctx1, work, 16) < 0) {
        free(alloc_buf);
        return -4;
    }
    if (sd_mac_update(&ctx1, work + 16, (int)aligned_len) < 0) {
        free(alloc_buf);
        return -5;
    }

    if (expected_hash) {
        uint8_t hash[16];
        if (sd_mac_final(&ctx1, hash, use_key) < 0) {
            free(alloc_buf);
            return -7;
        }
        if (memcmp(hash, expected_hash, 16) != 0) {
            free(alloc_buf);
            return -8;
        }
    }

    if (sd_cipher_update(&ctx2, work + 16, (int)aligned_len) < 0) {
        free(alloc_buf);
        return -6;
    }

    memmove(buf, work + 16, data_len);
    free(alloc_buf);
    *out_len = data_len;
    return 0;
}

int psp_sd_encrypt_buffer(int mode, const uint8_t *plaintext, size_t data_len,
                          const uint8_t key[16], uint8_t **out_buf,
                          size_t *out_len, uint8_t out_hash[16]) {
    size_t aligned_len = (data_len + 15u) & ~15u;
    uint8_t *buf = (uint8_t *)calloc(1, aligned_len + 16u);
    if (!buf) return -1;

    memcpy(buf + 16, plaintext, data_len);
    const uint8_t *use_key = (mode > 1) ? key : NULL;

    sd_ctx1 ctx1;
    sd_ctx2 ctx2;
    if (sd_cipher_init(&ctx2, mode, 1, buf, use_key) < 0) {
        free(buf);
        return -2;
    }
    sd_mac_init(&ctx1, mode);
    if (sd_mac_update(&ctx1, buf, 16) < 0 ||
        sd_cipher_update(&ctx2, buf + 16, (int)aligned_len) < 0) {
        free(buf);
        return -3;
    }
    if (aligned_len > data_len) {
        memset(buf + 16 + data_len, 0, aligned_len - data_len);
    }
    if (sd_mac_update(&ctx1, buf + 16, (int)aligned_len) < 0 ||
        sd_mac_final(&ctx1, out_hash, use_key) < 0) {
        free(buf);
        return -4;
    }

    *out_buf = buf;
    *out_len = aligned_len + 16u;
    return 0;
}

/* ---- PARAM.SFO helpers --------------------------------------------------- */

static uint16_t rd16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wr16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static int sfo_find_entry(const uint8_t *sfo, size_t sfo_len, const char *name,
                          uint32_t *out_off, uint32_t *out_len,
                          uint32_t *out_maxlen) {
    if (sfo_len < 20 || rd32(sfo) != 0x46535000u) return -1;
    uint32_t key_tbl = rd32(sfo + 8);
    uint32_t data_tbl = rd32(sfo + 12);
    uint32_t count = rd32(sfo + 16);
    if (20u + count * 16u > sfo_len) return -1;

    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *ent = sfo + 20u + i * 16u;
        uint32_t k_off = key_tbl + rd16(ent + 0);
        if (k_off >= sfo_len) continue;
        if (strcmp((const char *)(sfo + k_off), name) == 0) {
            uint32_t d_len = rd32(ent + 4);
            uint32_t d_max = rd32(ent + 8);
            uint32_t d_off = data_tbl + rd32(ent + 12);
            if (d_off + d_max > sfo_len) return -1;
            *out_off = d_off;
            *out_len = d_len;
            if (out_maxlen) *out_maxlen = d_max;
            return 0;
        }
    }
    return -1;
}

int psp_sfo_read_crypto_info(const char *sfo_path, const char *file_name,
                             int *out_mode, uint8_t out_hash[16]) {
    FILE *f = fopen(sfo_path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 20 || sz > 1024 * 1024) {
        fclose(f);
        return -1;
    }
    uint8_t *sfo = (uint8_t *)malloc((size_t)sz);
    if (!sfo) {
        fclose(f);
        return -1;
    }
    size_t got = fread(sfo, 1, (size_t)sz, f);
    fclose(f);

    uint32_t p_off = 0, p_len = 0, p_max = 0;
    if (sfo_find_entry(sfo, got, "SAVEDATA_PARAMS", &p_off, &p_len, &p_max) == 0 &&
        p_max >= 128) {
        uint8_t flags = sfo[p_off];
        if (flags & 0x40) *out_mode = 5;
        else if (flags & 0x20) *out_mode = 3;
        else *out_mode = 1;
    }

    int hash_ok = -1;
    uint32_t fl_off = 0, fl_len = 0, fl_max = 0;
    if (file_name &&
        sfo_find_entry(sfo, got, "SAVEDATA_FILE_LIST", &fl_off, &fl_len, &fl_max) == 0) {
        for (uint32_t i = 0; i + 32 <= fl_max; i += 32) {
            const char *fn = (const char *)(sfo + fl_off + i);
            if (fn[0] == '\0') break;
            if (strcmp(fn, file_name) == 0) {
                memcpy(out_hash, sfo + fl_off + i + 13, 16);
                hash_ok = 0;
                break;
            }
        }
    }

    free(sfo);
    return hash_ok;
}

static void sfo_copy_str(const uint8_t *sfo, size_t sfo_len, const char *key,
                         char *dst, size_t cap) {
    if (!dst || cap == 0) return;
    dst[0] = '\0';
    uint32_t off = 0, len = 0, maxlen = 0;
    if (sfo_find_entry(sfo, sfo_len, key, &off, &len, &maxlen) != 0) return;
    size_t n = len < cap ? len : cap - 1;
    memcpy(dst, sfo + off, n);
    dst[n] = '\0';
}

int psp_sfo_read_metadata(const char *sfo_path, char *title, size_t title_cap,
                          char *sd_title, size_t sd_title_cap,
                          char *detail, size_t detail_cap,
                          int *out_crypt_mode) {
    if (title && title_cap) title[0] = '\0';
    if (sd_title && sd_title_cap) sd_title[0] = '\0';
    if (detail && detail_cap) detail[0] = '\0';
    if (out_crypt_mode) *out_crypt_mode = 0;

    FILE *f = fopen(sfo_path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 20 || sz > 1024 * 1024) {
        fclose(f);
        return -1;
    }
    uint8_t *sfo = (uint8_t *)malloc((size_t)sz);
    if (!sfo) {
        fclose(f);
        return -1;
    }
    size_t got = fread(sfo, 1, (size_t)sz, f);
    fclose(f);

    if (rd32(sfo) != 0x46535000u) {
        free(sfo);
        return -1;
    }

    sfo_copy_str(sfo, got, "TITLE", title, title_cap);
    sfo_copy_str(sfo, got, "SAVEDATA_TITLE", sd_title, sd_title_cap);
    sfo_copy_str(sfo, got, "SAVEDATA_DETAIL", detail, detail_cap);

    if (out_crypt_mode) {
        uint32_t p_off = 0, p_len = 0, p_max = 0;
        if (sfo_find_entry(sfo, got, "SAVEDATA_PARAMS", &p_off, &p_len, &p_max) == 0 &&
            p_max >= 128) {
            uint8_t flags = sfo[p_off];
            if (flags & 0x40) *out_crypt_mode = 5;
            else if (flags & 0x20) *out_crypt_mode = 3;
            else if (flags & 0x01) *out_crypt_mode = 1;
        }
    }

    free(sfo);
    return 0;
}

static int sfo_build_hash(uint8_t out[16], const uint8_t *data, size_t aligned,
                          int mode) {
    sd_ctx1 ctx1;
    sd_mac_init(&ctx1, mode);
    if (sd_mac_update(&ctx1, data, (int)aligned) < 0) return -1;
    if (sd_mac_final(&ctx1, out, NULL) < 0) return -2;
    return 0;
}

static uint8_t *create_minimal_sfo(const char *dir_name, const char *title,
                                   const char *savedata_title,
                                   const char *detail, uint8_t parental_level,
                                   size_t *out_size) {
    static const char *keys[8] = {
        "CATEGORY", "PARENTAL_LEVEL", "SAVEDATA_DETAIL", "SAVEDATA_DIRECTORY",
        "SAVEDATA_FILE_LIST", "SAVEDATA_PARAMS", "SAVEDATA_TITLE", "TITLE"
    };
    const uint16_t fmts[8] = {0x0204, 0x0404, 0x0204, 0x0204, 0x0004, 0x0004, 0x0204, 0x0204};
    const uint32_t maxs[8] = {4, 4, 1024, 64, 3168, 128, 128, 128};

    uint32_t key_tbl_off = 20 + 8 * 16;
    uint32_t key_pos = 0;
    uint16_t key_offs[8];
    for (int i = 0; i < 8; i++) {
        key_offs[i] = (uint16_t)key_pos;
        key_pos += (uint32_t)strlen(keys[i]) + 1u;
    }
    uint32_t data_tbl_off = (key_tbl_off + key_pos + 3u) & ~3u;
    uint32_t data_pos = 0;
    uint32_t data_offs[8];
    for (int i = 0; i < 8; i++) {
        data_offs[i] = data_pos;
        data_pos += maxs[i];
    }

    size_t total = (size_t)(data_tbl_off + data_pos);
    size_t aligned = (total + 15u) & ~15u;
    uint8_t *sfo = (uint8_t *)calloc(1, aligned);
    if (!sfo) return NULL;

    wr32(sfo + 0, 0x46535000u);
    wr32(sfo + 4, 0x00000101u);
    wr32(sfo + 8, key_tbl_off);
    wr32(sfo + 12, data_tbl_off);
    wr32(sfo + 16, 8);

    const char *strs[8] = {"MS", NULL, detail, dir_name, NULL, NULL, savedata_title, title};
    for (int i = 0; i < 8; i++) {
        uint8_t *ent = sfo + 20 + i * 16;
        uint32_t dlen = maxs[i];
        if (fmts[i] == 0x0204) {
            const char *s = strs[i] ? strs[i] : "";
            size_t sl = strlen(s);
            if (sl >= maxs[i]) sl = maxs[i] - 1;
            memcpy(sfo + data_tbl_off + data_offs[i], s, sl);
            dlen = (uint32_t)(sl + 1);
        } else if (fmts[i] == 0x0404) {
            wr32(sfo + data_tbl_off + data_offs[i], (uint32_t)parental_level);
        }
        wr16(ent + 0, key_offs[i]);
        wr16(ent + 2, fmts[i]);
        wr32(ent + 4, dlen);
        wr32(ent + 8, maxs[i]);
        wr32(ent + 12, data_offs[i]);
        memcpy(sfo + key_tbl_off + key_offs[i], keys[i], strlen(keys[i]) + 1);
    }

    *out_size = total;
    return sfo;
}

static void sfo_update_str(uint8_t *sfo, size_t sfo_len, const char *name,
                           const char *val) {
    if (!val || val[0] == '\0') return;
    if (sfo_len < 20 || rd32(sfo) != 0x46535000u) return;
    uint32_t key_tbl = rd32(sfo + 8);
    uint32_t data_tbl = rd32(sfo + 12);
    uint32_t count = rd32(sfo + 16);
    if (20u + count * 16u > sfo_len) return;

    for (uint32_t i = 0; i < count; i++) {
        uint8_t *ent = sfo + 20u + i * 16u;
        uint32_t k_off = key_tbl + rd16(ent + 0);
        if (k_off >= sfo_len) continue;
        if (strcmp((const char *)(sfo + k_off), name) == 0) {
            uint32_t d_max = rd32(ent + 8);
            uint32_t d_off = data_tbl + rd32(ent + 12);
            if (d_max == 0 || d_off + d_max > sfo_len) return;
            size_t sl = strlen(val);
            if (sl >= d_max) sl = d_max - 1;
            memset(sfo + d_off, 0, d_max);
            memcpy(sfo + d_off, val, sl);
            wr32(ent + 4, (uint32_t)(sl + 1));
            return;
        }
    }
}

int psp_sfo_write_or_update(const char *sfo_path, const char *dir_name,
                            const char *title, const char *savedata_title,
                            const char *detail, uint8_t parental_level,
                            const char *file_name, const uint8_t file_hash[16],
                            int crypt_mode) {
    uint8_t *sfo = NULL;
    size_t sfo_len = 0;
    int existed = 0;

    FILE *f = fopen(sfo_path, "rb");
    if (f) {
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (sz > 20 && sz <= 1024 * 1024) {
            size_t aligned = ((size_t)sz + 15u) & ~15u;
            sfo = (uint8_t *)calloc(1, aligned);
            if (sfo) {
                sfo_len = fread(sfo, 1, (size_t)sz, f);
                existed = 1;
            }
        }
        fclose(f);
    }

    if (!sfo || sfo_len < 20 || rd32(sfo) != 0x46535000u) {
        free(sfo);
        existed = 0;
        sfo = create_minimal_sfo(dir_name, title, savedata_title, detail,
                                 parental_level, &sfo_len);
        if (!sfo) return -1;
    }

    if (existed) {
        sfo_update_str(sfo, sfo_len, "TITLE", title);
        sfo_update_str(sfo, sfo_len, "SAVEDATA_TITLE", savedata_title);
        sfo_update_str(sfo, sfo_len, "SAVEDATA_DETAIL", detail);
        sfo_update_str(sfo, sfo_len, "SAVEDATA_DIRECTORY", dir_name);
    }

    uint32_t fl_off = 0, fl_len = 0, fl_max = 0;
    if (file_name && file_hash &&
        sfo_find_entry(sfo, sfo_len, "SAVEDATA_FILE_LIST", &fl_off, &fl_len, &fl_max) == 0) {
        uint32_t slot = UINT32_MAX;
        for (uint32_t i = 0; i + 32 <= fl_max; i += 32) {
            const char *fn = (const char *)(sfo + fl_off + i);
            if (fn[0] == '\0' || strcmp(fn, file_name) == 0) {
                slot = fl_off + i;
                break;
            }
        }
        if (slot != UINT32_MAX) {
            memset(sfo + slot, 0, 32);
            snprintf((char *)(sfo + slot), 13, "%s", file_name);
            memcpy(sfo + slot + 13, file_hash, 16);
        }
    }

    uint32_t p_off = 0, p_len = 0, p_max = 0;
    if (sfo_find_entry(sfo, sfo_len, "SAVEDATA_PARAMS", &p_off, &p_len, &p_max) == 0 &&
        p_max >= 128) {
        size_t aligned = (sfo_len + 15u) & ~15u;
        memset(sfo + p_off, 0, 128);
        int encrypt_flag = (crypt_mode == 5) ? 4 : ((crypt_mode == 3) ? 2 : 0);
        int first_mode = (encrypt_flag & 4) ? 6 : ((encrypt_flag & 2) ? 4 : 2);
        int second_mode = (encrypt_flag & 4) ? 5 : ((encrypt_flag & 2) ? 3 : 0);

        uint8_t h[16];
        if (sfo_build_hash(h, sfo, aligned, first_mode) == 0) {
            memcpy(sfo + p_off + 0x20, h, 16);
            sfo[p_off] |= 0x01;
        }
        if (encrypt_flag & 6) {
            sfo[p_off] |= (uint8_t)((encrypt_flag & 6) << 4);
            if (sfo_build_hash(h, sfo, aligned, second_mode) == 0) {
                memcpy(sfo + p_off + 0x70, h, 16);
            }
        }
        if (sfo_build_hash(h, sfo, aligned, 1) == 0) {
            memcpy(sfo + p_off + 0x10, h, 16);
        }
    }

    f = fopen(sfo_path, "wb");
    if (!f) {
        free(sfo);
        return -1;
    }
    fwrite(sfo, 1, sfo_len, f);
    fclose(f);
    free(sfo);
    return 0;
}
