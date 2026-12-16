// `update`, between its two halves: update.cpp (writing an image over the
// firmware, from-file, rollback, the report at boot) and update_net.cpp (check
// and install over the network, which an image without Wi-Fi leaves out and
// net_off.cpp stands in for).
#ifndef RPC_UPDATE_H
#define RPC_UPDATE_H

#include <stdint.h>
#include <stddef.h>

// Where a download is staged as a file, and where the manifest it came with is
// kept. update_report_boot removes both once the new firmware has started.
#define IMAGE_PATH    "/os/update.bin"
#define MANIFEST_PATH "/os/update.json"
#define SIG_PATH      "/os/update.sig"

// Stage `path` and copy it over the firmware. Does not return when it works.
bool update_apply_file(const char *path, const char *to_version, bool at_boot);

#if RPC_AB
// A/B (RP2350): the firmware an update replaced stays in the other partition.
// The record of it (partition, length, SHA-256, version) and going back to it.
void update_ab_forget(void);
// True when a previous firmware is recorded for the other partition; with
// `verify`, only when the bytes there still match it.
bool update_ab_prev(int *part, char *ver, uint32_t vcap, bool verify);
// Restart into it. Does not return when it works.
bool update_ab_switch_back(bool at_boot);
// An update written into the other partition as it downloads, for when the
// filesystem has no room for the image (update_net.cpp). begin gives up what that
// partition kept and opens it (nullptr: it cannot); apply runs the checks and
// restarts into it, once the caller has matched the image and committed it.
struct StageStream;
StageStream *update_stream_begin(void);
bool update_apply_streamed(uint32_t size, const char *to_version);
#endif

#ifdef ESP_PLATFORM
// The other app partition, when it holds a firmware that would start: its version
// ("build N") and partition label. What the ladder's firmware rung starts.
bool update_other_app(char *ver, size_t vcap, char *label, size_t lcap);
#endif

// update check, and update install [--force] [--yes] [--unsigned].
int update_check(bool quiet);
int update_online(bool force, bool yes, bool unsigned_ok);
// For the next update_online: install this variant ("btc", "standard") instead of
// the one running. "" clears it.
void update_set_variant(const char *v);

// The images and modules the release offers this board, one call per entry, from
// the board's own list (images-<board>.json, every published variant and module)
// or, where a release has none, latest.json. `variant` is "standard" or the image's
// name after the board ("btc-nosd"); nullptr for a module (kind "module").
// Checked against its signature first, as an install is, unless `unsigned_ok`.
#include "repoindex.h"
typedef bool (*UpdateImageFn)(void *ctx, const RepoEntry *e, const char *variant);
bool update_images(UpdateImageFn cb, void *ctx, bool unsigned_ok);
// Download what `e` names to IMAGE_PATH, check it against its SHA-256 and size, and
// note it as the change waiting for the next reboot. False (said) when any of that
// fails; nothing is left behind.
bool update_fetch_pending(const RepoEntry *e, const char *variant);
// Whether this board can download a firmware image at all: a Pico W's filesystem
// (384 KB) cannot hold one.
bool update_can_download_image(void);
// 0 on a board whose filesystem can never hold an image (the Pico W), so code
// that would download one is left out there (os/CMakeLists.txt).
#ifndef RPC_OTA_IMAGES
#define RPC_OTA_IMAGES 1
#endif
// 0 where the board does not switch images itself for `features add|remove` (the
// RP2040 boards, os/CMakeLists.txt): the code that would is left out.
#ifndef RPC_FEATURE_SWITCH
#define RPC_FEATURE_SWITCH 1
#endif

// A change of features waiting for a restart (`features add|remove`, featurescmd.cpp).
// The image is downloaded and checked now, kept at IMAGE_PATH, and written over the
// firmware by the next `reboot`: the moment a person chose, not in the middle of
// whatever they were doing. The record is "variant,version,sha256".
#define PENDING_KEY   "Update.Pending"
// Note the image at IMAGE_PATH as the one to switch to at the next reboot.
void update_pending_set(const char *variant, const char *version, const char *sha256);
// The waiting change, if any: false when there is none (or its image has gone).
bool update_pending_get(char *variant, unsigned vcap, char *version, unsigned vercap);
// Forget it, and remove the image.
void update_pending_cancel(void);
// Called by `reboot`: when a change is waiting, check its image again and write it
// over the firmware, restarting into it. Returns only when there was nothing to do,
// or the image no longer checks out (said, and forgotten): the caller restarts as
// it would have.
void update_pending_apply(void);

// "stable" or "rolling": the release list this board follows (core/updchan.h).
const char *update_channel(void);

#endif  // RPC_UPDATE_H
