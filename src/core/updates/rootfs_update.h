#ifndef ROOTFS_UPDATE_H
#define ROOTFS_UPDATE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Card-rootfs updater for the multi-boot builds.
 *
 * The old online full-firmware UPT OTA and player-only OTA are disabled in
 * these builds. This module replaces them:
 *   - checks the fork's GitHub releases for this board + build channel;
 *   - downloads the matching compas-<board>-<channel>.squashfs and verifies
 *     its size, SHA-256 (SHA256SUMS / GitHub digest) and squashfs magic;
 *   - installs it by atomically replacing .Firmware/compas/rootfs.squashfs
 *     (keeping .previous) and rebooting. It never writes mtd or removes the
 *     card-root r1.upt.
 * A local .squashfs on the card can be installed through the same path. */

typedef enum {
    ROOTFS_UPDATE_IDLE = 0,
    ROOTFS_UPDATE_CHECKING,
    ROOTFS_UPDATE_CHECKED,
    ROOTFS_UPDATE_DOWNLOADING,
    ROOTFS_UPDATE_READY,
    ROOTFS_UPDATE_INSTALLING,
    ROOTFS_UPDATE_FAILED
} rootfs_update_state_t;

typedef struct {
    char tag[64];
    char label[64];
    char asset_name[80];
    char asset_url[512];
    char sums_url[512];
    uint64_t asset_size;
    char asset_digest[65];
} rootfs_update_release_t;

typedef struct {
    rootfs_update_state_t state;
    int percent;
    rootfs_update_release_t release;
    bool newer;
    char installed[64];
    char error[160];
} rootfs_update_status_t;

const char * rootfs_update_channel(void);
bool rootfs_update_start_check(void);
bool rootfs_update_start_download(void);
bool rootfs_update_start_install(char * error, size_t error_size);
/* Finds a local compas-<board>-<channel>.squashfs (or any matching
 * compas-<board>-*.squashfs) on the card root. */
bool rootfs_update_scan_local(char * path, size_t path_size, char * error, size_t error_size);
bool rootfs_update_start_local_install(const char * path, char * error, size_t error_size);
void rootfs_update_get_status(rootfs_update_status_t * out);
bool rootfs_update_busy(void);
void rootfs_update_reset(void);

#endif /* ROOTFS_UPDATE_H */
