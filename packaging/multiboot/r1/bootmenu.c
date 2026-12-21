/* Boot menu for the R1: one frame per target, blitted straight to the
 * framebuffer, plus a countdown bar drawn in code.
 *
 * The menu shows no text at all: every row is the system's own logo, and the
 * remaining time is a bar along the bottom edge. That keeps it language-free --
 * one image serves every user, with no per-language assets.
 *
 * Runs from the HiByOS boot hook (S20switch) before the system starts, picks a
 * target, and writes it to the path given on the command line. Any failure --
 * no framebuffer, no input device, no frames -- exits non-zero so the hook can
 * fall back to the marker file it already has.
 *
 *   bootmenu <marker-file> [timeout-seconds]
 *
 * Keys: VOL+ / VOL- move, any other key confirms. The bar disappears for good as
 * soon as a key is pressed, so a deliberate choice never times out.
 */
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define WIDTH   480
#define HEIGHT  800
#define FRAME_BYTES (WIDTH * HEIGHT * 3)
#define FRAME_DIR "/usr/share/bootmenu"

/* The countdown is a thin bar along the bottom edge: it shrinks as time passes,
 * and the first key press removes it for good, so the menu then waits for the
 * user. Nothing on screen is written, which is why the menu needs no text and
 * therefore no language. */
#define BAR_X 40
#define BAR_Y 756
#define BAR_W (WIDTH - 2 * BAR_X)
#define BAR_H 8
#define BAR_R 86
#define BAR_G 170
#define BAR_B 230

#define BG_R 12
#define BG_G 14
#define BG_B 18

static const char * const TARGETS[] = { "stock", "compas", "sonix", "rockbox", "gabagool", "shelf" };
#define OPTION_COUNT (int)(sizeof(TARGETS) / sizeof(TARGETS[0]))

static int fb_fd = -1;
static uint8_t * fb_map;
static size_t fb_size;
static struct fb_var_screeninfo var;
static struct fb_fix_screeninfo fix;
static int bpp;

static int open_framebuffer(void) {
    fb_fd = open("/dev/fb0", O_RDWR);
    if (fb_fd < 0) return -1;
    if (ioctl(fb_fd, FBIOGET_VSCREENINFO, &var) < 0) return -1;
    if (ioctl(fb_fd, FBIOGET_FSCREENINFO, &fix) < 0) return -1;
    bpp = var.bits_per_pixel;
    if (bpp != 16 && bpp != 32) return -1;
    fb_size = fix.smem_len;
    fb_map = mmap(NULL, fb_size, PROT_READ | PROT_WRITE, MAP_SHARED, fb_fd, 0);
    if (fb_map == MAP_FAILED) { fb_map = NULL; return -1; }
    return 0;
}

static void put_pixel(unsigned x, unsigned y, uint8_t r, uint8_t g, uint8_t b) {
    if (x >= WIDTH || y >= HEIGHT) return;
    uint8_t * p = fb_map + (size_t)y * fix.line_length + (size_t)x * (bpp / 8);
    if (bpp == 32) {
        uint32_t v = (0xffu << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
        memcpy(p, &v, 4);
    } else {
        uint16_t v = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
        memcpy(p, &v, 2);
    }
}

static int blit_rgb24(const char * path, int dx, int dy, int w, int h) {
    FILE * f = fopen(path, "rb");
    if (!f) return -1;
    static uint8_t row[WIDTH * 3];
    size_t row_bytes = (size_t)w * 3;
    for (int y = 0; y < h; y++) {
        if (fread(row, 1, row_bytes, f) != row_bytes) { fclose(f); return -1; }
        for (int x = 0; x < w; x++) {
            put_pixel((unsigned)(dx + x), (unsigned)(dy + y), row[x * 3], row[x * 3 + 1], row[x * 3 + 2]);
        }
    }
    fclose(f);
    return 0;
}

static int draw_frame(int index) {
    char path[128];
    snprintf(path, sizeof(path), FRAME_DIR "/bootmenu_%d.raw", index);
    return blit_rgb24(path, 0, 0, WIDTH, HEIGHT);
}

/* remaining/total are milliseconds. The whole track is repainted each time, so
 * a shrinking bar also erases the longer one drawn before it. */
static void draw_progress(int remaining, int total) {
    for (int j = 0; j < BAR_H; j++)
        for (int i = 0; i < BAR_W; i++)
            put_pixel((unsigned)(BAR_X + i), (unsigned)(BAR_Y + j), BG_R, BG_G, BG_B);
    if (remaining <= 0 || total <= 0) return;
    int w = (int)((long)BAR_W * remaining / total);
    if (w <= 0) return;
    for (int j = 0; j < BAR_H; j++)
        for (int i = 0; i < w; i++)
            put_pixel((unsigned)(BAR_X + i), (unsigned)(BAR_Y + j), BAR_R, BAR_G, BAR_B);
}

static int open_inputs(int fds[], int cap) {
    int n = 0;
    for (int i = 0; i < 8 && n < cap; i++) {
        char path[32];
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd >= 0) fds[n++] = fd;
    }
    return n;
}

/* True when a menu key is already held down: that is how the menu is
 * requested. The power key is ignored -- the device is usually still held by
 * it when the hook runs, and that must not open the menu by accident. */
static int any_key_down(int fds[], int n) {
    static const unsigned codes[] = {
        KEY_VOLUMEUP, KEY_VOLUMEDOWN, KEY_NEXTSONG, KEY_PREVIOUSSONG,
        KEY_PLAYPAUSE, KEY_ENTER,
    };
    for (int i = 0; i < n; i++) {
        uint8_t keys[KEY_CNT / 8 + 1];
        memset(keys, 0, sizeof(keys));
        if (ioctl(fds[i], EVIOCGKEY(sizeof(keys)), keys) < 0) continue;
        for (size_t c = 0; c < sizeof(codes) / sizeof(codes[0]); c++) {
            unsigned code = codes[c];
            if (keys[code / 8] & (1u << (code % 8))) return 1;
        }
    }
    return 0;
}

/* Returns 1 for volume up, -1 for volume down, 2 for confirm, 0 for nothing. */
static int poll_keys(int fds[], int n) {
    fd_set set;
    FD_ZERO(&set);
    int maxfd = -1;
    for (int i = 0; i < n; i++) { FD_SET(fds[i], &set); if (fds[i] > maxfd) maxfd = fds[i]; }
    struct timeval tv = { 0, 200000 };
    int rc = select(maxfd + 1, &set, NULL, NULL, &tv);
    if (rc <= 0) return 0;

    int action = 0;
    for (int i = 0; i < n; i++) {
        if (!FD_ISSET(fds[i], &set)) continue;
        struct input_event ev;
        while (read(fds[i], &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
            if (ev.type != EV_KEY || ev.value != 1) continue;
            switch (ev.code) {
                case KEY_VOLUMEUP:   action = 1; break;
                case KEY_VOLUMEDOWN: action = -1; break;
                default:             if (!action) action = 2; break;
            }
        }
    }
    return action;
}

static int write_marker(const char * path, const char * target) {
    FILE * f = fopen(path, "w");
    if (!f) return -1;
    int ok = fputs(target, f) >= 0 && fputc('\n', f) != EOF;
    ok = (fflush(f) == 0) && ok;
    ok = (fsync(fileno(f)) == 0) && ok;
    ok = (fclose(f) == 0) && ok;
    return ok ? 0 : -1;
}

static double elapsed_since(const struct timespec * start) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)(now.tv_sec - start->tv_sec) + (now.tv_nsec - start->tv_nsec) / 1e9;
}

int main(int argc, char ** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <marker-file> [timeout]\n", argv[0]);
        return 2;
    }
    const char * marker = argv[1];
    int timeout = argc > 2 ? atoi(argv[2]) : 10;
    if (timeout <= 0) timeout = 10;

    if (open_framebuffer() != 0) { fprintf(stderr, "bootmenu: no framebuffer\n"); return 1; }

    int fds[8];
    int n = open_inputs(fds, 8);
    if (n == 0) { fprintf(stderr, "bootmenu: no input devices\n"); return 1; }

    if (!any_key_down(fds, n)) return 3;

    int selected = 0;
    FILE * m = fopen(marker, "r");
    if (m) {
        char buf[32] = "";
        if (fscanf(m, "%31s", buf) == 1) {
            for (int i = 0; i < OPTION_COUNT; i++) if (!strcmp(buf, TARGETS[i])) selected = i;
        }
        fclose(m);
    }

    if (draw_frame(selected) != 0) { fprintf(stderr, "bootmenu: frames missing\n"); return 1; }

    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    int total_ms = timeout * 1000;
    int shown = -1;
    int interacted = 0;
    int confirmed = 0;

    while (!confirmed) {
        if (!interacted) {
            int left_ms = total_ms - (int)(elapsed_since(&start) * 1000.0);
            if (left_ms < 0) left_ms = 0;
            if (left_ms != shown) {
                shown = left_ms;
                if (left_ms > 0) {
                    draw_progress(left_ms, total_ms);
                } else {
                    draw_progress(0, total_ms);
                    break;
                }
            }
        }

        int action = poll_keys(fds, n);
        if (action == 2) { confirmed = 1; break; }
        if (action == 1 || action == -1) {
            interacted = 1;
            selected = (selected + (action > 0 ? OPTION_COUNT - 1 : 1)) % OPTION_COUNT;
            /* draw_frame repaints the bar area with the background, so the bar
             * is gone on the first key press and never comes back. */
            draw_frame(selected);
        }
    }

    for (int i = 0; i < n; i++) close(fds[i]);
    return write_marker(marker, TARGETS[selected]) == 0 ? 0 : 1;
}
