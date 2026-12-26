#ifndef SRWZ2_ISO_SETUP_H
#define SRWZ2_ISO_SETUP_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char     iso_path[512];
    char     eboot_path[512];     /* non-empty only if external ELF is used */
    char     disc_id[32];         /* e.g. "ULJS00460" */
    char     title[128];
    char     sha1_hex[41];
    int      eboot_from_iso;      /* 1 = loaded plain ELF directly from ISO */
    int      hash_matched;        /* 1 = matches expected recompiled EBOOT SHA-1 */
    uint8_t *elf_buf;             /* malloc'd decrypted ELF buffer; caller frees */
    size_t   elf_size;
} srwz2_iso_result;

/* Free elf_buf inside result. */
void srwz2_iso_result_free(srwz2_iso_result *res);

/* Validate an ISO (+ optional external ELF) without showing UI.
 * Writes a human-readable diagnostic into status_msg.
 * Returns:
 *   0 = ready to boot (elf_buf populated, ISO mounted)
 *   1 = ISO valid (ULJS00460) but EBOOT.BIN is ~PSP encrypted and needs external ELF
 *  -1 = invalid ISO / missing file / error
 */
int srwz2_validate_iso(const char *iso_path, const char *eboot_path,
                       srwz2_iso_result *out, char *status_msg, size_t status_cap);

/* Run the interactive First-Run Setup Wizard (Windows native dialog with
 * Browse + Drag & Drop). Saves valid paths into srwz2_pc.ini.
 * Returns 0 if the user completed setup and wants to start the game,
 * or -1 if the user cancelled.
 */
int srwz2_run_setup_wizard(const char *initial_iso, const char *initial_eboot,
                           int is_vietnamese, srwz2_iso_result *out);

#ifdef __cplusplus
}
#endif

#endif /* SRWZ2_ISO_SETUP_H */
