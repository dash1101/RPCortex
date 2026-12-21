// Update channels: which list a board reads (core/updchan).
#include <stdio.h>
#include <string.h>
#include "updchan.h"

static int fails;
static void ck(bool ok, const char *what) { if (!ok) { fails++; printf("  FAIL %s\n", what); } }

int main() {
    // The image decides when nothing is set: a beta follows every build,
    // a milestone follows milestones.
    ck(!strcmp(updchan_pick(nullptr, "-beta"), "rolling"), "a beta with nothing set is rolling");
    ck(!strcmp(updchan_pick("", "-rc2"), "rolling"), "an rc with nothing set is rolling");
    ck(!strcmp(updchan_pick("", "-rc2.1"), "rolling"), "a patch on an rc (-rc2.1) is rolling too");
    ck(!strcmp(updchan_pick("", ""), "stable"), "a final image with nothing set is stable");
    ck(!strcmp(updchan_pick(nullptr, nullptr), "stable"), "no label at all is final");
    // What was set wins, either way round.
    ck(!strcmp(updchan_pick("stable", "-beta"), "stable"), "a beta set to stable");
    ck(!strcmp(updchan_pick("rolling", ""), "rolling"), "a final image set to rolling");
    // Anything else is ignored, not trusted: the registry is a text file.
    ck(!strcmp(updchan_pick("Stable", "-beta"), "rolling"), "names are exact-case");
    ck(!strcmp(updchan_pick("nightly", ""), "stable"), "an unknown name falls back to the image's");
    ck(updchan_valid("stable") && updchan_valid("rolling"), "the two names");
    ck(!updchan_valid("") && !updchan_valid(nullptr) && !updchan_valid("beta"), "nothing else");

    const char *rolling = "https://raw.githubusercontent.com/dash1101/RPCortex/main/releases/latest.json";
    char u[160];
    ck(updchan_manifest_url("rolling", rolling, u, sizeof(u)) && !strcmp(u, rolling), "rolling reads latest.json");
    ck(updchan_manifest_url("stable", rolling, u, sizeof(u)) &&
       !strcmp(u, "https://raw.githubusercontent.com/dash1101/RPCortex/main/releases/stable.json"),
       "stable reads stable.json beside it");
    ck(updchan_manifest_url("stable", "http://10.0.0.2:8000/latest.json", u, sizeof(u)) &&
       !strcmp(u, "http://10.0.0.2:8000/stable.json"), "a test server's list too");
    ck(updchan_manifest_url("stable", "latest.json", u, sizeof(u)) && !strcmp(u, "stable.json"), "no directory");
    char tiny[20];
    ck(!updchan_manifest_url("stable", rolling, tiny, sizeof(tiny)), "too long for the buffer says so");
    ck(!updchan_manifest_url("rolling", rolling, tiny, sizeof(tiny)), "for rolling too");

    // The board's own list of images and modules, beside the channel's list.
    ck(updchan_images_url("rolling", rolling, "pico_w", u, sizeof(u)) &&
       !strcmp(u, "https://raw.githubusercontent.com/dash1101/RPCortex/main/releases/images-pico_w.json"),
       "rolling: images-<board>.json beside latest.json");
    ck(updchan_images_url("stable", rolling, "pico2_w", u, sizeof(u)) &&
       !strcmp(u, "https://raw.githubusercontent.com/dash1101/RPCortex/main/releases/stable/images-pico2_w.json"),
       "stable: under stable/");
    ck(updchan_images_url("rolling", "http://10.0.0.2:8000/latest.json", "pico", u, sizeof(u)) &&
       !strcmp(u, "http://10.0.0.2:8000/images-pico.json"), "a test server's too");
    ck(!updchan_images_url("rolling", rolling, "pico", tiny, sizeof(tiny)), "too long says so");
    ck(!updchan_images_url("rolling", rolling, "", u, sizeof(u)), "no board, no list");

    printf("updchan_test: %d checks, %s\n", 21, fails ? "FAILED" : "ok");
    return fails ? 1 : 0;
}
