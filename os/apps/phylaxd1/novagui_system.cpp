// Desc: The System screens — what the hardware is doing, and the settings that change it.
// File: novagui_system.cpp
#include "novagui_system.h"
#include "novagui.h"
#include "novamodtab.h"
#include "phylaxboard.h"
#include "novacore.h"
#include "display.h"
#include "novainput.h"
#include "novakeys.h"

#include "rpc_app.h"
#include <stdio.h>
#include <string.h>

namespace nova {
namespace screens {

using ui::Screen;
using ui::Action;

// --- Hardware ---------------------------------------------------------------------
//
// The bring-up screen. Every module, its bus, and whether it answered — on the
// device, so somebody wiring a board can see the result without a serial cable
// in the other hand.

class HardwareScreen : public Screen {
public:
    const char *title(void) const override { return "Hardware"; }

    int help(const char **out, int max) const override {
        if (max < 3) return 0;
        out[0] = "SELECT rescans everything.";
        out[1] = "A module with no pins set";
        out[2] = "reads 'not wired', not absent.";
        return 3;
    }

    // Clamped, not reset. enter() runs again when a module's pin detail pops,
    // and a twelve-row list that puts you back on the first module every time
    // you look at one is a list you have to find your place in after every
    // single row. Zeroed on the first push by the pool's own construction.
    void enter(void) override {
        const int n = (int)module_count();
        if (sel_ < 0 || sel_ >= n) sel_ = 0;
        if (top_ < 0 || top_ >= n) top_ = 0;
    }

    void draw(Canvas &c) override {
        const int rows = ui::rows_for(c);
        const int n = (int)module_count();
        if (sel_ < top_)              top_ = sel_;
        else if (sel_ >= top_ + rows) top_ = sel_ - rows + 1;

        const Module *m = modules();
        for (int i = 0; i < rows; i++) {
            int idx = top_ + i;
            if (idx >= n) break;
            int y = ui::TOP + i * ui::ROWH;
            bool on = (idx == sel_);
            if (on) c.rounded_rect(0, y - 1, c.width() - ui::SB_W - 1, ui::ROWH, 1, true);

            c.text_fit(3, y, m[idx].label, on ? 0 : 1, 54, false);
            // The state, right-aligned in its own column, so the eye runs down
            // one edge rather than hunting along each row.
            const char *state = mark(module_presence(m[idx]));
            int w = c.text_width(state, 1, false);
            c.text(c.width() - ui::SB_W - 3 - w, y, state, on ? 0 : 1);
        }
        c.scrollbar(c.width() - ui::SB_W + 1, ui::TOP, c.height() - ui::TOP, top_, rows, n);
    }

    Action on_event(Event e) override {
        const int n = (int)module_count();
        // Guarded like every other list in the suite. The module table is fixed
        // and cannot be empty today, which is exactly the argument that stops
        // being true the first time somebody builds a board profile with none
        // of it — and a modulo by zero is not a wrong cursor, it is a fault.
        if (n <= 0) return Screen::on_event(e);
        if (e == EV_ROT_CW)  { sel_ = (sel_ + 1) % n; return ui::ACT_STAY; }
        if (e == EV_ROT_CCW) { sel_ = (sel_ + n - 1) % n; return ui::ACT_STAY; }
        if (e == EV_SELECT)  { push_detail(); return ui::ACT_STAY; }
        if (e == EV_SELECT_HOLD) { modules_scan(); gui::invalidate(); return ui::ACT_STAY; }
        return Screen::on_event(e);
    }

private:
    int sel_, top_;

    static const char *mark(Presence p) {
        switch (p) {
            case MOD_PRESENT: return "ok";
            case MOD_ABSENT:  return "--";
            case MOD_UNWIRED: return "no pin";
            default:          return "?";
        }
    }
    void push_detail(void);
};

// The one module, in full: the chip to search for, the bus, and every signal it
// wants with the GPIO it resolved to. This is the screen that answers "what do I
// connect where", which is otherwise a doc on another machine.
class ModuleScreen : public Screen {
public:
    static const Module *g_mod;

    const char *title(void) const override { return g_mod ? g_mod->label : "Module"; }

    // It had none, which also meant no '?' in the status bar — so a screen that
    // deliberately does nothing looked exactly like one that was broken. The
    // question somebody actually has here is why the numbers cannot be edited.
    int help(const char **out, int max) const override {
        if (max < 3) return 0;
        out[0] = "Nothing here can be changed.";
        out[1] = "Pins come from the board";
        out[2] = "profile: 'phylaxd1 pins'.";
        return 3;
    }

    void draw(Canvas &c) override {
        if (!g_mod) return;
        const Module &m = *g_mod;
        int y = ui::TOP;
        char line[32];

        snprintf(line, sizeof(line), "%s on %s", m.chip, bus_name(m.bus));
        c.text(0, y, line, 1);
        y += ui::ROWH;

        if (m.addr) {
            snprintf(line, sizeof(line), "address 0x%02x", m.addr);
            c.text(0, y, line, 1);
            y += ui::ROWH;
        }

        unsigned shown = 0;
        for (; shown < m.npins && y < c.height() - ui::FH; shown++) {
            int g = board::pin(m.pins[shown]);
            if (g == board::PIN_NONE)
                snprintf(line, sizeof(line), "%-9s --", board::name(m.pins[shown]));
            else
                snprintf(line, sizeof(line), "%-9s %d", board::name(m.pins[shown]), g);
            c.text(0, y, line, 1);
            y += ui::ROWH;
        }
        // The widest module in the table is five signals and that fits exactly,
        // so nothing overflows today. This screen does not scroll, though, and a
        // sixth signal would simply not be drawn — a wiring screen quietly
        // missing a wire. Say so instead, and add the scrolling when something
        // needs it rather than carrying it for a case that does not exist.
        if (shown < m.npins) {
            snprintf(line, sizeof(line), "+%u more - phylaxd1 pins", m.npins - shown);
            c.text(0, c.height() - ui::FH, line, 1);
        }
        if (m.bus == BUS_NONE) c.text(0, y, "on the board", 1);
    }
};

const Module *ModuleScreen::g_mod;

void HardwareScreen::push_detail(void) {
    ModuleScreen::g_mod = &modules()[sel_];
    gui::push<ModuleScreen>();
}

void open_hardware(void) { gui::push<HardwareScreen>(); }

// --- Display settings ----------------------------------------------------------------
//
// A settings group: labelled rows, turn to move, SELECT to change the one under
// the cursor. Every change takes effect IMMEDIATELY — brightness that only
// applies after a restart is a setting nobody can judge.

class DisplaySettings : public Screen {
public:
    const char *title(void) const override { return "Display"; }

    int help(const char **out, int max) const override {
        if (max < 2) return 0;
        out[0] = "SELECT opens or toggles it.";
        out[1] = "Changes are saved on BACK.";
        return 2;
    }

    void enter(void) override {
        // Reload every time — including when a slider pops back — is now correct,
        // because the slider wrote its value through to the registry. What must
        // NOT repeat is zeroing the cursor: a slider popping back should leave you
        // on the row you opened, not jump you to Brightness.
        if (!started_) { sel_ = 0; started_ = true; }
        bright_ = nova::reg_int(NOVA_KEY_PREFIX "Contrast", 128);
        dim_    = nova::reg_int(NOVA_KEY_PREFIX "DimSec", 30);
        off_    = nova::reg_int(NOVA_KEY_PREFIX "OffSec", 120);
        invert_ = nova::reg_bool(NOVA_KEY_PREFIX "Invert", false);
        enc_rev_ = nova::reg_bool(NOVA_KEY_PREFIX "EncRev", true);
        dirty_  = false;
    }

    void leave(void) override {
        // One flash write for however many things changed, on the way out.
        if (!dirty_) return;
        nova::reg_set_int(NOVA_KEY_PREFIX "Contrast", bright_);
        nova::reg_set_int(NOVA_KEY_PREFIX "DimSec", dim_);
        nova::reg_set_int(NOVA_KEY_PREFIX "OffSec", off_);
        nova::reg_set_bool(NOVA_KEY_PREFIX "Invert", invert_);
        nova::reg_set_bool(NOVA_KEY_PREFIX "EncRev", enc_rev_);
        nova::reg_save();
    }

    void draw(Canvas &c) override {
        char v[20];
        for (int i = 0; i < ROWS; i++) {
            int y = ui::TOP + i * ui::ROWH;
            bool on = (i == sel_);
            if (on) c.rounded_rect(0, y - 1, c.width(), ui::ROWH, 1, true);
            c.text(3, y, kLabels[i], on ? 0 : 1);
            value(i, v, sizeof(v));
            int w = c.text_width(v, 1, false);
            c.text(c.width() - w - 3, y, v, on ? 0 : 1);
        }
    }

    Action on_event(Event e) override {
        if (e == EV_ROT_CW)  { sel_ = (sel_ + 1) % ROWS; return ui::ACT_STAY; }
        if (e == EV_ROT_CCW) { sel_ = (sel_ + ROWS - 1) % ROWS; return ui::ACT_STAY; }
        if (e == EV_SELECT)  { activate(); return ui::ACT_STAY; }
        return Screen::on_event(e);
    }

private:
    static constexpr int ROWS = 6;
    static const char *const kLabels[ROWS];

    int  sel_, bright_, dim_, off_;
    bool invert_, dirty_, started_, enc_rev_;

    void value(int i, char *out, unsigned cap) const {
        switch (i) {
            case 0: snprintf(out, cap, "%d%%", bright_ * 100 / 255); break;
            case 1: if (dim_) snprintf(out, cap, "%ds", dim_); else nova::copy(out, cap, "never"); break;
            case 2: if (off_) snprintf(out, cap, "%ds", off_); else nova::copy(out, cap, "never"); break;
            case 3: nova::copy(out, cap, invert_ ? "on" : "off"); break;
            case 4: nova::copy(out, cap, enc_rev_ ? "reversed" : "normal"); break;
            default: nova::copy(out, cap, display().kind_name()); break;
        }
    }

    // The two things that are not levels stay taps; the three that ARE open the
    // slider. Brightness in sixteen steps (fifteen clicks end to end, not the
    // 255 a raw slider would be — the old objection was to a bad slider, not to
    // sliders); the timeouts scrub the curated stops.
    void activate(void) {
        switch (sel_) {
            case 0: {
                ui::Slider *s = gui::push<ui::Slider>();
                if (s) s->set("Brightness", bright_, 15, 255, 16,
                              ui::SL_PERCENT255, on_slide, this, on_commit_save);
                break;
            }
            case 1: {
                ui::Slider *s = gui::push<ui::Slider>();
                if (s) s->set_stops("Dim After", dim_, kTimeouts, TIMEOUTS,
                                    ui::SL_SECONDS, on_slide, this, on_commit_save);
                break;
            }
            case 2: {
                ui::Slider *s = gui::push<ui::Slider>();
                if (s) s->set_stops("Screen Off", off_, kTimeouts, TIMEOUTS,
                                    ui::SL_SECONDS, on_slide, this, on_commit_save);
                break;
            }
            case 3:
                dirty_ = true;
                invert_ = !invert_;
                display().invert(invert_);
                break;
            case 4:
                // Live, on the input task's next poll — the whole point is to
                // turn the knob and feel it flip, not to reboot to find out.
                dirty_ = true;
                enc_rev_ = !enc_rev_;
                input().set_reversed(enc_rev_);
                break;
            default: next_panel(); break;
        }
    }

    // Applied LIVE as the slider moves — brightness dims under your thumb — and
    // WRITTEN THROUGH to the registry (in RAM; the slider flushes once on the way
    // out). Writing the registry rather than only a member is what makes the row
    // read right when the slider pops: enter() reloads from the registry, so a
    // value kept only in a member would be reloaded away. Routed by the row that
    // opened the slider, since only one is ever open.
    static void on_slide(void *ctx, int v) {
        DisplaySettings *s = (DisplaySettings *)ctx;
        switch (s->sel_) {
            case 0: s->bright_ = v; display().contrast((uint8_t)v);
                    nova::reg_set_int(NOVA_KEY_PREFIX "Contrast", v); break;
            case 1: s->dim_ = v; nova::reg_set_int(NOVA_KEY_PREFIX "DimSec", v); break;
            case 2: s->off_ = v; nova::reg_set_int(NOVA_KEY_PREFIX "OffSec", v); break;
        }
    }

    // The one flash write, when the slider is done. on_slide wrote each step to
    // the registry in RAM; this flushes.
    static void on_commit_save(void *, int) { nova::reg_save(); }

    // Cycle the panel controller, and say so — the change cannot be shown,
    // because the screen it would be shown on is the one being reconfigured.
    //
    // Written to the registry immediately rather than on the way out like the
    // rest, since it only takes effect at the next start and a setting that
    // needs a restart must survive one to be worth anything.
    //
    // THE DEFAULT IS THE SSD1309, and the MicroPython suite's default of SH1106
    // is deliberately NOT carried over. Its own documentation said SSD1309, its
    // code said SH1106, and the disagreement cost four versions of a black
    // screen: an SSD1309 sent the SH1106 sequence never unlocks its command
    // interface and stays dark. Fidelity does not extend to a bug already paid
    // for. See the note at the top of display.h.
    void next_panel(void) {
        static const char *const kPanels[] = { "ssd1309", "sh1106", "ssd1306" };
        const char *now = nova::reg(NOVA_KEY_PREFIX "Display", "ssd1309");
        unsigned i = 0;
        for (; i < 3; i++) if (nova::ieq(now, kPanels[i])) break;
        const char *next = kPanels[(i + 1) % 3];
        nova::reg_set(NOVA_KEY_PREFIX "Display", next);
        nova::reg_save();
        ui::notice("Panel", "Set. The screen has to be restarted before it "
                            "changes: phylaxd1 service restart.");
    }

    // The timeouts somebody actually wants, not every integer between them —
    // the stops the slider scrubs through.
    static constexpr int TIMEOUTS = 6;
    static const int kTimeouts[TIMEOUTS];
};

const int DisplaySettings::kTimeouts[DisplaySettings::TIMEOUTS] = {
    0, 15, 30, 60, 120, 300,
};

// The MicroPython suite's labels, exactly. Somebody who has used that device
// should not have to relearn a word to change the same setting.
const char *const DisplaySettings::kLabels[DisplaySettings::ROWS] = {
    "Brightness", "Dim After", "Screen Off", "Invert", "Encoder", "Panel",
};

void open_display_settings(void) { gui::push<DisplaySettings>(); }

}  // namespace screens
}  // namespace nova
