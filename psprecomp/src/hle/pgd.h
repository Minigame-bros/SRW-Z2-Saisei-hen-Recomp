/* psprecomp -- Transparent PSP PGD (\0PGD) on-the-fly decryptor for INSDIR/DATA*.BIN. */
#ifndef PSPRECOMP_PGD_H
#define PSPRECOMP_PGD_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int      valid;
    uint32_t key_index;
    uint32_t drm_type;
    uint32_t open_flag;
    uint32_t data_size;     /* plaintext payload size */
    uint32_t block_size;    /* usually 1024 */
    uint32_t data_offset;   /* usually 0x90 */
    uint32_t align_size;    /* (data_size + 15) & ~15 */
    uint8_t  vkey[16];      /* recovered or supplied version key */
    uint8_t  dkey[16];      /* decrypted data key from PGD_DESC */
} psp_pgd_ctx;

/* Parse and unlock a 0x90-byte \0PGD header.
 * Returns 0 on success (ctx->valid = 1), -1 if not valid PGD or decryption fails. */
int psp_pgd_open(psp_pgd_ctx *ctx, const uint8_t hdr[0x90]);

/* Decrypt one aligned block (index = blk_idx, size = ctx->block_size) in place. */
void psp_pgd_decrypt_block(const psp_pgd_ctx *ctx, uint32_t blk_idx,
                           uint8_t *buf, uint32_t len);

/* Read `size` plaintext bytes starting at plaintext offset `plain_off` from
 * an open FILE* whose PGD file starts at `file_base` in the underlying file
 * (e.g. ISO LBA * 2048). Returns bytes read. */
size_t psp_pgd_read(const psp_pgd_ctx *ctx, FILE *f, int64_t file_base,
                    int64_t plain_off, uint8_t *dst, size_t size);

#ifdef __cplusplus
}
#endif

#endif /* PSPRECOMP_PGD_H */
