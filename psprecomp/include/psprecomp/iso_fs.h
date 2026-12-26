/* psprecomp -- Virtual ISO9660 filesystem for direct UMD .iso mounting. */
#ifndef PSPRECOMP_ISO_FS_H
#define PSPRECOMP_ISO_FS_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PSP_ISO_SECTOR 2048

typedef struct {
    char     path[256];   /* e.g. "/PSP_GAME/USRDIR/Z2DATA.BIN" */
    char     parent[256]; /* e.g. "/PSP_GAME/USRDIR" or "" for root children */
    char     name[128];   /* e.g. "Z2DATA.BIN" */
    uint32_t lba;
    uint32_t size;
    int      is_dir;
} psp_iso_entry;

/* Open a host file using a UTF-8 path (uses _wfopen on Windows). */
FILE *psp_fopen_utf8(const char *path, const char *mode);

/* Mount a PSP .iso image and index its ISO9660 directory tree.
 * Returns 0 on success, -1 on failure. */
int psp_iso_mount(const char *iso_path);

/* Unmount the currently mounted .iso image and free index memory. */
void psp_iso_unmount(void);

/* Returns 1 if an .iso image is currently mounted, 0 otherwise. */
int psp_iso_is_mounted(void);

/* Returns the host path of the mounted .iso (or "" if none). */
const char *psp_iso_get_path(void);

/* Look up an entry by path (case-insensitive; leading '/' optional).
 * Returns NULL if not found or if no ISO is mounted. */
const psp_iso_entry *psp_iso_find(const char *path);

/* Total number of indexed entries (files + directories). */
int psp_iso_entry_count(void);

/* Access entry by index [0 .. psp_iso_entry_count() - 1]. */
const psp_iso_entry *psp_iso_entry_at(int index);

/* Read an entire file from the mounted .iso into a newly malloc'd buffer.
 * Caller must free(*out_buf). Returns 0 on success, -1 on failure. */
int psp_iso_read_file(const char *path, uint8_t **out_buf, size_t *out_size);

/* Open an independent read-only FILE* stream to the mounted .iso image. */
FILE *psp_iso_open_raw(void);

/* Extract a string value (e.g. "DISC_ID", "TITLE") from a PARAM.SFO buffer.
 * Returns 0 on success, -1 if not found or invalid SFO. */
int psp_sfo_get_string(const uint8_t *sfo, size_t len, const char *key,
                       char *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* PSPRECOMP_ISO_FS_H */
