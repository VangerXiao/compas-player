#ifndef REBOOT_HANDOFF_H
#define REBOOT_HANDOFF_H

#include <stdbool.h>

typedef enum {
    REBOOT_HANDOFF_UNAVAILABLE,
    REBOOT_HANDOFF_SIGNAL_SETUP_FAILED,
    REBOOT_HANDOFF_REQUEST_FAILED,
    REBOOT_HANDOFF_REQUESTED
} reboot_handoff_result_t;

/* Ask BusyBox init to run its orderly shutdown path. The optional hook runs
 * after signal setup but before notifying init, so a supervisor can close
 * writable trace descriptors before shutdown hooks unmount storage. Returns
 * after a successful request's bounded grace period; callers then use their
 * normal raw-reboot fallback. */
reboot_handoff_result_t reboot_request_orderly_shutdown(void (*before_request)(void));

/* True when a squashfs root is loop-mounted from the TF card (multi-boot).
 * Such a root cannot be cleaned up by init in reasonable time, so callers
 * reboot directly instead of waiting for the orderly shutdown path. */
bool reboot_root_is_loop_backed(void);

#endif
