// Reading the package repo's index.json, without a JSON library.
//
// The index has one fixed shape and this only ever reads five fields from it, so
// a general parser would be a lot of code to solve a problem nobody has. This is
// a scanner: it finds `"key": "value"` pairs inside object boundaries and hands
// back one entry at a time.
//
// Deliberately tolerant about layout — whitespace, key order, unknown extra
// fields, minified or pretty-printed all read the same — and deliberately strict
// about size: every field lands in a fixed buffer, and a value too long to hold
// is a rejected entry rather than a truncated one. A truncated URL is a request
// to somewhere real and wrong.
//
// Pure, so the actual index.json from the repo is checked in as a fixture and
// parsed by the host suite. The format changing is then a failing test rather
// than a device that quietly finds no packages.
#ifndef RPC_REPOINDEX_H
#define RPC_REPOINDEX_H

#include <stdint.h>
#include <stdbool.h>

#define REPO_NAME_MAX  40
#define REPO_VER_MAX   16
#define REPO_DESC_MAX  96
#define REPO_URL_MAX   200
#define REPO_HASH_MAX  65      // 64 hex digits and a terminator
#define REPO_NEEDS_MAX 40
#define REPO_BUILDS_MAX 176    // two builds: "armv8m:<64 hex>:<size>,wasm:<64 hex>:<size>"

struct RepoEntry {
    char name[REPO_NAME_MAX];
    char ver[REPO_VER_MAX];
    char desc[REPO_DESC_MAX];
    char author[REPO_NAME_MAX];
    char url[REPO_URL_MAX];

    // v2 index fields. Absent from the v1 index, so each is optional rather
    // than required — but when present they are the difference between
    // installing a package and installing whatever happened to arrive.
    char sha256[REPO_HASH_MAX];   // "" when the index publishes none
    char abi[8];                  // loader ABI the package was built against
    char arch[12];                // armv6m / armv8m
    // "app", "test" or "example". Diagnostics and worked examples exist to
    // prove the OS works rather than to be useful, and being able to tell them
    // apart is what makes them removable in one go later.
    char kind[10];
    // A driver's class ("display", "sensor"...), for `driver list` by class; "" for
    // anything that is not a driver.
    char cls[12];
    uint32_t size;                // 0 when unstated

    // One package, a build per target (index format 3). The url,
    // sha256 and size above are one build, of the target `base` names: armv6m
    // unless it says otherwise (wasm for an entry whose arch is "wasm"), which
    // is the build firmware from before this reads and installs. `builds` lists
    // the others, "target:sha256:size" separated by commas, each at
    // <directory of url>/<target>/<file name of url>, .wasm for wasm.
    //
    // A plain string with names no other field uses, ON PURPOSE. Older firmware
    // reads every "key": "value" pair inside an entry as the entry's own, nested
    // objects included, so a nested "url" or "sha256" would replace the real
    // one there: an RP2040 installing an armv8m build, or every package failing
    // its checksum. A key it does not know it skips.
    char base[8];
    char builds[REPO_BUILDS_MAX];

    // What the package needs of the firmware (pkgcompat.h): the oldest RPCortex
    // it runs on ("2.0.1130") and features by `features` names ("tunnel,tabs").
    // Strings, for the reason above: firmware from before them skips both.
    char minos[REPO_VER_MAX];
    char needs[REPO_NEEDS_MAX];

    // Packages this one takes the place of ("browse,ask,websearch"): a renamed or merged
    // package. `pkg upgrade` installs it on a board that has any of them and removes
    // those. A string so firmware from before it skips the key, as above.
    char replaces[REPO_NEEDS_MAX];

    // A group: a name that installs several packages ("comet-web,comet-search,comet-ask"),
    // so a family can be one thing to ask for and still load apart. The entry has no
    // file of its own. A string for the same reason as the keys above.
    char parts[REPO_NEEDS_MAX];
};

// One build of a package, as repo_pick_build chose it.
struct RepoBuild {
    char target[8];
    char url[REPO_URL_MAX];
    char sha256[REPO_HASH_MAX];
    uint32_t size;
};

// The build of `e` a board with processor `my_arch` should install: its own
// processor's, then armv6m on an armv8m board, then WebAssembly (fatapp_rank,
// the same rule a fat package's slices are chosen by). The entry's own url
// takes part only when `base_offered` (the caller's arch_runs_here(e->arch):
// arch says which boards the package is offered to). A build whose URL would
// not fit is left out. False when nothing here runs on the board.
bool repo_pick_build(const RepoEntry *e, const char *my_arch, bool base_offered,
                     RepoBuild *out);

// Walk the entries in `json`. `cb` returning false stops the walk early — which
// is how a lookup for one name avoids parsing the rest. Returns the number of
// entries visited.
typedef bool (*RepoEntryFn)(void *ctx, const RepoEntry *e);
uint32_t repo_walk(const char *json, uint32_t len, RepoEntryFn cb, void *ctx);

// Find one package by name, case-insensitively — the repo says "RPCMark" and
// people type "rpcmark". Returns false when absent.
bool repo_find(const char *json, uint32_t len, const char *name, RepoEntry *out);

// Renamed packages. `list` is a comma-separated list of names, as `replaces` is;
// true when `name` is one of them (case-insensitively, spaces around the commas
// ignored). A name that is only part of one ("nova" in "novad1") is not.
bool repo_list_has(const char *list, const char *name);

// The entry that took `name`'s place: the first whose `replaces` lists it and
// which is not `name` itself. It is what `pkg install <old name>` offers instead
// (novad1 is phylaxd1 now). A group is never one: its parts replace things, the
// group does not. False when nothing replaces `name`.
bool repo_find_replacement(const char *json, uint32_t len, const char *name, RepoEntry *out);

// The short name a package goes by, for a sentence: the part of `desc` before
// " - " ("Phylax D1 - the handheld multi-tool" gives "Phylax D1"), or `name` when
// the description has no such part or it would not fit. Always terminated.
void repo_display_name(const RepoEntry *e, char *out, uint32_t cap);

// The answer to "Install phylaxd1 instead? [Y/n]". Enter, y and yes are yes;
// anything else, n and no included, is no, so a stray key installs nothing.
bool repo_answer_yes(const char *typed);

// Compare two dotted versions numerically: "1.10.0" is newer than "1.9.0",
// which a string compare gets backwards. Returns >0 when a is newer, 0 when
// equal, <0 when older. Missing components count as zero, so "2.1" == "2.1.0".
int repo_version_cmp(const char *a, const char *b);

#endif  // RPC_REPOINDEX_H
