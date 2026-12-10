// Can this board run a package the repository lists, before anything is downloaded?
//
// A repository entry can say three things about what it needs, besides the
// processor (repo_pick_build answers that):
//
//   "minos": "2.0.1130"    the oldest RPCortex it runs on (MAJOR.MINOR.BUILD, as
//                          `ver` shows it without the v and the label)
//   "needs": "tunnel,tabs" firmware features it cannot work without, by the names
//                          `features` uses
//   "abi":   "1.37"        the package API its build was made against; a newer
//                          minor, or another major, is refused by the loader
//
// All three are plain strings ON PURPOSE: every v2 firmware so far reads an entry
// as "key": "value" pairs and skips a key it does not know (repoindex.cpp), so a
// repository can start publishing them without breaking a board that predates
// them. Such a board installs the package and the loader or the package itself
// refuses it later, as before.
//
// Host-tested in os/host/pkgcompat_test.cpp.
#ifndef RPC_PKGCOMPAT_H
#define RPC_PKGCOMPAT_H

#include <stddef.h>
#include "repoindex.h"

enum PkgCompat {
    PKGCOMPAT_OK = 0,
    PKGCOMPAT_NEEDS_OS,        // minos is newer than this firmware
    PKGCOMPAT_NEEDS_API,       // abi is newer (or another major) than this firmware's
    PKGCOMPAT_NEEDS_FEATURE,   // a name in needs is not in this image
};

// What this board is: its version as the updater compares it ("2.0.1123"), its
// package API, and its features as `features_list()` gives them (space or comma
// separated).
struct PkgHost {
    const char *os;
    int api_major, api_minor;
    const char *features;
};

// `base_picked` says the build this board would download is the entry's own url
// (the one `abi` describes); for another build in `builds` the loader still
// checks the header, but the index has no number for it here.
//
// `what` receives the thing that is missing: the version, the API or the feature.
PkgCompat pkgcompat_check(const RepoEntry *e, bool base_picked, const PkgHost *h,
                          char *what, size_t cap);

// "1.37" -> 1, 37. False for anything else ("rpc 1.0", a WebAssembly entry's).
bool pkgcompat_parse_abi(const char *s, int *major, int *minor);

// The index's "format" number, 0 when it does not say. Read from the top level
// only, before "packages".
int repo_index_format(const char *buf, unsigned long len);

// The newest index format this firmware understands in full.
#define REPO_FORMAT_KNOWN 3

#endif
