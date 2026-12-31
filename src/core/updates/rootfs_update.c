#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE 1

#include "rootfs_update.h"

#include "../files/file_integrity.h"
#include "../persistence/storage_paths.h"
#include "../system/lifecycle/idle_shutdown.h"
#include "../system/runtime/app_version.h"
#include "firmware_update.h"
#include "../../network/download/download.h"
#include "../../network/firmware/firmware_ota.h"
#include "../../network/http/client/http_client.h"
#include "../../ui/library/browse/gui_library.h"
#include "cJSON.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#define RU_RELEASES_URL "https://api.github.com/repos/VangerXiao/compas-player/releases?per_page=20"
#define RU_MIN_IMAGE_BYTES (1u << 20)
#define RU_MAX_IMAGE_BYTES (48u << 20)
#define RU_MAX_SUMS_BYTES (64u << 10)
#define RU_CONNECT_TIMEOUT_MS 10000
#define RU_READ_TIMEOUT_MS 20000
#define RU_WORK_DIR SD_COMPAS_ROOT "/rootfs-update"
#define RU_SUMS_PATH RU_WORK_DIR "/SHA256SUMS.part"
#define RU_READY_PATH RU_WORK_DIR "/rootfs.ready"

typedef struct {
    unsigned major;
    unsigned minor;
    unsigned patch;
    int parts;
} ru_version_t;

typedef struct {
    char sha[65];
    char tag[64];
    char label[64];
    uint64_t size;
} ru_ready_t;

static pthread_mutex_t ru_mutex = PTHREAD_MUTEX_INITIALIZER;
static rootfs_update_status_t ru_status;
static bool ru_worker_running;
static ru_ready_t ru_ready;

#ifdef HOST_BUILD
static void finish_worker(rootfs_update_state_t state, int percent) {
    pthread_mutex_lock(&ru_mutex);
    ru_status.state = state;
    if (percent >= 0) ru_status.percent = percent;
    ru_worker_running = false;
    pthread_mutex_unlock(&ru_mutex);
    firmware_update_release_ota();
}
#endif

static void fail_worker(const char * message) {
    pthread_mutex_lock(&ru_mutex);
    ru_status.state = ROOTFS_UPDATE_FAILED;
    ru_status.percent = 0;
    snprintf(ru_status.error, sizeof(ru_status.error), "%s", message ? message : "Update failed.");
    ru_worker_running = false;
    pthread_mutex_unlock(&ru_mutex);
    firmware_update_release_ota();
}

const char * rootfs_update_channel(void) {
    const char * label = app_version_label();
    return (label && strstr(label, "CNEnhanced")) ? "cn-enhanced" : "multiboot";
}

static bool parse_version(const char * text, ru_version_t * out) {
    if (!out || !text) return false;
    memset(out, 0, sizeof(*out));
    const char * p = text;
    if (*p == 'v' || *p == 'V') p++;
    unsigned values[3] = {0, 0, 0};
    int count = 0;
    while (count < 3 && isdigit((unsigned char) *p)) {
        unsigned v = 0;
        while (isdigit((unsigned char) *p)) {
            if (v > 1000000u) return false;
            v = v * 10u + (unsigned) (*p - '0');
            p++;
        }
        values[count++] = v;
        if (*p != '.') break;
        p++;
        if (!isdigit((unsigned char) *p)) return false;
    }
    if (count < 2) return false;
    out->major = values[0];
    out->minor = values[1];
    out->patch = count > 2 ? values[2] : 0;
    out->parts = count;
    return true;
}

static int compare_versions(const ru_version_t * a, const ru_version_t * b) {
    if (a->major != b->major) return a->major < b->major ? -1 : 1;
    if (a->minor != b->minor) return a->minor < b->minor ? -1 : 1;
    if (a->patch != b->patch) return a->patch < b->patch ? -1 : 1;
    return 0;
}

/* Release tags in our fork are vX.Y.Z-multiboot / vX.Y.Z-cn-enhanced. */
static bool parse_release_tag(const char * tag, const char * channel, ru_version_t * version) {
    if (!tag || tag[0] != 'v') return false;
    const char * dash = strchr(tag, '-');
    if (!dash || !channel || strcmp(dash + 1, channel) != 0) return false;
    size_t len = (size_t) (dash - tag);
    if (len == 0 || len >= 32) return false;
    char text[32];
    memcpy(text, tag, len);
    text[len] = '\0';
    return parse_version(text, version);
}

static bool copy_https(char * out, size_t cap, const char * url) {
    if (!url || strncmp(url, "https://", 8) != 0 || strlen(url) >= cap) return false;
    snprintf(out, cap, "%s", url);
    return true;
}

static const char * json_str(const cJSON * object, const char * key) {
    const cJSON * item = cJSON_GetObjectItemCaseSensitive(object, key);
    return cJSON_IsString(item) && item->valuestring ? item->valuestring : NULL;
}

static bool add_sha_digest(const cJSON * asset, char out[65]) {
    const char * digest = json_str(asset, "digest");
    if (!digest || strncmp(digest, "sha256:", 7) != 0 || strlen(digest + 7) != 64) return false;
    for (int i = 0; i < 64; i++) {
        if (!isxdigit((unsigned char) digest[7 + i])) return false;
        out[i] = (char) tolower((unsigned char) digest[7 + i]);
    }
    out[64] = '\0';
    return true;
}

/* Picks the newest release for this board + channel. The GitHub list endpoint
 * is used instead of /releases/latest because the fork carries two channels
 * (multiboot and cn-enhanced) and two boards in the same repository. */
static bool parse_releases(const char * json, size_t length, const char * board,
                           const char * channel, const char * asset_name,
                           rootfs_update_release_t * out, bool * found,
                           char * error, size_t error_size) {
    *found = false;
    cJSON * root = cJSON_ParseWithLength(json, length);
    if (!cJSON_IsArray(root)) {
        cJSON_Delete(root);
        snprintf(error, error_size, "Unexpected reply from GitHub.");
        return false;
    }
    ru_version_t best = {0, 0, 0, 0};
    const cJSON * release;
    cJSON_ArrayForEach(release, root) {
        if (!cJSON_IsObject(release)) continue;
        if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(release, "draft")) ||
            cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(release, "prerelease")))
            continue;
        const char * tag = json_str(release, "tag_name");
        ru_version_t version;
        if (!parse_release_tag(tag, channel, &version)) continue;
        if (*found && compare_versions(&version, &best) <= 0) continue;

        const cJSON * asset;
        const cJSON * image = NULL;
        const cJSON * sums = NULL;
        cJSON_ArrayForEach(asset, cJSON_GetObjectItemCaseSensitive(release, "assets")) {
            const char * name = json_str(asset, "name");
            if (!name) continue;
            if (strcmp(name, asset_name) == 0) image = asset;
            else if (strcmp(name, "SHA256SUMS") == 0) sums = asset;
        }
        if (!image || !sums) continue;
        const cJSON * size = cJSON_GetObjectItemCaseSensitive(image, "size");
        if (!cJSON_IsNumber(size) || size->valuedouble < (double) RU_MIN_IMAGE_BYTES ||
            size->valuedouble > (double) RU_MAX_IMAGE_BYTES)
            continue;
        rootfs_update_release_t candidate;
        memset(&candidate, 0, sizeof(candidate));
        if (!copy_https(candidate.asset_url, sizeof(candidate.asset_url), json_str(image, "browser_download_url")) ||
            !copy_https(candidate.sums_url, sizeof(candidate.sums_url), json_str(sums, "browser_download_url")))
            continue;
        snprintf(candidate.tag, sizeof(candidate.tag), "%s", tag);
        snprintf(candidate.asset_name, sizeof(candidate.asset_name), "%s", asset_name);
        candidate.asset_size = (uint64_t) size->valuedouble;
        (void) add_sha_digest(image, candidate.asset_digest);
        snprintf(candidate.label, sizeof(candidate.label), "Compas v%u.%u.%u (%s)",
                 version.major, version.minor, version.patch,
                 strcmp(channel, "cn-enhanced") == 0 ? "CN_Enhanced" : "Multi-boot");
        best = version;
        *out = candidate;
        *found = true;
    }
    cJSON_Delete(root);
    if (!*found) {
        snprintf(error, error_size, "No %s release for board %s was found in the fork repository.",
                 channel, board);
        return false;
    }
    return true;
}

static const char * http_error_text(const char * code) {
    if (code && strcmp(code, HTTP_ERR_TLS) == 0) return "Secure connection failed. Check Wi-Fi and the date and time.";
    if (code && (strcmp(code, HTTP_ERR_DNS) == 0 || strcmp(code, HTTP_ERR_CONNECT) == 0 ||
                 strcmp(code, HTTP_ERR_CONNECT_TIMEOUT) == 0))
        return "Cannot reach GitHub. Check the Wi-Fi connection.";
    if (code && strcmp(code, HTTP_ERR_TIMEOUT) == 0) return "GitHub did not respond in time. Try again.";
    return "Could not read the release list from GitHub.";
}

static bool fetch_release(rootfs_update_release_t * out, char * error, size_t error_size) {
    http_request_t request;
    memset(&request, 0, sizeof(request));
    snprintf(request.url, sizeof(request.url), "%s", RU_RELEASES_URL);
    request.method = HTTP_METHOD_GET;
    request.verify_tls = true;
    request.connect_timeout_ms = RU_CONNECT_TIMEOUT_MS;
    request.read_timeout_ms = RU_READ_TIMEOUT_MS;
    request.total_timeout_ms = 45000;
    request.max_response_bytes = 2u << 20;
    request.redirect_limit = 3;
    snprintf(request.headers[0].name, sizeof(request.headers[0].name), "Accept");
    snprintf(request.headers[0].value, sizeof(request.headers[0].value), "application/vnd.github+json");
    snprintf(request.headers[1].name, sizeof(request.headers[1].name), "X-GitHub-Api-Version");
    snprintf(request.headers[1].value, sizeof(request.headers[1].value), "2022-11-28");
    request.header_count = 2;

    http_response_t response;
    bool ok = http_request_ex(&request, NULL, &response);
    if (!ok || !response.body) {
        snprintf(error, error_size, "%s", http_error_text(ok ? NULL : response.error));
        http_response_free(&response);
        return false;
    }
    if (response.status != 200) {
        snprintf(error, error_size, response.status == 403 || response.status == 429
                 ? "GitHub is limiting requests. Try again later."
                 : "GitHub returned HTTP %d.", response.status);
        http_response_free(&response);
        return false;
    }
    const char * board = app_board_model();
    if (!board || !board[0]) board = "r1";
    char asset_name[80];
    const char * channel = rootfs_update_channel();
    int written = snprintf(asset_name, sizeof(asset_name), "compas-%s-%s.squashfs", board, channel);
    bool found = false;
    bool parsed = written > 0 && (size_t) written < sizeof(asset_name) &&
                  parse_releases((const char *) response.body, response.body_len, board, channel,
                                 asset_name, out, &found, error, error_size);
    if (!parsed && found) {
        /* parse_releases returns true on success; this guard is for clarity. */
    }
    http_response_free(&response);
    return parsed;
}

static bool card_mounted(void) {
    return sd_card_root_is_mounted() && access(SD_ROOT_DIR, F_OK) == 0;
}

static bool compas_target_path(char * out, size_t cap, bool create) {
    static const char * const relatives[] = {
        ".Firmware/compas/rootfs.squashfs",
        "compas/rootfs.squashfs",
    };
    for (size_t i = 0; i < sizeof(relatives) / sizeof(relatives[0]); i++) {
        char path[512];
        int n = snprintf(path, sizeof(path), "%s/%s", SD_ROOT_DIR, relatives[i]);
        if (n <= 0 || (size_t) n >= sizeof(path)) continue;
        if (access(path, F_OK) == 0) {
            if (strlen(path) >= cap) return false;
            snprintf(out, cap, "%s", path);
            return true;
        }
    }
    if (!create) return false;
    if (mkdir(SD_ROOT_DIR "/.Firmware", 0755) != 0 && errno != EEXIST) return false;
    if (mkdir(SD_ROOT_DIR "/.Firmware/compas", 0755) != 0 && errno != EEXIST) return false;
    int n = snprintf(out, cap, "%s/%s", SD_ROOT_DIR, relatives[0]);
    return n > 0 && (size_t) n < cap;
}

static bool validate_squashfs(const char * path, uint64_t expected_size, char * error, size_t error_size) {
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        snprintf(error, error_size, "The update file is missing or unreadable.");
        return false;
    }
    if ((uint64_t) st.st_size < RU_MIN_IMAGE_BYTES || (uint64_t) st.st_size > RU_MAX_IMAGE_BYTES ||
        (expected_size && (uint64_t) st.st_size != expected_size)) {
        snprintf(error, error_size, "The update file has an unexpected size.");
        return false;
    }
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        snprintf(error, error_size, "Cannot open the update file.");
        return false;
    }
    unsigned char magic[4] = {0};
    ssize_t n = read(fd, magic, sizeof(magic));
    close(fd);
    if (n != 4 || memcmp(magic, "hsqs", 4) != 0) {
        snprintf(error, error_size, "The file is not a squashfs system image.");
        return false;
    }
    return true;
}

static bool copy_file_durable(const char * from, const char * to, char * error, size_t error_size) {
    int in = open(from, O_RDONLY | O_CLOEXEC);
    if (in < 0) {
        snprintf(error, error_size, "Cannot open the downloaded image.");
        return false;
    }
    int out = open(to, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (out < 0) {
        close(in);
        snprintf(error, error_size, "Cannot create the new image on the card.");
        return false;
    }
    char buffer[64 * 1024];
    bool ok = true;
    for (;;) {
        ssize_t n = read(in, buffer, sizeof(buffer));
        if (n == 0) break;
        if (n < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        ssize_t written = 0;
        while (written < n) {
            ssize_t w = write(out, buffer + written, (size_t) (n - written));
            if (w <= 0) {
                if (w < 0 && errno == EINTR) continue;
                ok = false;
                break;
            }
            written += w;
        }
        if (!ok) break;
    }
    if (ok && fsync(out) != 0) ok = false;
    if (close(out) != 0) ok = false;
    close(in);
    if (!ok) {
        unlink(to);
        snprintf(error, error_size, "Could not write the new system image.");
    }
    return ok;
}

/* Replaces the card rootfs with a verified image, keeping the old one as
 * rootfs.squashfs.previous. Never touches mtd or the card-root r1.upt. */
static bool install_image(const char * source, const char * expected_sha, uint64_t expected_size,
                          char * error, size_t error_size) {
    if (!card_mounted()) {
        snprintf(error, error_size, "Insert the SD card before installing.");
        return false;
    }
    char target[512];
    if (!compas_target_path(target, sizeof(target), true)) {
        snprintf(error, error_size, "Cannot find the card Compas rootfs directory.");
        return false;
    }
    char actual[65];
    uint64_t size = 0;
    if (!file_sha256(source, &size, actual)) {
        snprintf(error, error_size, "Cannot read the downloaded system image.");
        return false;
    }
    if ((expected_size && size != expected_size) ||
        (expected_sha && expected_sha[0] && strcmp(actual, expected_sha) != 0)) {
        snprintf(error, error_size, "The downloaded system image failed verification.");
        return false;
    }
    if (!validate_squashfs(source, size, error, error_size)) return false;

    char temp[560], previous[560], dir[512];
    snprintf(temp, sizeof(temp), "%s.new", target);
    snprintf(previous, sizeof(previous), "%s.previous", target);
    snprintf(dir, sizeof(dir), "%s", target);
    char * slash = strrchr(dir, '/');
    if (slash) *slash = '\0';

    if (!copy_file_durable(source, temp, error, error_size)) return false;

    bool had_old = access(target, F_OK) == 0;
    if (had_old) {
        unlink(previous);
        if (rename(target, previous) != 0) {
            unlink(temp);
            snprintf(error, error_size, "Could not back up the current system image.");
            return false;
        }
    }
    if (rename(temp, target) != 0) {
        unlink(temp);
        if (had_old) (void) rename(previous, target);
        snprintf(error, error_size, "Could not replace the system image on the card.");
        return false;
    }
    int dir_fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir_fd >= 0) {
        (void) fsync(dir_fd);
        close(dir_fd);
    }
    sync();
    return true;
}

static bool progress_cb(uint64_t downloaded, uint64_t total, void * user) {
    uint64_t expected = *(uint64_t *) user;
    if (!total) total = expected;
    int percent = total ? (int) (downloaded * 100 / total) : 0;
    if (percent > 100) percent = 100;
    pthread_mutex_lock(&ru_mutex);
    ru_status.percent = percent;
    pthread_mutex_unlock(&ru_mutex);
    return true;
}

static download_error_t download_to(const char * url, const char * path, uint64_t limit,
                                    const uint64_t * size, const char * sha256,
                                    download_progress_fn progress) {
    download_request_t request = {
        .url = url, .dest_path = path, .max_bytes = limit,
        .has_expected_size = size != NULL, .expected_size = size ? *size : 0,
        .expected_sha256 = sha256, .verify_tls = true, .max_redirects = 5,
        .connect_timeout_ms = RU_CONNECT_TIMEOUT_MS, .read_timeout_ms = RU_READ_TIMEOUT_MS,
    };
    download_result_t result;
    return download_to_file(&request, NULL, progress, (void *) size, &result);
}

static bool fetch_expected_sha(const rootfs_update_release_t * release, char out[65],
                               char * error, size_t error_size) {
    unlink(RU_SUMS_PATH);
    if (download_to(release->sums_url, RU_SUMS_PATH, RU_MAX_SUMS_BYTES, NULL, NULL, NULL) != DOWNLOAD_OK) {
        snprintf(error, error_size, "Could not download the release checksums.");
        return false;
    }
    FILE * f = fopen(RU_SUMS_PATH, "rb");
    char sums[RU_MAX_SUMS_BYTES + 1];
    size_t len = f ? fread(sums, 1, RU_MAX_SUMS_BYTES, f) : 0;
    bool read_ok = f && !ferror(f);
    if (f) fclose(f);
    unlink(RU_SUMS_PATH);
    if (!read_ok || !firmware_ota_parse_sums(sums, len, release->asset_name, out)) {
        snprintf(error, error_size, "The release has no checksum for this board's image.");
        return false;
    }
    if (release->asset_digest[0] && strcmp(release->asset_digest, out) != 0) {
        snprintf(error, error_size, "The release image does not match its checksums.");
        return false;
    }
    return true;
}

static void * check_worker(void * unused) {
    (void) unused;
    rootfs_update_release_t release;
    char error[160] = "";
    if (!fetch_release(&release, error, sizeof(error))) {
        fail_worker(error);
        return NULL;
    }
    ru_version_t latest, installed;
    if (!parse_release_tag(release.tag, rootfs_update_channel(), &latest) ||
        !parse_version(app_version_label(), &installed)) {
        fail_worker("Could not compare the release with the installed version.");
        return NULL;
    }
    bool newer = compare_versions(&installed, &latest) < 0;
    pthread_mutex_lock(&ru_mutex);
    ru_status.release = release;
    ru_status.newer = newer;
    ru_status.state = ROOTFS_UPDATE_CHECKED;
    ru_status.percent = 0;
    ru_worker_running = false;
    pthread_mutex_unlock(&ru_mutex);
    firmware_update_release_ota();
    return NULL;
}

static void * download_worker(void * arg) {
    rootfs_update_release_t * release = (rootfs_update_release_t *) arg;
    char error[160] = "";
    if (!card_mounted()) {
        free(release);
        fail_worker("Insert the SD card to download the update.");
        return NULL;
    }
    if (mkdir(SD_COMPAS_ROOT, 0755) != 0 && errno != EEXIST) {
        free(release);
        fail_worker("Cannot prepare the update directory on the card.");
        return NULL;
    }
    if (mkdir(RU_WORK_DIR, 0755) != 0 && errno != EEXIST) {
        free(release);
        fail_worker("Cannot prepare the update directory on the card.");
        return NULL;
    }
    uint64_t available = 0;
    if (filesystem_available_bytes(SD_ROOT_DIR, &available) &&
        available < release->asset_size + (8u << 20)) {
        free(release);
        fail_worker("Not enough free space on the SD card for the update.");
        return NULL;
    }
    char expected[65];
    if (!fetch_expected_sha(release, expected, error, sizeof(error))) {
        free(release);
        fail_worker(error);
        return NULL;
    }
    unlink(RU_READY_PATH);
    uint64_t expected_size = release->asset_size;
    download_error_t de = download_to(release->asset_url, RU_READY_PATH, RU_MAX_IMAGE_BYTES,
                                      &expected_size, expected, progress_cb);
    if (de != DOWNLOAD_OK) {
        unlink(RU_READY_PATH);
        free(release);
        fail_worker(de == DOWNLOAD_ERR_SIZE || de == DOWNLOAD_ERR_SHA256
                    ? "The downloaded image failed verification."
                    : "The download did not complete. Check Wi-Fi and try again.");
        return NULL;
    }
    if (!validate_squashfs(RU_READY_PATH, expected_size, error, sizeof(error))) {
        unlink(RU_READY_PATH);
        free(release);
        fail_worker(error);
        return NULL;
    }
    pthread_mutex_lock(&ru_mutex);
    memset(&ru_ready, 0, sizeof(ru_ready));
    snprintf(ru_ready.sha, sizeof(ru_ready.sha), "%s", expected);
    snprintf(ru_ready.tag, sizeof(ru_ready.tag), "%s", release->tag);
    snprintf(ru_ready.label, sizeof(ru_ready.label), "%s", release->label);
    ru_ready.size = release->asset_size;
    ru_status.percent = 100;
    ru_status.state = ROOTFS_UPDATE_READY;
    ru_worker_running = false;
    pthread_mutex_unlock(&ru_mutex);
    free(release);
    firmware_update_release_ota();
    return NULL;
}

static void reboot_after_install(void) {
#ifndef HOST_BUILD
    /* The install worker is not the LVGL thread: idle_shutdown_reboot_now()
     * only queues a timer on the UI loop, so calling it here left the new
     * image installed but the device still running. Use the worker-safe
     * handoff: it exits for the loader (which reboots) or syncs and reboots. */
    (void) idle_shutdown_reboot_handoff();
#endif
}

static void * install_worker(void * unused) {
    (void) unused;
    ru_ready_t ready;
    pthread_mutex_lock(&ru_mutex);
    ready = ru_ready;
    pthread_mutex_unlock(&ru_mutex);
    char error[160] = "";
    if (!install_image(RU_READY_PATH, ready.sha, ready.size, error, sizeof(error))) {
        fail_worker(error);
        return NULL;
    }
#ifdef HOST_BUILD
    finish_worker(ROOTFS_UPDATE_READY, 100);
#else
    reboot_after_install();
    fail_worker("The system image was written, but the restart did not happen. Restart manually.");
#endif
    return NULL;
}

static char ru_local_source[512];

static void * local_install_worker(void * unused) {
    (void) unused;
    char path[512];
    pthread_mutex_lock(&ru_mutex);
    snprintf(path, sizeof(path), "%s", ru_local_source);
    pthread_mutex_unlock(&ru_mutex);
    char error[160] = "";
    if (!install_image(path, NULL, 0, error, sizeof(error))) {
        fail_worker(error);
        return NULL;
    }
#ifdef HOST_BUILD
    finish_worker(ROOTFS_UPDATE_READY, 100);
#else
    reboot_after_install();
    fail_worker("The system image was written, but the restart did not happen. Restart manually.");
#endif
    return NULL;
}

static bool start_worker(void * (*fn)(void *), void * arg) {
    pthread_t thread;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 256 * 1024);
    bool ok = pthread_create(&thread, &attr, fn, arg) == 0;
    pthread_attr_destroy(&attr);
    return ok;
}

bool rootfs_update_start_check(void) {
    if (!firmware_update_claim_ota()) return false;
    pthread_mutex_lock(&ru_mutex);
    if (ru_worker_running) {
        pthread_mutex_unlock(&ru_mutex);
        firmware_update_release_ota();
        return false;
    }
    memset(&ru_status, 0, sizeof(ru_status));
    snprintf(ru_status.installed, sizeof(ru_status.installed), "%s", app_version_label());
    ru_status.state = ROOTFS_UPDATE_CHECKING;
    ru_worker_running = true;
    pthread_mutex_unlock(&ru_mutex);
    if (!start_worker(check_worker, NULL)) {
        fail_worker("Could not start the update check.");
        return false;
    }
    return true;
}

bool rootfs_update_start_download(void) {
    if (!firmware_update_claim_ota()) return false;
    pthread_mutex_lock(&ru_mutex);
    if (ru_worker_running || ru_status.state != ROOTFS_UPDATE_CHECKED) {
        pthread_mutex_unlock(&ru_mutex);
        firmware_update_release_ota();
        return false;
    }
    rootfs_update_release_t * release = malloc(sizeof(*release));
    if (!release) {
        pthread_mutex_unlock(&ru_mutex);
        firmware_update_release_ota();
        return false;
    }
    *release = ru_status.release;
    ru_status.state = ROOTFS_UPDATE_DOWNLOADING;
    ru_status.percent = 0;
    ru_worker_running = true;
    pthread_mutex_unlock(&ru_mutex);
    if (!start_worker(download_worker, release)) {
        free(release);
        fail_worker("Could not start the download.");
        return false;
    }
    return true;
}

bool rootfs_update_start_install(char * error, size_t error_size) {
    if (!firmware_update_claim_ota()) {
        if (error && error_size) snprintf(error, error_size, "Another update is already in progress.");
        return false;
    }
    pthread_mutex_lock(&ru_mutex);
    if (ru_worker_running || ru_status.state != ROOTFS_UPDATE_READY) {
        pthread_mutex_unlock(&ru_mutex);
        firmware_update_release_ota();
        if (error && error_size) snprintf(error, error_size, "No verified system image is ready to install.");
        return false;
    }
    ru_status.state = ROOTFS_UPDATE_INSTALLING;
    ru_status.percent = 0;
    ru_worker_running = true;
    pthread_mutex_unlock(&ru_mutex);
    if (!start_worker(install_worker, NULL)) {
        fail_worker("Could not start the installation.");
        if (error && error_size) snprintf(error, error_size, "Could not start the installation.");
        return false;
    }
    return true;
}

bool rootfs_update_scan_local(char * path, size_t path_size, char * error, size_t error_size) {
    if (!path || path_size == 0) return false;
    if (!card_mounted()) {
        snprintf(error, error_size, "Insert the SD card.");
        return false;
    }
    const char * board = app_board_model();
    if (!board || !board[0]) board = "r1";
    const char * channel = rootfs_update_channel();
    char exact[96];
    snprintf(exact, sizeof(exact), "compas-%s-%s.squashfs", board, channel);
    char prefix[64];
    snprintf(prefix, sizeof(prefix), "compas-%s-", board);
    DIR * dir = opendir(SD_ROOT_DIR);
    if (!dir) {
        snprintf(error, error_size, "Cannot read the SD card.");
        return false;
    }
    bool found = false;
    struct dirent * entry;
    while ((entry = readdir(dir)) != NULL) {
        const char * name = entry->d_name;
        size_t len = strlen(name);
        if (len < 9 || strcasecmp(name + len - 9, ".squashfs") != 0) continue;
        bool matches_exact = strcasecmp(name, exact) == 0;
        bool matches_prefix = strncasecmp(name, prefix, strlen(prefix)) == 0;
        if (!matches_exact && !matches_prefix) continue;
        char candidate[512];
        int n = snprintf(candidate, sizeof(candidate), "%s/%s", SD_ROOT_DIR, name);
        if (n <= 0 || (size_t) n >= sizeof(candidate)) continue;
        struct stat st;
        if (stat(candidate, &st) != 0 || !S_ISREG(st.st_mode) ||
            (uint64_t) st.st_size < RU_MIN_IMAGE_BYTES || (uint64_t) st.st_size > RU_MAX_IMAGE_BYTES)
            continue;
        if (strlen(candidate) >= path_size) continue;
        snprintf(path, path_size, "%s", candidate);
        found = true;
        if (matches_exact) break;
    }
    closedir(dir);
    if (!found) {
        snprintf(error, error_size, "No compas-%s-*.squashfs was found in the SD card root.", board);
        return false;
    }
    return true;
}

bool rootfs_update_start_local_install(const char * path, char * error, size_t error_size) {
    if (!path || !path[0]) {
        if (error && error_size) snprintf(error, error_size, "No system image was selected.");
        return false;
    }
    char validation[160] = "";
    if (!validate_squashfs(path, 0, validation, sizeof(validation))) {
        if (error && error_size) snprintf(error, error_size, "%s", validation);
        return false;
    }
    if (!firmware_update_claim_ota()) {
        if (error && error_size) snprintf(error, error_size, "Another update is already in progress.");
        return false;
    }
    pthread_mutex_lock(&ru_mutex);
    if (ru_worker_running) {
        pthread_mutex_unlock(&ru_mutex);
        firmware_update_release_ota();
        if (error && error_size) snprintf(error, error_size, "An update is already in progress.");
        return false;
    }
    snprintf(ru_local_source, sizeof(ru_local_source), "%s", path);
    ru_status.state = ROOTFS_UPDATE_INSTALLING;
    ru_status.percent = 0;
    ru_worker_running = true;
    pthread_mutex_unlock(&ru_mutex);
    if (!start_worker(local_install_worker, NULL)) {
        fail_worker("Could not start the installation.");
        if (error && error_size) snprintf(error, error_size, "Could not start the installation.");
        return false;
    }
    return true;
}

void rootfs_update_get_status(rootfs_update_status_t * out) {
    if (!out) return;
    pthread_mutex_lock(&ru_mutex);
    *out = ru_status;
    pthread_mutex_unlock(&ru_mutex);
}

bool rootfs_update_busy(void) {
    pthread_mutex_lock(&ru_mutex);
    bool busy = ru_worker_running;
    pthread_mutex_unlock(&ru_mutex);
    return busy || firmware_update_busy();
}

void rootfs_update_reset(void) {
    pthread_mutex_lock(&ru_mutex);
    if (!ru_worker_running) {
        memset(&ru_status, 0, sizeof(ru_status));
        memset(&ru_ready, 0, sizeof(ru_ready));
    }
    pthread_mutex_unlock(&ru_mutex);
}
