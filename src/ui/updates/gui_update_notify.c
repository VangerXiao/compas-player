#include "gui_update_notify.h"
#include "gui_updates.h"
#include "../application/gui.h"
#include "../appearance/gui_theme.h"
#include "../library/browse/gui_library.h"
#include "../plugins/manage/gui_plugin_store.h"
#include "../settings/gui_settings.h"
#include "../shell/gui_shell.h"
#include "../text/i18n/i18n.h"
#include "../widgets/builders/screen_builders.h"
#include "../../core/persistence/settings.h"
#include "../../network/firmware/firmware_ota.h"
#include "../../core/updates/rootfs_update.h"
#include "../../core/system/runtime/app_version.h"
#include "../../network/store/plugins/plugin_store.h"
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define CHECK_INTERVAL_SECONDS (24 * 60 * 60)
#define CLOCK_PLAUSIBLE_EPOCH 1767225600 /* 2026-01-01 00:00:00 UTC */
#define LOOK_SPACING_MS (60 * 1000)          /* between looks at whether a check is due */
#define ATTEMPT_SPACING_MS (15 * 60 * 1000) /* after a try, before the next one */

typedef enum { CHECK_NONE, CHECK_FIRMWARE, CHECK_PLUGINS } check_stage_t;
typedef enum { PROMPT_NONE, PROMPT_FIRMWARE, PROMPT_PLUGINS } prompt_kind_t;

static check_stage_t check_stage;
static prompt_kind_t prompt_kind;
static bool prompt_showing;
static bool open_firmware_pending; /* Updates screen is opening; start its online check next */
static bool looked;
static bool checked_since_boot; /* every start checks once, then once a day */
static uint32_t last_look_ms, look_spacing_ms;
static char firmware_version[64];

static gui_popup_t prompt_popup;
static lv_obj_t * prompt_title;
static lv_obj_t * prompt_body;

/* First boot of a modified build: one-button notice; the only way out is the
 * acknowledgement button (the backdrop has no click handler, so a back swipe
 * or tap outside does nothing). Keyed by release label so each new system image
 * warns once, while the same image does not nag on every boot. */
#ifdef HOST_BUILD
#define MODIFIED_ACK_PATH "./.compas/modified_build_ack"
#else
#define MODIFIED_ACK_PATH "/usr/data/.compas/modified_build_ack"
#endif
static gui_popup_t modified_popup;
static lv_obj_t * modified_title;
static bool modified_ack_checked;
static bool modified_acked;

static int64_t clock_now(void) {
    return (int64_t) time(NULL);
}

static bool check_due(void) {
    if (!checked_since_boot) return true;
    int64_t now = clock_now();
    int64_t last = current_settings.update_check_last;
    /* Without a real clock, the check at start is the only one. */
    if (now < CLOCK_PLAUSIBLE_EPOCH) return false;
    if (last > now) return true;
    return now - last >= CHECK_INTERVAL_SECONDS;
}

static void record_check(void) {
    checked_since_boot = true;
    int64_t now = clock_now();
    if (now < CLOCK_PLAUSIBLE_EPOCH) return;
    current_settings.update_check_last = now;
    settings_save_async(&current_settings);
}

/* The user is already on an update screen or running an update flow. */
static bool user_in_update_flow(void) {
    return gui_settings_updates_screen_open() || gui_plugin_store_screen_open() ||
           gui_plugin_store_operation_active() || gui_updates_firmware_ui_active();
}

static void start_plugin_check(void) {
    check_stage = plugin_store_refresh() ? CHECK_PLUGINS : CHECK_NONE;
}

/* Tries while Wi-Fi is up and a check is due, spaced so a failed or skipped
 * try does not hammer the network; a player that stays connected still
 * checks once a day. */
static void maybe_start_check(void) {
    if (!current_settings.auto_update_check || prompt_kind != PROMPT_NONE || !gui_shell_wifi_connected()) return;
    if (looked && lv_tick_elaps(last_look_ms) < look_spacing_ms) return;
    looked = true;
    last_look_ms = lv_tick_get();
    look_spacing_ms = LOOK_SPACING_MS;
    if (!check_due() || user_in_update_flow() || rootfs_update_busy() || plugin_store_busy()) return;
    look_spacing_ms = ATTEMPT_SPACING_MS;
    /* Old online firmware/player OTA is disabled in the multi-boot builds.
     * The card-rootfs updater is manual (Settings > Updates > Firmware update);
     * keep the automatic check for plugin updates only. */
    start_plugin_check();
}

static void queue_prompt(prompt_kind_t kind) {
    prompt_kind = kind;
    check_stage = CHECK_NONE;
    record_check();
}

static void poll_firmware_check(void) {
    if (gui_updates_firmware_ui_active()) { /* the user started their own check */
        check_stage = CHECK_NONE;
        return;
    }
    firmware_ota_status_t status;
    firmware_ota_get_status(&status);
    if (status.state == FIRMWARE_OTA_CHECKING) return;
    check_stage = CHECK_NONE;
    if (status.state != FIRMWARE_OTA_CHECKED && status.state != FIRMWARE_OTA_FAILED) return;
    firmware_ota_reset();
    if (status.state == FIRMWARE_OTA_FAILED) return; /* tried again later, silently */
    if (status.newer) {
        snprintf(firmware_version, sizeof(firmware_version), "%s", status.release.tag);
        queue_prompt(PROMPT_FIRMWARE);
    } else {
        start_plugin_check();
    }
}

static void poll_plugin_check(void) {
    plugin_store_status_t status;
    plugin_store_get_status(&status, NULL, 0);
    if (status.state == PLUGIN_STORE_REFRESHING) return;
    /* A store opened by the user in the meantime owns the result. */
    if (status.state == PLUGIN_STORE_READY && !gui_plugin_store_operation_active()) {
        if (plugin_store_update_count() > 0) queue_prompt(PROMPT_PLUGINS);
        else {
            check_stage = CHECK_NONE;
            record_check();
        }
        plugin_store_reset();
        return;
    }
    check_stage = CHECK_NONE;
    if (status.state == PLUGIN_STORE_FAILED && !gui_plugin_store_operation_active())
        plugin_store_reset();
}

static void hide_prompt(void) {
    gui_popup_hide(&prompt_popup);
    prompt_showing = false;
    prompt_kind = PROMPT_NONE;
}

/* Later on a new release still offers the plugin updates. */
static void prompt_later_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    bool firmware = prompt_kind == PROMPT_FIRMWARE;
    hide_prompt();
    if (firmware) start_plugin_check();
}

static void prompt_update_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    prompt_kind_t kind = prompt_kind;
    hide_prompt();
    if (kind == PROMPT_FIRMWARE) {
        gui_settings_open_updates();
        open_firmware_pending = true;
    } else if (kind == PROMPT_PLUGINS) {
        (void) gui_plugin_store_open_updates_and_update_all();
    }
}

static bool modified_build_acknowledged(void) {
    if (modified_ack_checked) return modified_acked;
    modified_ack_checked = true;
    modified_acked = false;
    const char * label = app_version_label();
    if (!label || !*label) return false;
    FILE * f = fopen(MODIFIED_ACK_PATH, "rb");
    if (!f) return false;
    char line[128] = "";
    bool ok = fgets(line, sizeof(line), f) != NULL;
    fclose(f);
    if (!ok) return false;
    char * end = line + strlen(line);
    while (end > line && (end[-1] == '\n' || end[-1] == '\r' || end[-1] == ' ' || end[-1] == '\t')) *--end = '\0';
    modified_acked = strcmp(line, label) == 0;
    return modified_acked;
}

static void modified_build_ack_write(void) {
    const char * label = app_version_label();
    if (!label || !*label) return;
    mkdir("/usr/data/.compas", 0755);
    char temp[sizeof(MODIFIED_ACK_PATH) + 8];
    snprintf(temp, sizeof(temp), "%s.tmp", MODIFIED_ACK_PATH);
    FILE * f = fopen(temp, "wb");
    bool ok = f && fprintf(f, "%s\n", label) > 0;
    if (f) {
        ok = fflush(f) == 0 && ok;
        ok = fsync(fileno(f)) == 0 && ok;
        ok = fclose(f) == 0 && ok;
    }
    if (!ok || rename(temp, MODIFIED_ACK_PATH) != 0) {
        unlink(temp);
        return;
    }
    modified_ack_checked = true;
    modified_acked = true;
}

static void modified_build_ack_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    modified_build_ack_write();
    gui_popup_hide(&modified_popup);
}

static void poll_modified_build(void) {
    if (!modified_popup.popup || gui_popup_is_visible(&modified_popup)) return;
    if (modified_build_acknowledged()) return;
    if (gui_navigation_transition_in_progress() || gui_popup_backdrop_visible() || user_in_update_flow()) return;
    gui_popup_show(&modified_popup);
}

void gui_update_notify_build_popup(void) {
    modified_popup.popup = build_confirm_popup(
        TR("Modified build notice"), LV_LABEL_LONG_WRAP, &modified_title,
        TR("This is a modified build of Compas. It may introduce unknown issues, and they are not caused by the original author."),
        TR("I understand"), accent_lv_color(), modified_build_ack_cb, NULL,
        NULL, lv_color_white(), NULL, NULL, NULL, &modified_popup.backdrop);
    prompt_popup.popup = build_confirm_popup_with_labels(
        "", LV_LABEL_LONG_WRAP, &prompt_title, "", &prompt_body, TR("Update now"), NULL, accent_lv_color(),
        prompt_update_cb, NULL, TR("Later"), lv_color_white(), prompt_later_cb, NULL, prompt_later_cb,
        &prompt_popup.backdrop);
}

void gui_update_notify_teardown(void) {
    gui_popup_teardown(&modified_popup);
    modified_title = NULL;
    modified_ack_checked = false;
    gui_popup_teardown(&prompt_popup);
    prompt_title = prompt_body = NULL;
    prompt_showing = false;
    open_firmware_pending = false;
}

static void show_prompt(void) {
    if (prompt_kind == PROMPT_FIRMWARE) {
        lv_label_set_text(prompt_title, TR("Compás update"));
        lv_label_set_text_fmt(prompt_body, TR("%s is available."), firmware_version);
    } else {
        lv_label_set_text(prompt_title, TR("Plugin updates"));
        lv_label_set_text(prompt_body, TR("Updates are available for your plugins."));
    }
    gui_popup_show(&prompt_popup);
    prompt_showing = true;
}

static void poll_prompt(void) {
    if (prompt_showing) {
        /* Yield to anything that takes over the screen; the prompt returns when it is idle again. */
        if (!gui_popup_is_visible(&prompt_popup)) prompt_showing = false;
        else if (gui_library_prompts_taken_over() || user_in_update_flow()) {
            gui_popup_hide(&prompt_popup);
            prompt_showing = false;
        }
        return;
    }
    if (prompt_kind == PROMPT_NONE || !prompt_popup.popup || user_in_update_flow() ||
        !gui_library_prompts_idle()) return;
    show_prompt();
}

void gui_update_notify_poll(void) {
    poll_modified_build();
    if (!modified_build_acknowledged()) return;
    if (open_firmware_pending && !gui_navigation_transition_in_progress()) {
        open_firmware_pending = false;
        gui_updates_start_firmware_online();
    }
    if (check_stage == CHECK_FIRMWARE) poll_firmware_check();
    else if (check_stage == CHECK_PLUGINS) poll_plugin_check();
    else maybe_start_check();
    poll_prompt();
}
