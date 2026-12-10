// core/featset against tools/features.py: for every board, every feature set the
// board can have is named as features.py names it, and the name reads back to the
// same set. run_all.sh generates the tables and the cases (features.py ctable
// --cases) into the directory this is compiled with, so the two cannot drift: a
// change to the table or to how features.py names an image fails here until the
// firmware agrees.
#include "featset.h"

#include <stdio.h>
#include <string.h>

static int g_checks, g_failed;
static void ck(bool ok, const char *what) {
    g_checks++;
    if (!ok) { g_failed++; printf("  FAIL: %s\n", what); }
}

struct Case { FeatMask mask; const char *tag; };

// Modules (FM rows) are packages, not part of an image's set: not read here.
#define FM(...)

#define FT(n, al, ti, tg, rq, cn, sd, in, fl, rm, ft) {n, al, ti, tg, rq, cn, sd, in, fl, rm, ft},
#define FC(m, t) {m, t},

namespace pico2_w {
static const FeatRow rows[] = {
#define FC(m, t)
#include "ft_pico2_w.inc"
#undef FC
};
static const Case cases[] = {
#define FT(...)
#define FC(m, t) {m, t},
#include "ft_pico2_w.inc"
#undef FT
#undef FC
};
}
namespace pico_w {
#define FT(n, al, ti, tg, rq, cn, sd, in, fl, rm, ft) {n, al, ti, tg, rq, cn, sd, in, fl, rm, ft},
static const FeatRow rows[] = {
#define FC(m, t)
#include "ft_pico_w.inc"
#undef FC
};
static const Case cases[] = {
#undef FT
#define FT(...)
#define FC(m, t) {m, t},
#include "ft_pico_w.inc"
#undef FT
#undef FC
};
}
namespace pico2 {
#define FT(n, al, ti, tg, rq, cn, sd, in, fl, rm, ft) {n, al, ti, tg, rq, cn, sd, in, fl, rm, ft},
static const FeatRow rows[] = {
#define FC(m, t)
#include "ft_pico2.inc"
#undef FC
};
static const Case cases[] = {
#undef FT
#define FT(...)
#define FC(m, t) {m, t},
#include "ft_pico2.inc"
#undef FT
#undef FC
};
}
namespace pico {
#define FT(n, al, ti, tg, rq, cn, sd, in, fl, rm, ft) {n, al, ti, tg, rq, cn, sd, in, fl, rm, ft},
static const FeatRow rows[] = {
#define FC(m, t)
#include "ft_pico.inc"
#undef FC
};
static const Case cases[] = {
#undef FT
#define FT(...)
#define FC(m, t) {m, t},
#include "ft_pico.inc"
#undef FT
#undef FC
};
}
namespace esp32s3 {
#define FT(n, al, ti, tg, rq, cn, sd, in, fl, rm, ft) {n, al, ti, tg, rq, cn, sd, in, fl, rm, ft},
static const FeatRow rows[] = {
#define FC(m, t)
#include "ft_esp32s3.inc"
#undef FC
};
static const Case cases[] = {
#undef FT
#define FT(...)
#define FC(m, t) {m, t},
#include "ft_esp32s3.inc"
#undef FT
#undef FC
};
}

static void board(const char *name, const FeatRow *rows, int nrows, const Case *cases, int ncases) {
    FeatTable t{rows, nrows};
    char msg[160];
    int bad = 0;
    // No tag starts with "no": "no<tag>" would then read two ways.
    for (int i = 0; i < t.n; i++) {
        snprintf(msg, sizeof(msg), "%s: tag %s does not begin with 'no'", name, rows[i].tag);
        ck(strncmp(rows[i].tag, "no", 2) != 0, msg);
    }
    for (int c = 0; c < ncases; c++) {
        char tag[96];
        bool ok = featset_tag(&t, cases[c].mask, tag, sizeof(tag));
        FeatMask back = 0;
        bool parsed = featset_parse(&t, cases[c].tag, &back);
        if (!ok || strcmp(tag, cases[c].tag) != 0 || !parsed || back != cases[c].mask ||
            !featset_valid(&t, cases[c].mask)) {
            if (bad++ < 5)
                printf("  %s: mask 0x%x: firmware names it '%s', features.py '%s'; reads back 0x%x\n",
                       name, cases[c].mask, ok ? tag : "(too long)", cases[c].tag, back);
        }
    }
    snprintf(msg, sizeof(msg), "%s: all %d sets named as features.py names them, and read back", name, ncases);
    ck(bad == 0 && ncases > 0, msg);
    // The standard image is the empty name, both ways.
    char tag[96];
    featset_tag(&t, featset_std(&t), tag, sizeof(tag));
    snprintf(msg, sizeof(msg), "%s: the standard image has no name", name);
    ck(tag[0] == 0, msg);
    FeatMask m = 0;
    ck(featset_parse(&t, "standard", &m) && m == featset_std(&t), "'standard' is the standard set");
    ck(featset_parse(&t, "", &m) && m == featset_std(&t), "'' is the standard set");
    ck(!featset_parse(&t, "nolidar", &m), "an unknown word is refused");
    ck(!featset_parse(&t, "sd--tabs", &m), "an empty word is refused");
}

static void arithmetic(void) {
    FeatTable t{pico_w::rows, (int)(sizeof(pico_w::rows) / sizeof(pico_w::rows[0]))};
    int wifi = featset_find(&t, "wifi"), bt = featset_find(&t, "bt"), btc = featset_find(&t, "btclassic");
    int bta = featset_find(&t, "A2DP"), ssh = featset_find(&t, "ssh"), sd = featset_find(&t, "sd");
    int tabs = featset_find(&t, "tabs"), tun = featset_find(&t, "tailnet");
    ck(wifi >= 0 && bt >= 0 && btc >= 0 && bta >= 0 && ssh >= 0 && sd >= 0 && tabs >= 0 && tun >= 0,
       "names and aliases are found, in any case");
    ck(featset_find(&t, "lidar") < 0 && featset_find(&t, "") < 0 && featset_find(&t, "no") < 0,
       "anything else is not");
    FeatMask std = featset_std(&t);
    char tag[64];

    // Adding audio brings Classic; the name says only the audio.
    FeatMask m = featset_add(&t, std, bta);
    ck((m & (1u << btc)) && (m & (1u << bta)), "audio brings Classic with it");
    featset_tag(&t, m, tag, sizeof(tag));
    ck(!strcmp(tag, "bta"), "and the image is called bta");

    // Taking Wi-Fi out takes Bluetooth and SSH with it.
    m = featset_remove(&t, std, wifi);
    ck(!(m & (1u << bt)) && !(m & (1u << ssh)) && (m & (1u << sd)), "no Wi-Fi: no Bluetooth, no SSH, still microSD");
    featset_tag(&t, m, tag, sizeof(tag));
    ck(!strcmp(tag, "nowifi"), "and the image is called nowifi");

    // The release's Pico W variant.
    FeatMask btc_nosd = 0;
    ck(featset_parse(&t, "btc-nosd", &btc_nosd), "btc-nosd reads");
    ck((btc_nosd & (1u << btc)) && !(btc_nosd & (1u << sd)) && (btc_nosd & (1u << ssh)),
       "btc-nosd is Classic, SSH, no microSD");

    // Picking: exact beats a superset; a superset with the least extra; never one
    // holding what was taken out.
    FeatMask nobt = featset_remove(&t, std, bt);
    FeatMask cands[] = {std, btc_nosd, nobt, featset_add(&t, std, tabs)};
    FeatMask extra = 0;
    ck(featset_pick(cands, 4, std, 0, &extra) == 0 && extra == 0, "the exact image is picked");
    FeatMask want = featset_add(&t, std, btc);       // btc with sd: not published
    ck(featset_pick(cands, 4, want, 0, &extra) == -1, "btc with microSD: nothing has it");
    want = featset_remove(&t, featset_add(&t, std, btc), sd);
    ck(featset_pick(cands, 4, want, (FeatMask)(1u << sd), &extra) == 1 && extra == 0,
       "btc without microSD: the published variant");
    want = featset_remove(&t, std, ssh);              // nossh: not published
    int k = featset_pick(cands, 4, want, (FeatMask)(1u << ssh), &extra);
    // nobt has no SSH either, but no Bluetooth: it is not a superset of "no SSH",
    // which keeps Bluetooth, so nothing published will do.
    ck(k == -1, "no SSH: nothing published has Bluetooth without SSH");
    want = featset_remove(&t, std, sd);
    k = featset_pick(cands, 4, want, (FeatMask)(1u << sd), &extra);
    ck(k == 1 && extra == (FeatMask)(1u << btc), "no microSD: btc-nosd, which brings Classic too");
    ck(featset_pick(cands, 4, want, (FeatMask)((1u << sd) | (1u << btc)), &extra) == -1,
       "and nothing when Classic is not wanted either");
    ck(featset_count(0x0f) == 4 && featset_count(0) == 0, "count");

    // Nothing holds all of what is wanted: the nearest that holds what was asked for.
    // Classic on a Pico W keeps microSD in the wanted set; only btc-nosd has Classic.
    {
        FeatMask w = featset_add(&t, std, btc);
        FeatMask core = featset_add(&t, 0, btc);
        FeatMask dropped = 0, x = 0;
        ck(featset_pick(cands, 4, w, 0, &x) == -1, "tier one: nothing has Classic with microSD");
        int k2 = featset_pick_nearest(cands, 4, w, core, 0, &dropped, &x);
        ck(k2 == 1 && dropped == (FeatMask)(1u << sd) && x == 0,
           "tier two: btc-nosd, which drops microSD and adds nothing");
        // Nothing with tabs at all: none.
        ck(featset_pick_nearest(cands, 3, featset_add(&t, std, tabs), featset_add(&t, 0, tabs), 0,
                                &dropped, &x) == -1, "tier two: nothing holds tabs, none");
        // Never one holding what was removed.
        ck(featset_pick_nearest(cands, 4, w, core, (FeatMask)(1u << btc), &dropped, &x) == -1,
           "tier two: never one holding what is forbidden");
    }
    // A Pico 2 W: the drivers come in place of the Bluetooth audio player (nobta-drv).
    {
        FeatTable tw{pico2_w::rows, (int)(sizeof(pico2_w::rows) / sizeof(pico2_w::rows[0]))};
        int drv = featset_find(&tw, "drivers"), bta = featset_find(&tw, "btaudio");
        FeatMask wstd = featset_std(&tw), nobt = 0, nobta_drv = 0;
        ck(featset_parse(&tw, "nobt", &nobt) && featset_parse(&tw, "nobta-drv", &nobta_drv), "pico2_w: names read");
        FeatMask wc[] = {wstd, nobt, nobta_drv};
        FeatMask want = featset_add(&tw, wstd, drv), dropped = 0, x = 0;
        ck(featset_pick(wc, 3, want, 0, &x) == -1, "pico2_w add drivers: nothing has them beside everything");
        ck(featset_pick_nearest(wc, 3, want, featset_add(&tw, 0, drv), 0, &dropped, &x) == 2 &&
           dropped == (FeatMask)(1u << bta), "pico2_w add drivers: nobta-drv, dropping the audio player");
        // Without Classic, BLE stays (nobtc): `features remove btclassic` must land on
        // it, not on nobt, which takes BLE as well.
        int btc = featset_find(&tw, "btclassic"), ble = featset_find(&tw, "bluetooth");
        FeatMask nobtc = 0;
        ck(featset_parse(&tw, "nobtc", &nobtc), "pico2_w: nobtc reads");
        ck(!(nobtc & (1u << btc)) && !(nobtc & (1u << bta)) && (nobtc & (1u << ble)),
           "nobtc: no Classic, no audio player (it needs Classic), BLE kept");
        FeatMask wc4[] = {wstd, nobt, nobta_drv, nobtc};
        FeatMask rm = featset_remove(&tw, wstd, btc);
        ck(featset_pick(wc4, 4, rm, wstd & ~rm, &x) == 3 && x == 0, "pico2_w remove btclassic: nobtc, exactly");
        FeatMask rma = featset_remove(&tw, wstd, bta);
        ck(featset_pick(wc4, 4, rma, wstd & ~rma, &x) == 2, "pico2_w remove btaudio: still nobta-drv");
    }
    // A Pico: the drivers come without microSD (nosd-drv).
    {
        FeatTable tp{pico::rows, (int)(sizeof(pico::rows) / sizeof(pico::rows[0]))};
        int drv = featset_find(&tp, "drivers"), psd = featset_find(&tp, "sd");
        FeatMask pstd = featset_std(&tp), nosd_drv = 0;
        ck(drv >= 0 && featset_parse(&tp, "nosd-drv", &nosd_drv), "pico: nosd-drv reads");
        FeatMask pc[] = {pstd, nosd_drv};
        FeatMask dropped = 0, x = 0;
        int k3 = featset_pick_nearest(pc, 2, featset_add(&tp, pstd, drv), featset_add(&tp, 0, drv), 0,
                                      &dropped, &x);
        ck(k3 == 1 && dropped == (FeatMask)(1u << psd), "pico add drivers: nosd-drv, dropping microSD");
    }
    ck(!featset_tag(&t, featset_remove(&t, std, wifi), tag, 4), "a name too long for the buffer is refused");
}

int main(void) {
#define RUN(NS) board(#NS, NS::rows, (int)(sizeof(NS::rows) / sizeof(NS::rows[0])), \
                      NS::cases, (int)(sizeof(NS::cases) / sizeof(NS::cases[0])))
    RUN(pico2_w);
    RUN(pico_w);
    RUN(pico2);
    RUN(pico);
    RUN(esp32s3);
    arithmetic();
    printf("featset_test: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
