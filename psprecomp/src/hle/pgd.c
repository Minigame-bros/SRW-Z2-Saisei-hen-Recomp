/* psprecomp -- Transparent PSP PGD (\0PGD) on-the-fly decryptor.
 *
 * Implements standard PSP AMCTRL (sceDrmBBMac / sceDrmBBCipher) for retail
 * Data Install PGD containers (\0PGD) so games can read INSDIR/DATA*.BIN
 * directly from an unmodified .iso without pre-extraction.
 */

#include "pgd.h"

#include <stdlib.h>
#include <string.h>

/* ---- Minimal AES-128 ----------------------------------------------------- */

static const uint8_t k_sbox[256] = {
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

static const uint8_t k_rsbox[256] = {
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

static const uint8_t k_rcon[11] = {
    0x8d,0x01,0x02,0x04,0x08,0x10,0x20,0x40,0x80,0x1b,0x36
};

typedef struct { uint8_t rk[176]; } pgd_aes_ctx;

static uint8_t xtime(uint8_t x) { return (uint8_t)((x << 1) ^ (((x >> 7) & 1) * 0x1b)); }
static uint8_t gf_mul(uint8_t x, uint8_t y) {
    uint8_t r = 0;
    for (int i = 0; i < 8; i++) { if (y & 1) r ^= x; x = xtime(x); y >>= 1; }
    return r;
}

static void pgd_aes_init(pgd_aes_ctx *ctx, const uint8_t key[16]) {
    memcpy(ctx->rk, key, 16);
    for (int i = 4; i < 44; i++) {
        uint8_t t[4];
        memcpy(t, &ctx->rk[(i - 1) * 4], 4);
        if (i % 4 == 0) {
            uint8_t k = t[0];
            t[0] = (uint8_t)(k_sbox[t[1]] ^ k_rcon[i / 4]);
            t[1] = k_sbox[t[2]]; t[2] = k_sbox[t[3]]; t[3] = k_sbox[k];
        }
        for (int j = 0; j < 4; j++) ctx->rk[i * 4 + j] = (uint8_t)(ctx->rk[(i - 4) * 4 + j] ^ t[j]);
    }
}

static void add_rk(uint8_t s[16], const uint8_t *rk) {
    for (int i = 0; i < 16; i++) s[i] ^= rk[i];
}

static void pgd_aes_enc_block(const pgd_aes_ctx *ctx, uint8_t s[16]) {
    add_rk(s, ctx->rk);
    for (int r = 1; r <= 10; r++) {
        for (int i = 0; i < 16; i++) s[i] = k_sbox[s[i]];
        uint8_t t;
        t = s[1]; s[1] = s[5]; s[5] = s[9]; s[9] = s[13]; s[13] = t;
        t = s[2]; s[2] = s[10]; s[10] = t; t = s[6]; s[6] = s[14]; s[14] = t;
        t = s[15]; s[15] = s[11]; s[11] = s[7]; s[7] = s[3]; s[3] = t;
        if (r < 10) {
            for (int c = 0; c < 4; c++) {
                uint8_t *a = s + c * 4;
                uint8_t a0 = a[0], a1 = a[1], a2 = a[2], a3 = a[3];
                a[0] = (uint8_t)(gf_mul(a0, 2) ^ gf_mul(a1, 3) ^ a2 ^ a3);
                a[1] = (uint8_t)(a0 ^ gf_mul(a1, 2) ^ gf_mul(a2, 3) ^ a3);
                a[2] = (uint8_t)(a0 ^ a1 ^ gf_mul(a2, 2) ^ gf_mul(a3, 3));
                a[3] = (uint8_t)(gf_mul(a0, 3) ^ a1 ^ a2 ^ gf_mul(a3, 2));
            }
        }
        add_rk(s, ctx->rk + r * 16);
    }
}

static void pgd_aes_dec_block(const pgd_aes_ctx *ctx, uint8_t s[16]) {
    add_rk(s, ctx->rk + 160);
    for (int r = 9; r >= 0; r--) {
        uint8_t t;
        t = s[13]; s[13] = s[9]; s[9] = s[5]; s[5] = s[1]; s[1] = t;
        t = s[2]; s[2] = s[10]; s[10] = t; t = s[6]; s[6] = s[14]; s[14] = t;
        t = s[3]; s[3] = s[7]; s[7] = s[11]; s[11] = s[15]; s[15] = t;
        for (int i = 0; i < 16; i++) s[i] = k_rsbox[s[i]];
        add_rk(s, ctx->rk + r * 16);
        if (r > 0) {
            for (int c = 0; c < 4; c++) {
                uint8_t *a = s + c * 4;
                uint8_t a0 = a[0], a1 = a[1], a2 = a[2], a3 = a[3];
                a[0] = (uint8_t)(gf_mul(a0, 14) ^ gf_mul(a1, 11) ^ gf_mul(a2, 13) ^ gf_mul(a3, 9));
                a[1] = (uint8_t)(gf_mul(a0, 9) ^ gf_mul(a1, 14) ^ gf_mul(a2, 11) ^ gf_mul(a3, 13));
                a[2] = (uint8_t)(gf_mul(a0, 13) ^ gf_mul(a1, 9) ^ gf_mul(a2, 14) ^ gf_mul(a3, 11));
                a[3] = (uint8_t)(gf_mul(a0, 11) ^ gf_mul(a1, 13) ^ gf_mul(a2, 9) ^ gf_mul(a3, 14));
            }
        }
    }
}

static void xor16(uint8_t *dst, const uint8_t *a, const uint8_t *b) {
    for (int i = 0; i < 16; i++) dst[i] = (uint8_t)(a[i] ^ b[i]);
}

static void aes_cbc_enc_iv0(const uint8_t key[16], const uint8_t *in, uint8_t *out, int len) {
    pgd_aes_ctx ctx;
    pgd_aes_init(&ctx, key);
    uint8_t iv[16] = {0};
    for (int off = 0; off < len; off += 16) {
        uint8_t blk[16];
        xor16(blk, in + off, iv);
        pgd_aes_enc_block(&ctx, blk);
        memcpy(out + off, blk, 16);
        memcpy(iv, blk, 16);
    }
}

static void aes_cbc_dec_iv0(const uint8_t key[16], const uint8_t *in, uint8_t *out, int len) {
    pgd_aes_ctx ctx;
    pgd_aes_init(&ctx, key);
    uint8_t iv[16] = {0};
    for (int off = 0; off < len; off += 16) {
        uint8_t cblk[16], pblk[16];
        memcpy(cblk, in + off, 16);
        memcpy(pblk, cblk, 16);
        pgd_aes_dec_block(&ctx, pblk);
        xor16(pblk, pblk, iv);
        memcpy(out + off, pblk, 16);
        memcpy(iv, cblk, 16);
    }
}

/* ---- PSP AMCTRL / KIRK4 & KIRK7 primitives ------------------------------- */

static const uint8_t k_kirk_38[16] = {0x12,0x46,0x8D,0x7E,0x1C,0x42,0x20,0x9B,0xBA,0x54,0x26,0x83,0x5E,0xB0,0x33,0x03};
static const uint8_t k_kirk_39[16] = {0xC4,0x3B,0xB6,0xD6,0x53,0xEE,0x67,0x49,0x3E,0xA9,0x5F,0xBC,0x0C,0xED,0x6F,0x8A};
static const uint8_t k_kirk_3A[16] = {0x2C,0xC3,0xCF,0x8C,0x28,0x78,0xA5,0xA6,0x63,0xE2,0xAF,0x2D,0x71,0x5E,0x86,0x87};
static const uint8_t k_kirk_63[16] = {0x9C,0x9B,0x13,0x72,0xF8,0xC6,0x40,0xCF,0x1C,0x62,0xF5,0xD5,0x92,0xDD,0xB5,0x82};

static const uint8_t k_amctrl_1[16] = {0xE3,0x50,0xED,0x1D,0x91,0x0A,0x1F,0xD0,0x29,0xBB,0x1C,0x3E,0xF3,0x40,0x77,0xFB};
static const uint8_t k_loc_1CE4[16] = {0x13,0x5F,0xA4,0x7C,0xAB,0x39,0x5B,0xA4,0x76,0xB8,0xCC,0xA9,0x8F,0x3A,0x04,0x45};
static const uint8_t k_loc_1CF4[16] = {0x67,0x8D,0x7F,0xA3,0x2A,0x9C,0xA0,0xD1,0x50,0x8A,0xD8,0x38,0x5E,0x4B,0x01,0x7E};

static const uint8_t *get_amctrl_kirk_key(int key_id) {
    switch (key_id) {
    case 0x38: return k_kirk_38;
    case 0x39: return k_kirk_39;
    case 0x3A: return k_kirk_3A;
    case 0x63: return k_kirk_63;
    default:   return NULL;
    }
}

static void kirk4(uint8_t *buf, int len, int key_id) {
    const uint8_t *k = get_amctrl_kirk_key(key_id);
    if (k) aes_cbc_enc_iv0(k, buf, buf, len);
}

static void kirk7(uint8_t *buf, int len, int key_id) {
    const uint8_t *k = get_amctrl_kirk_key(key_id);
    if (k) aes_cbc_dec_iv0(k, buf, buf, len);
}

static void cmac_shift(uint8_t out[16], const uint8_t in[16]) {
    uint8_t carry = (in[0] & 0x80) ? 0x87 : 0;
    for (int i = 0; i < 15; i++) out[i] = (uint8_t)((in[i] << 1) | (in[i + 1] >> 7));
    out[15] = (uint8_t)((in[15] << 1) ^ carry);
}

/* Compute BBMac over `len` bytes (multiple of 16) and recover vkey from stored mac. */
static void bbmac_getkey(int type, const uint8_t *data, int len,
                         const uint8_t stored_mac[16], uint8_t out_vkey[16]) {
    int key_id = (type == 3) ? 0x3A : 0x38;
    uint8_t sub[16] = {0}, k1[16];
    kirk4(sub, 16, key_id);
    cmac_shift(k1, sub);

    uint8_t mac[16] = {0}, blk[16];
    for (int off = 0; off < len; off += 16) {
        memcpy(blk, data + off, 16);
        if (off + 16 == len) xor16(blk, blk, k1);
        xor16(blk, blk, mac);
        kirk4(blk, 16, key_id);
        memcpy(mac, blk, 16);
    }

    uint8_t step[16];
    xor16(step, mac, k_amctrl_1);

    uint8_t inv[16];
    memcpy(inv, stored_mac, 16);
    kirk7(inv, 16, key_id);
    xor16(out_vkey, inv, step);
    if (type == 3) {
        kirk4(out_vkey, 16, 0x63);
    }
}

/* Decrypt `len` bytes (multiple of 16) using sceDrmBBCipher (mode=2, decrypt). */
static void bbcipher_decrypt(int type, const uint8_t header_key[16],
                             const uint8_t vkey[16], uint32_t seed_block,
                             uint8_t *buf, int len) {
    uint8_t ckey[16], tmp1[16], tmp2[16];
    /* sceDrmBBCipherInit (mode=2): ckey = header_key XOR vkey */
    xor16(ckey, header_key, vkey);

    /* sub_428: key derivation */
    xor16(tmp2, ckey, k_loc_1CF4);
    kirk7(tmp2, 16, (type == 2) ? 0x3A : 0x39);
    xor16(tmp2, tmp2, k_loc_1CE4);

    uint32_t seed = seed_block + 1;
    if (seed == 1) {
        memset(tmp1, 0, 16);
    } else {
        memcpy(tmp1, tmp2, 16);
        uint32_t prev = seed - 1;
        tmp1[12] = (uint8_t)(prev & 0xFF);
        tmp1[13] = (uint8_t)((prev >> 8) & 0xFF);
        tmp1[14] = (uint8_t)((prev >> 16) & 0xFF);
        tmp1[15] = (uint8_t)((prev >> 24) & 0xFF);
    }

    uint8_t *kbuf = (uint8_t *)malloc((size_t)len);
    if (!kbuf) return;
    for (int off = 0; off < len; off += 16) {
        memcpy(kbuf + off, tmp2, 12);
        kbuf[off + 12] = (uint8_t)(seed & 0xFF);
        kbuf[off + 13] = (uint8_t)((seed >> 8) & 0xFF);
        kbuf[off + 14] = (uint8_t)((seed >> 16) & 0xFF);
        kbuf[off + 15] = (uint8_t)((seed >> 24) & 0xFF);
        seed++;
    }

    /* sub_1F8: AES-CBC decrypt with KIRK key 0x63 and IV = tmp1 */
    kirk7(kbuf, len, 0x63);
    xor16(kbuf, kbuf, tmp1);

    for (int i = 0; i < len; i++) {
        buf[i] ^= kbuf[i];
    }
    free(kbuf);
}

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

int psp_pgd_open(psp_pgd_ctx *ctx, const uint8_t hdr[0x90]) {
    memset(ctx, 0, sizeof *ctx);
    if (!hdr || memcmp(hdr, "\0PGD", 4) != 0) return -1;

    ctx->key_index = rd32(hdr + 4);
    ctx->drm_type  = rd32(hdr + 8);

    int mac_type = (ctx->key_index > 1) ? 3 : 1;
    int cipher_type = (ctx->key_index > 1) ? 2 : 1;

    /* Recover vkey from header[0x00..0x6F] + stored MAC at header[0x70..0x7F] */
    bbmac_getkey(mac_type, hdr, 0x70, hdr + 0x70, ctx->vkey);

    /* Decrypt 0x30-byte PGD_DESC at hdr[0x30..0x5F] */
    uint8_t desc[0x30];
    memcpy(desc, hdr + 0x30, 0x30);
    bbcipher_decrypt(cipher_type, hdr + 0x10, ctx->vkey, 0, desc, 0x30);

    memcpy(ctx->dkey, desc, 16);
    ctx->data_size   = rd32(desc + 0x14);
    ctx->block_size  = rd32(desc + 0x18);
    ctx->data_offset = rd32(desc + 0x1C);
    ctx->align_size  = (ctx->data_size + 15u) & ~15u;
    ctx->open_flag   = (uint32_t)cipher_type;

    if (ctx->block_size == 0 || (ctx->block_size & 15) != 0 ||
        ctx->block_size > 65536 || ctx->data_offset < 0x90 ||
        ctx->data_offset > 0x10000 || ctx->data_size == 0) {
        return -1;
    }

    ctx->valid = 1;
    return 0;
}

void psp_pgd_decrypt_block(const psp_pgd_ctx *ctx, uint32_t blk_idx,
                           uint8_t *buf, uint32_t len) {
    if (!ctx || !ctx->valid || len == 0) return;
    uint32_t aligned = (len + 15u) & ~15u;
    bbcipher_decrypt((int)ctx->open_flag, ctx->dkey, ctx->vkey,
                     blk_idx * (ctx->block_size >> 4), buf, (int)aligned);
}

size_t psp_pgd_read(const psp_pgd_ctx *ctx, FILE *f, int64_t file_base,
                    int64_t plain_off, uint8_t *dst, size_t size) {
    if (!ctx || !ctx->valid || !f || !dst || size == 0) return 0;
    if (plain_off < 0 || (uint64_t)plain_off >= ctx->data_size) return 0;

    uint64_t max_avail = ctx->data_size - (uint64_t)plain_off;
    if (size > max_avail) size = (size_t)max_avail;

    uint32_t bsz = ctx->block_size;
    uint8_t *blk = (uint8_t *)malloc(bsz + 16);
    if (!blk) return 0;

    size_t total = 0;
    uint64_t cur = (uint64_t)plain_off;
    while (total < size) {
        uint32_t blk_idx = (uint32_t)(cur / bsz);
        uint32_t blk_off = (uint32_t)(cur % bsz);
        uint32_t chunk = bsz - blk_off;
        if (chunk > size - total) chunk = (uint32_t)(size - total);

        /* Last block may be shorter than bsz, padded to 16 bytes */
        uint64_t blk_plain_start = (uint64_t)blk_idx * bsz;
        uint32_t blk_len = bsz;
        if (blk_plain_start + blk_len > ctx->align_size) {
            blk_len = (uint32_t)(ctx->align_size - blk_plain_start);
        }

        int64_t disk_off = file_base + (int64_t)ctx->data_offset + (int64_t)blk_plain_start;
#ifdef _WIN32
        _fseeki64(f, disk_off, SEEK_SET);
#else
        fseeko(f, (off_t)disk_off, SEEK_SET);
#endif
        size_t got = fread(blk, 1, blk_len, f);
        if (got < blk_len) {
            if (got == 0) break;
            memset(blk + got, 0, blk_len - got);
        }

        psp_pgd_decrypt_block(ctx, blk_idx, blk, blk_len);
        memcpy(dst + total, blk + blk_off, chunk);
        total += chunk;
        cur += chunk;
    }

    free(blk);
    return total;
}
