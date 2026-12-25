/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Firmware update over the air, from this project's GitHub releases.
 *
 * WHY A RELEASE AND NOT A BRANCH. A device that follows a branch installs
 * whatever was pushed last, including a commit that was never meant for
 * hardware. A release is a deliberate act with a tag on it, so publishing one
 * is the only way to move devices.
 *
 * WHICH BINARY. Assets are named ups-adaptor-<target>.bin, and the target
 * comes from BOARD_OTA_TARGET. The two boards have different pin maps: a Rev A
 * image on a dev board drives GPIO4 as a VBUS enable that is not there, and a
 * dev board image on Rev A never raises VBUS at all, so the UPS never enumerates.
 * An asset for this device's target must exist or nothing is installed.
 *
 * ROLLBACK. The new image is written to the unused slot and booted. It must
 * then reach a working state and call ota_confirm(); if it panics or is reset
 * before that, the bootloader reverts to the previous slot. A device in a
 * closet cannot be recovered by hand, so this is not optional.
 */
#ifndef UPSA_OTA_H
#define UPSA_OTA_H

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

typedef enum {
    OTA_IDLE = 0,
    OTA_CHECKING,       /* asking GitHub what the latest release is */
    OTA_AVAILABLE,      /* a different version exists for this target */
    OTA_UP_TO_DATE,
    OTA_DOWNLOADING,
    OTA_INSTALLED,      /* written and verified; reboot to run it */
    OTA_FAILED,
    /* The published release exists but its image is built for another board,
     * so this device will not install it however many times it is asked. A
     * state of its own rather than a flavour of OTA_FAILED, because nothing
     * the owner can do here will help and the page should stop offering a
     * button that only dead-ends. */
    OTA_INCOMPATIBLE,
} ota_state_t;

/* CONSENT. Two separate things, and only one of them happens on its own:
 *
 *   CHECKING  asks GitHub what the latest release is. Off unless enabled, and
 *             the status page says plainly that it contacts github.com -- a
 *             device on a private network reaching the internet on a timer is
 *             the owner's decision, not ours.
 *   INSTALLING  never happens automatically unless the owner asked for it. It
 *             writes flash and reboots a device that something in the house
 *             may be depending on, and no amount of confidence in a release
 *             justifies doing that unasked. The one way to ask is the
 *             "release candidates" switch on the page (rc_opt below).
 *
 * So without that switch the most this can do by itself is notice, and say so.
 */
/* Which releases a board follows, set by the fleet server's heartbeat reply:
 *   PRODUCTION  full releases, offered; the owner presses Install. With the
 *               owner's release candidates switch on, candidates too, and
 *               whatever is newer is installed automatically.
 *   DEBUG       the one release the project names as stable enough (target),
 *               normally a release candidate; installed automatically.
 *   DEV         the newest build of any kind (-dev, -rc, release), or the
 *               target if one is named; installed automatically.
 * A board that never hears from the server is PRODUCTION. */
typedef enum { OTA_CH_PRODUCTION = 0, OTA_CH_DEBUG = 1, OTA_CH_DEV = 2 } ota_channel_t;

typedef struct {
    ota_state_t state;
    char  running[48];     /* version this firmware was built as */
    char  latest[48];      /* newest release tag seen, "" if unknown */
    char  error[96];       /* why the last attempt failed, "" if none */
    int   progress;        /* 0-100 while downloading */
    bool  pending_verify;  /* running from a freshly installed image */
    bool  auto_check;      /* permitted to ask GitHub on a timer */
    bool  checked_once;    /* has ever completed a check this boot */
    /* Running something that is not a release: a local build, stamped with a
     * commit hash rather than a tag. Every published release then "differs",
     * so one is offered as an update -- usually an OLDER one, which would
     * throw away whatever is being tested. The offer stands, because
     * returning a test board to a release is legitimate, but the page makes
     * it quiet rather than a red alert. */
    bool  dev_build;
    /* A tag this board downloaded and then refused on identity, "" if none.
     * Kept so the twelve-hourly check stops re-offering an image that was
     * already rejected once. Deliberately not persisted: the usual fix is to
     * re-upload the asset under the same tag, and a memory that survived a
     * reboot would keep refusing the corrected file. An explicit check from
     * the page clears it, so a person is never stuck. */
    char  refused[48];
    ota_channel_t channel;
    char  target[32];      /* the release the server names, "" for none      */
    /* Install what the channel offers without waiting for a person: dev and
     * debug boards, which are the project's own. Never over a local build,
     * never twice for a release that failed to take. */
    bool  auto_install;
    /* The owner's own choice, from the page: on a production board, take
     * release candidates as well as full releases (GitHub #23). Separate from
     * the fleet's channel, which never changes it. With it on, a release
     * newer than the running one is installed without waiting for Install. */
    bool  rc_opt;
} ota_status_t;

/* Called with true before an update starts downloading and with false once
 * it is over, however it ended. main.c points it at ups_hid_quiet(): writing
 * flash with UPS USB traffic in flight crashed v0.14.4 on every attempt. */
void ota_set_quiet_hook(esp_err_t (*hook)(bool quiet));

esp_err_t ota_start(void);              /* start the worker task */
void      ota_get(ota_status_t *out);

/* The latest release's notes, abridged: its "What changed" bullets as
 * newline-separated items (at most six, each cut to fit), and the release
 * page's URL for the rest. Empty until a check has succeeded, and empty notes
 * when the release body has no such list. Kept out of ota_status_t so the
 * status page's per-poll copy does not carry a kilobyte it rarely needs. */
void ota_get_notes(char *tag, size_t tag_cap, char *url, size_t url_cap,
                   char *notes, size_t notes_cap);
esp_err_t ota_check(void);              /* ask GitHub, non-blocking */
esp_err_t ota_install(void);            /* download and write, non-blocking */
/* Put off automatic installs while a crash log waits to be sent; false looks
 * again at once if one was put off. Ends by itself 3 minutes after boot. A
 * person pressing Install is never held. */
void ota_hold_auto_install(bool hold);

/* Install an image uploaded from the page, for a board with no internet access
 * (GitHub #19). The web server streams the request body through these, in
 * order, on its own task:
 *
 *   ota_upload_begin(size) -> ota_upload_write(chunk)... -> ota_upload_end(complete)
 *
 * The same gates as a pulled update: nothing while the running image is on
 * trial or another install is in progress; the image must name this board
 * (BOARD_IMAGE_NAME), checked from its own descriptor before a byte is written
 * to the spare slot; and esp_ota_end() checks the signature in a signed build,
 * so a board on a release takes only images signed with the project's key. The
 * new image boots on trial and rolls back by itself, as after any update.
 * Unlike a pulled update there is no published tag to hold the version to: the
 * signature is what vouches for the file. Every call that fails fills `why`
 * with a sentence for the page and leaves the running firmware untouched;
 * after a failed begin or write, call ota_upload_end(false) to release. */
esp_err_t ota_upload_begin(size_t size, char *why, size_t why_cap);
esp_err_t ota_upload_write(const void *data, size_t len, char *why, size_t why_cap);
esp_err_t ota_upload_end(bool complete, char *why, size_t why_cap);

/* Permit or forbid the periodic check. Stored in NVS, so it survives a reboot
 * and an update. With it off nothing is installed automatically either. */
esp_err_t ota_set_auto_check(bool enabled);

/* Release candidates on a production board (rc_opt above). Stored in NVS; a
 * change triggers a check, and a newer release found is installed. */
esp_err_t ota_set_rc_opt(bool enabled);

/* From the fleet heartbeat. Persisted, so a board keeps its channel when the
 * server cannot be reached; flash is written only when something changes, and
 * a change triggers a check. target must look like a tag (v0.09-rc2) or "". */
esp_err_t ota_set_channel(ota_channel_t ch, const char *target, bool auto_install);
const char *ota_channel_name(ota_channel_t ch);

/* Evidence that the board works, for the confirm gate below: a completed
 * HTTPS round trip is as good as the three served requests it asks for. */
void      ota_note_proven(void);

/* One TLS connection at a time, board-wide. A handshake and its record buffers
 * are the largest thing this firmware allocates; the update check and the
 * fleet heartbeat each take this first, so their peaks never add up. The
 * update check waits for it; the heartbeat only tries, and goes later. */
bool      ota_tls_take(uint32_t wait_ms);
void      ota_tls_give(void);

/* Marks the running image good and cancels the pending rollback -- but only
 * once the device has EARNED it. Returns true when the image is confirmed (or
 * was never on trial), false while it still has conditions left to meet.
 *
 * THE RETURN VALUE IS THE POINT. This used to return void, and its caller
 * called it once, the moment Wi-Fi associated, and latched a local "confirmed"
 * flag whether or not anything had been confirmed. The gate below refuses an
 * image five seconds into its life, correctly -- and was then never asked
 * again, so the rollback stayed armed for the life of the image and any power
 * cut downgraded the device to the version it had just replaced. Keep calling
 * this until it returns true.
 *
 * The first version confirmed as soon as Wi-Fi associated. That is worthless
 * against the bugs that actually shipped here: a handler table too small to
 * register, and a web server stack too small to answer. Both let the device
 * boot, associate, and confirm itself as healthy seconds before the first
 * request killed it -- cancelling the rollback that existed to catch exactly
 * that. Associating proves the radio works, nothing more. */
bool      ota_confirm(void);

/* The owner says the image is good, from the page (GitHub #25), so a restart
 * they need now (a new address, IPv6, a name) does not take them back to the
 * old version. Their pressing a button on the page is itself the evidence
 * ota_confirm() waits for, but not in the first OTA_KEEP_MIN_UPTIME_S: a crash
 * on the first request, the first update check (a minute in, the largest
 * allocation this firmware makes) and the 60 s USB-hang restart all still get
 * their rollback. A fault that first shows between then and the five minutes
 * ota_confirm() waits is not covered once the owner keeps: that is the trade
 * they are making, and the page says so.
 * ESP_OK when the image is (or already was) confirmed, ESP_ERR_INVALID_STATE
 * while too early or before ota_start(), ESP_FAIL if marking it failed. */
#define OTA_KEEP_MIN_UPTIME_S  120
esp_err_t ota_keep(void);

/* Seconds until ota_confirm() confirms on uptime alone (it also wants three
 * served requests, which a page being looked at supplies at once), and until
 * ota_keep() is allowed. Both 0 when nothing is on trial. */
uint32_t  ota_trial_left_s(void);
uint32_t  ota_keep_in_s(void);

/* Evidence that the web server is not merely listening but answering. Called
 * by the HTTP layer on each completed request, by the NUT server, by the SNMP
 * agent on each answer to a known community and by /metrics: whichever of
 * them a board is watched through has to be able to confirm an update. */
void      ota_note_request_served(void);

#endif /* UPSA_OTA_H */
