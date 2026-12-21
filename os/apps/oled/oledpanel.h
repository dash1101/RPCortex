// The SSD1306, SSD1309 and SH1106 over I2C, for the oled display driver.
//
// THE SAME BYTES AS NOVA D1's apps/phylaxd1/display.cpp, which is where they were
// proven on glass (its header has the story: the SSD1309 needs its charge pump
// command, the SH1106 sits two columns in, and none of the three can be told
// apart in software). They are not shared by #include because display.cpp needs
// Phylax D1's registry, pins and canvas around it, and changing it means rebuilding
// the website's simulator. Instead oled_test.cpp runs D1's own display.cpp and this
// file side by side over a recording bus and requires every byte to match, for all
// three controllers, so the two cannot drift apart without the host suite failing.
//
// Writes go through a callback, so the test can record them and the driver can
// send them to fw_i2c_write.
#ifndef OLEDPANEL_H
#define OLEDPANEL_H

#include <stdint.h>
#include <string.h>

namespace oledp {

enum Kind { KIND_SSD1309 = 0, KIND_SH1106, KIND_SSD1306 };

#define OLEDP_CMD  0x00
#define OLEDP_DATA 0x40

typedef int (*Write)(void *ctx, const uint8_t *buf, unsigned n);   // >= 0 sent

static const uint8_t kInitSH1106[] = {
    0xae, 0xd5, 0x80, 0xa8, 0x3f, 0xd3, 0x00, 0x40,
    0xad, 0x8b,                          // the SH1106's own charge pump
    0xa1, 0xc8, 0xda, 0x12, 0x81, 0x80, 0xd9, 0x22, 0xdb, 0x35, 0xa4, 0xa6, 0xaf,
};
static const uint8_t kInitSSD1306[] = {
    0xae, 0xd5, 0x80, 0xa8, 0x3f, 0xd3, 0x00, 0x40,
    0x8d, 0x14,                          // charge pump on
    0x20, 0x02,                          // page addressing
    0xa1, 0xc8, 0xda, 0x12, 0x81, 0xcf, 0xd9, 0xf1, 0xdb, 0x40, 0xa4, 0xa6, 0xaf,
};
static const uint8_t kInitSSD1309[] = {
    0xfd, 0x12,                          // unlock the command interface first
    0xae,
    0x8d, 0x14,                          // the breakout modules need the pump on
    0xd5, 0x80, 0xa8, 0x3f, 0xd3, 0x00, 0x40,
    0x20, 0x02,
    0xa1, 0xc8, 0xda, 0x12, 0x81, 0xcf, 0xd9, 0xf1, 0xdb, 0x30, 0xa4, 0xa6, 0x2e, 0xaf,
};

struct Panel {
    Write    wr;
    void    *ctx;
    Kind     kind;
    uint8_t  col_offset;                 // 2 on the SH1106 (132 columns showing 128)
    uint8_t  last[1024];
    bool     have_last;
    unsigned fails;
};

static inline const char *kind_name(Kind k) {
    return k == KIND_SH1106 ? "sh1106" : k == KIND_SSD1306 ? "ssd1306" : "ssd1309";
}

// "ssd1306", "ssd1309", "sh1106", any case; -1 for anything else.
static inline int kind_from_name(const char *s) {
    char b[8]; unsigned i = 0;
    if (!s) return -1;
    for (; s[i] && i < sizeof(b) - 1; i++) b[i] = (char)(s[i] >= 'A' && s[i] <= 'Z' ? s[i] + 32 : s[i]);
    b[i] = 0;
    if (s[i]) return -1;
    if (!strcmp(b, "ssd1309")) return KIND_SSD1309;
    if (!strcmp(b, "sh1106"))  return KIND_SH1106;
    if (!strcmp(b, "ssd1306")) return KIND_SSD1306;
    return -1;
}

static inline bool cmds(Panel *p, const uint8_t *seq, unsigned n) {
    uint8_t buf[40];
    if (n + 1 > sizeof(buf)) return false;
    buf[0] = OLEDP_CMD;
    memcpy(buf + 1, seq, n);
    return p->wr(p->ctx, buf, n + 1) >= 0;
}

// Send the controller's start-up sequence. False when the bus refused it.
static inline bool begin(Panel *p, Kind k) {
    p->kind = k;
    p->have_last = false;
    p->fails = 0;
    const uint8_t *seq; unsigned n;
    switch (k) {
        case KIND_SH1106:  seq = kInitSH1106;  n = sizeof(kInitSH1106);  p->col_offset = 2; break;
        case KIND_SSD1306: seq = kInitSSD1306; n = sizeof(kInitSSD1306); p->col_offset = 0; break;
        default:           seq = kInitSSD1309; n = sizeof(kInitSSD1309); p->col_offset = 0; break;
    }
    return cmds(p, seq, n);
}

// Push a 128-wide frame of `pages` pages (8 for 64 rows), only the pages that
// changed. Returns the pages written, or -1 when a write failed: the diff is
// dropped then, so the next frame repaints everything.
static inline int push(Panel *p, const uint8_t *frame, int w, int pages) {
    if (w > 128 || pages > 8 || w <= 0 || pages <= 0) return -1;
    uint8_t out[1 + 128];
    out[0] = OLEDP_DATA;
    int written = 0;
    for (int page = 0; page < pages; page++) {
        const uint8_t *src = frame + page * w;
        if (p->have_last && memcmp(p->last + page * w, src, (unsigned)w) == 0) continue;
        uint8_t set[4] = {
            OLEDP_CMD,
            (uint8_t)(0xb0 | page),
            (uint8_t)(0x00 | (p->col_offset & 0x0f)),
            (uint8_t)(0x10 | (p->col_offset >> 4)),
        };
        memcpy(out + 1, src, (unsigned)w);
        if (p->wr(p->ctx, set, sizeof(set)) < 0 || p->wr(p->ctx, out, (unsigned)w + 1) < 0) {
            p->have_last = false;
            p->fails++;
            return -1;
        }
        written++;
    }
    // Remembered only after every write went through, so a page that failed is
    // tried again next time rather than counted as sent.
    memcpy(p->last, frame, (unsigned)(w * pages));
    p->have_last = true;
    p->fails = 0;
    return written;
}

static inline bool power(Panel *p, bool on) {
    uint8_t c = on ? 0xaf : 0xae;
    p->have_last = false;                // what the panel holds is no longer known
    return cmds(p, &c, 1);
}
static inline bool contrast(Panel *p, uint8_t v) { uint8_t c[2] = {0x81, v}; return cmds(p, c, 2); }
static inline bool invert(Panel *p, bool on) { uint8_t c = on ? 0xa7 : 0xa6; return cmds(p, &c, 1); }

}  // namespace oledp

#endif
