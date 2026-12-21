// The package repository, between its two halves: pkgrepo.cpp (the catalogue,
// which works offline) and pkgfetch.cpp (everything that downloads). Both are in
// every image: without Wi-Fi a download goes through the bridge (LINK.md), when a
// host on the console offers it.
#ifndef RPC_PKGREPO_H
#define RPC_PKGREPO_H

#include <stddef.h>
#include <stdint.h>
#include "repoindex.h"

// Largest repository index read into memory at once.
#define INDEX_MAX  16384

// The architecture this image runs.
#if PICO_RP2040
#define MY_ARCH "armv6m"
#elif defined(ESP_PLATFORM)
// No native package for it (ESP32.md): "xtensa" matches no ARM build, so an ARM one is
// refused before it is downloaded and a package's wasm build is picked instead
// (repo_pick_build). The same name link's HELLO gives.
#define MY_ARCH "xtensa"
#else
#define MY_ARCH "armv8m"
#endif

// --- pkgrepo.cpp ------------------------------------------------------------

// Whether a package built for `arch` (one name or a comma list) runs here.
bool arch_runs_here(const char *arch);

// What the build `b` of `e` needs of this firmware that it does not have
// (pkgcompat.h): PKGCOMPAT_OK, or why not, with the missing thing in `what`.
#include "pkgcompat.h"
PkgCompat repo_compat(const RepoEntry *e, const RepoBuild *b, char *what, size_t cap);
// The two lines that say so and what to do about it, for pkg install and upgrade.
void repo_compat_explain(const RepoEntry *e, PkgCompat c, const char *what);
// The short form for a listing: "needs 2.0.1130", "needs tunnel".
void repo_compat_tag(PkgCompat c, const char *what, char *out, size_t cap);
// The cache file for the index-th repository.
void cache_path(int index, char *out, size_t cap);
// Load the first repository's cached index, or say there is none.
bool require_index(char **buf, uint32_t *len);
// Search every cached repository in order; earlier ones win a name collision.
bool find_in_any_repo(const char *name, RepoEntry *out);
// The entry whose `replaces` lists `name` (the package it was renamed to).
bool find_replacement_in_any_repo(const char *name, RepoEntry *out);
void walk_all_repos(RepoEntryFn cb, void *ctx);
// Each configured repository URL, in order.
typedef bool (*RepoUrlFn)(void *ctx, const char *url, int index);
int  repo_each(RepoUrlFn cb, void *ctx);

// --- pkgfetch.cpp ------------------------------------------------------------

int pkg_fetch_update(void);                       // pkg update
int pkg_fetch_install(const char *name);          // pkg install <name>
int pkg_fetch_upgrade(void);                      // pkg upgrade

// --- httptransport.cpp, beside the TLS roots; net_off.cpp without Wi-Fi --------

int pkg_fetch_certs(int argc, char **argv);       // pkg certs [install]

#endif  // RPC_PKGREPO_H
