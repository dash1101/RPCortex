// Update channels: which release list a board follows.
//
//   rolling   every release, beta and rc included (releases/latest.json)
//   stable    milestone releases only, v2.0 "Vela II" first (releases/stable.json)
//
// The channel is the registry's Update.Channel when that is one of the two;
// otherwise it follows the image: a labelled build (-beta, -rc) is rolling, a
// final one is stable. So a board installed from a milestone stays on
// milestones, and a tester's board keeps getting every build, with nobody
// having to set anything.
#pragma once
#include <stdbool.h>

#define UPDCHAN_STABLE  "stable"
#define UPDCHAN_ROLLING "rolling"

// The channel in force, from the registry value (may be null or "") and this
// image's label (RPC_OS_SUFFIX: "" when final).
const char *updchan_pick(const char *reg_value, const char *os_suffix);

// True for "stable" and "rolling", the only names Update.Channel takes.
bool updchan_valid(const char *name);

// The release list for `channel`: `rolling_url` (the latest.json one) as it is,
// or with its last path part replaced by stable.json. False if it does not fit.
bool updchan_manifest_url(const char *channel, const char *rolling_url, char *out, unsigned cap);

// The board's own list of everything the release offers it (every published
// variant of its image, and the modules): images-<board>.json beside the
// channel's list, under stable/ for the stable channel. latest.json stays as it
// was, small, for the firmware already out there: it reads no more than 4 KB.
bool updchan_images_url(const char *channel, const char *rolling_url, const char *board,
                        char *out, unsigned cap);
