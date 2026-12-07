// The features table on the device, and the arithmetic `features add|remove` does
// with it: which features a change brings with it or takes away, what an image
// with that set is called, and which published image comes nearest.
//
// tools/features.py is the one table. Each build writes this board's rows into
// featuretab.inc (FT(...) lines, beside features.cmake in the build directory), and
// featurescmd.cpp builds a FeatTable from them. The image names are the same words
// build.sh and tools/release.py use: "-no<tag>" for a feature the standard image has
// and this one does not, "-<tag>" for one it adds, a feature that went or came only
// because of another not named again ("nowifi" has no Bluetooth or SSH either). So a
// published image's name says what it holds, and the device needs nothing else from
// the release list to choose one.
//
// Pure: no hardware, no output. os/host/featset_test runs it against the tables
// features.py generates for every board, and checks that reading a name back gives
// the set it was made from, for every set a board can have.
#ifndef RPC_FEATSET_H
#define RPC_FEATSET_H

#include <stddef.h>
#include <stdint.h>

#define FEAT_MAX         16          // a mask is 16 bits
#define FEAT_UNMEASURED  (-1)

typedef uint16_t FeatMask;

struct FeatRow {
    const char *name;        // "wifi": what `features add` takes
    const char *aliases;     // "wi-fi network net", space separated
    const char *title;       // "Wi-Fi"
    const char *tag;         // what an image name carries: "wifi", "bt", "btc", "tun"
    FeatMask    needs;       // bit i: needs row i
    uint8_t     can;         // this board can have it at all
    uint8_t     std;         // the board's standard image has it
    uint8_t     in;          // this image has it
    int32_t     flash;       // bytes: what leaving it out saved (std), or adding it took
    int32_t     ram;         //   (not std); FEAT_UNMEASURED when there is no figure
    uint8_t     fits;        // 0: the image with it added was measured over the slot
};

struct FeatTable {
    const FeatRow *rows;
    int            n;        // at most FEAT_MAX
};

// The row a name or one of its aliases names, case-insensitively; -1 when none.
int featset_find(const FeatTable *t, const char *name);

FeatMask featset_std(const FeatTable *t);     // the standard image's set
FeatMask featset_in(const FeatTable *t);      // this image's set
FeatMask featset_can(const FeatTable *t);     // everything the board can have

// `m` with row i added, and everything it needs (Bluetooth audio brings Classic,
// Bluetooth and Wi-Fi). `m` with row i taken out, and everything that needs it
// (no Wi-Fi: no Bluetooth, SSH or tunnel).
FeatMask featset_add(const FeatTable *t, FeatMask m, int i);
FeatMask featset_remove(const FeatTable *t, FeatMask m, int i);

// Whether every feature in `m` has what it needs and the board can have it.
bool featset_valid(const FeatTable *t, FeatMask m);

// The name an image with this set carries, as features.py variant(): "" for the
// standard image, "nobt", "btc-nosd". False when it does not fit `cap`.
bool featset_tag(const FeatTable *t, FeatMask m, char *out, size_t cap);

// The other way: the set an image called `tag` has ("" or "standard" is the
// standard image). False for a word that names no feature, or a set the board
// cannot have.
bool featset_parse(const FeatTable *t, const char *tag, FeatMask *out);

// Which of `n` published images to install for a person who wants `want` and has
// said they do not want `forbid` (what `features remove` took out): the one that is
// exactly `want`, else the one with the fewest features beyond it, never one with
// anything in `forbid`. Earlier entries win a tie. -1 when none will do; `*extra`
// then holds nothing, otherwise what the choice adds beyond `want`.
int featset_pick(const FeatMask *cands, int n, FeatMask want, FeatMask forbid, FeatMask *extra);

// When nothing published holds all of `want`: the image that holds `core` (the
// feature asked for and what it needs) and nothing in `forbid`, dropping the fewest
// of the other features in `want`, then adding the fewest beyond it. This is how a
// slot too small for everything reaches a published trade-off: Bluetooth Classic on
// a Pico W comes without microSD (btc-nosd). -1 when none will do; otherwise
// `*dropped` is what it leaves out of `want` and `*extra` what it adds.
int featset_pick_nearest(const FeatMask *cands, int n, FeatMask want, FeatMask core,
                         FeatMask forbid, FeatMask *dropped, FeatMask *extra);

// Bits set in a mask.
int featset_count(FeatMask m);

#endif  // RPC_FEATSET_H
