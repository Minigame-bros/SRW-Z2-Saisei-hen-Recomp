#ifndef PSPRECOMP_SAVEDATA_CRYPTO_H
#define PSPRECOMP_SAVEDATA_CRYPTO_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Determine PSP savedata crypt mode (1, 3, or 5) from param->size,
 * param->secureVersion, and whether param->key is non-zero. */
int psp_sd_determine_mode(uint32_t param_size, uint32_t secure_version,
                          const uint8_t key[16]);

/* Decrypt an encrypted PSP savedata file buffer in-place.
 * On entry: buf holds file_size bytes (must be > 16 and have room for 16-byte align).
 * On success: returns 0, plaintext is at buf[0..*out_len-1]. */
int psp_sd_decrypt_buffer(int mode, uint8_t *buf, size_t file_size,
                          const uint8_t key[16], const uint8_t expected_hash[16],
                          size_t *out_len);

/* Encrypt plaintext into an allocated buffer of size (*out_len = aligned_len + 16).
 * Caller must free(*out_buf). Returns 0 on success and writes 16-byte file hash. */
int psp_sd_encrypt_buffer(int mode, const uint8_t *plaintext, size_t data_len,
                          const uint8_t key[16], uint8_t **out_buf,
                          size_t *out_len, uint8_t out_hash[16]);

/* Read SAVEDATA_PARAMS crypt mode and expected file hash from PARAM.SFO.
 * Returns 0 if found, -1 otherwise. */
int psp_sfo_read_crypto_info(const char *sfo_path, const char *file_name,
                             int *out_mode, uint8_t out_hash[16]);

/* Read display metadata (TITLE, SAVEDATA_TITLE, SAVEDATA_DETAIL) and
 * crypt mode from PARAM.SFO. Returns 0 on success, -1 otherwise. */
int psp_sfo_read_metadata(const char *sfo_path, char *title, size_t title_cap,
                          char *sd_title, size_t sd_title_cap,
                          char *detail, size_t detail_cap,
                          int *out_crypt_mode);

/* Update (or create) PARAM.SFO with sfoParam fields, SAVEDATA_FILE_LIST hash,
 * and SAVEDATA_PARAMS hashes so PPSSPP/PSP accepts the encrypted save. */
int psp_sfo_write_or_update(const char *sfo_path, const char *dir_name,
                            const char *title, const char *savedata_title,
                            const char *detail, uint8_t parental_level,
                            const char *file_name, const uint8_t file_hash[16],
                            int crypt_mode);

#ifdef __cplusplus
}
#endif

#endif
