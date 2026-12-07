// core/drvcfg: what may stand in Driver.<Class> and so be run at every boot.
#include "drvcfg.h"

#include <stdio.h>
#include <string.h>

static int g_checks, g_failed;
static void ck(bool ok, const char *what) {
    g_checks++;
    if (!ok) { g_failed++; printf("  FAIL: %s\n", what); }
}

int main(void) {
    ck(drvcfg_name_ok("oled") && drvcfg_name_ok("bme280") && drvcfg_name_ok("my_drv-2.1"), "names");
    ck(!drvcfg_name_ok("") && !drvcfg_name_ok("oled;rm") && !drvcfg_name_ok("a b") &&
       !drvcfg_name_ok("../x") && !drvcfg_name_ok("x=y") && !drvcfg_name_ok("averyveryverylongpackagename"),
       "not names: empty, ';', a space, a path, '=', too long");

    ck(drvcfg_opts_ok("") && drvcfg_opts_ok("kind=ssd1309 sda=4 scl=5") && drvcfg_opts_ok("  bus=0  "),
       "options");
    ck(drvcfg_opts_ok("pins=4,5 mode=a:b"), "',' and ':' in a value");
    const char *bad[] = {"kind", "=x", "kind=a;reboot", "a=b|c", "a=b>f", "a=b&&c", "a=`x`", "a=$(x)",
                         "a=b\tc", "a=b c", "k=v k=v k=v k=v k=v k=v k=v", "a,b=c", "a=b=c",
                         "key=averyveryverylongvalue"};
    int ok = 0;
    for (const char *b : bad) {
        if (drvcfg_opts_ok(b)) printf("    accepted: '%s'\n", b);
        else ok++;
    }
    ck(ok == (int)(sizeof(bad) / sizeof(bad[0])), "every injection and malformed word refused");

    char name[24]; const char *opts = nullptr;
    ck(drvcfg_split("oled kind=sh1106 sda=0", name, sizeof(name), &opts) && !strcmp(name, "oled") &&
       !strcmp(opts, "kind=sh1106 sda=0"), "split: name and words");
    ck(drvcfg_split("oled", name, sizeof(name), &opts) && !strcmp(opts, ""), "split: name alone");
    ck(!drvcfg_split("", name, sizeof(name), &opts) && !drvcfg_split(" oled", name, sizeof(name), &opts),
       "split: no name");
    char tiny[4];
    ck(!drvcfg_split("oled x=1", tiny, sizeof(tiny), &opts), "split: a name too long for the buffer");

    printf("drvcfg_test: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
