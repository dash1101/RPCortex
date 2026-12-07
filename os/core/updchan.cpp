#include "updchan.h"

#include <stdio.h>
#include <string.h>

bool updchan_valid(const char *name) {
    return name && (!strcmp(name, UPDCHAN_STABLE) || !strcmp(name, UPDCHAN_ROLLING));
}

const char *updchan_pick(const char *reg_value, const char *os_suffix) {
    if (updchan_valid(reg_value)) return !strcmp(reg_value, UPDCHAN_STABLE) ? UPDCHAN_STABLE : UPDCHAN_ROLLING;
    return os_suffix && os_suffix[0] ? UPDCHAN_ROLLING : UPDCHAN_STABLE;
}

bool updchan_manifest_url(const char *channel, const char *rolling_url, char *out, unsigned cap) {
    if (!rolling_url || !out || !cap) return false;
    if (!channel || strcmp(channel, UPDCHAN_STABLE) != 0) {
        int n = snprintf(out, cap, "%s", rolling_url);
        return n >= 0 && (unsigned)n < cap;
    }
    const char *slash = strrchr(rolling_url, '/');
    unsigned dir = slash ? (unsigned)(slash - rolling_url + 1) : 0;
    int n = snprintf(out, cap, "%.*s%s", (int)dir, rolling_url, "stable.json");
    return n >= 0 && (unsigned)n < cap;
}

bool updchan_images_url(const char *channel, const char *rolling_url, const char *board,
                        char *out, unsigned cap) {
    if (!rolling_url || !board || !*board || !out || !cap) return false;
    const char *slash = strrchr(rolling_url, '/');
    unsigned dir = slash ? (unsigned)(slash - rolling_url + 1) : 0;
    bool stable = channel && !strcmp(channel, UPDCHAN_STABLE);
    int n = snprintf(out, cap, "%.*s%simages-%s.json", (int)dir, rolling_url,
                     stable ? "stable/" : "", board);
    return n >= 0 && (unsigned)n < cap;
}
