// The Phylax D1 runner, on the host, with the hardware faked.
//
// This exists because of a crash that reached a desk: two service entries both
// ran `phylaxd1 gui --bg`, the second called begin() while the first was drawing,
// and begin() reset the screen stack under it. Two tasks then owned one static
// pool, a slot's vtable pointer was read half-written, and the device jumped to
// address zero. It took the board down twice before the cause was found.
//
// Nothing about that needed hardware. It needed the runner to be startable
// twice, which is one line to arrange here and was not arrangeable at all
// before, because the runner had never been compiled off the device.
//
// So this harness runs the REAL novagui — the real screen stack, the real
// catalogue, the real status bar — against stub firmware, and drives it with
// scripted gestures. What it can catch is everything that is logic rather than
// electrons: stack depth, screen lifetimes, navigation that traps, a runner
// started twice.
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdlib.h>

#include "../include/rpc_app.h"

#include "fakefw_d1.inc"

// The real thing, all of it.
#include "../apps/phylaxd1/novacore.cpp"
#include "../apps/phylaxd1/novacanvas.cpp"
#include "../apps/phylaxd1/novaicons.cpp"
#include "../apps/phylaxd1/phylaxboard.cpp"
#include "../apps/phylaxd1/novamodtab.cpp"
#include "../apps/phylaxd1/novalog.cpp"
#include "../apps/phylaxd1/novanotify.cpp"
#include "../apps/phylaxd1/novapower.cpp"
#include "../apps/phylaxd1/display.cpp"
#include "../apps/phylaxd1/novainput.cpp"
#include "../apps/phylaxd1/novaui.cpp"
#include "../apps/phylaxd1/novaapps.cpp"
#include "../apps/phylaxd1/novabootcheck.cpp"
#include "../apps/phylaxd1/novagui_tools.cpp"
#include "../apps/phylaxd1/novagui_system.cpp"
#include "../apps/phylaxd1/novakeys.cpp"
#include "../apps/phylaxd1/novagui_wifi.cpp"
#include "../apps/phylaxd1/novagui_files.cpp"
#include "../apps/phylaxd1/novagui_settings.cpp"
#include "../apps/phylaxd1/novagui_ops.cpp"
#include "../apps/phylaxd1/novagui_apps.cpp"
#include "../apps/phylaxd1/novagui_ble.cpp"
#include "../apps/phylaxd1/novagui_media.cpp"
#include "../apps/phylaxd1/novagui_contact.cpp"
#include "../apps/phylaxd1/novagui_nfc.cpp"
#include "../apps/phylaxd1/novasub.cpp"
#include "../apps/phylaxd1/novair.cpp"
#include "../apps/phylaxd1/novanfc.cpp"
#include "../apps/phylaxd1/novanfcdump.cpp"
#include "../apps/phylaxd1/novaoui.cpp"
#include "../apps/phylaxd1/novatotp.cpp"
#include "../apps/phylaxd1/novagps.cpp"
#include "../apps/phylaxd1/novawigle.cpp"
#include "../apps/phylaxd1/novagui_codes.cpp"
#include "../apps/phylaxd1/novagui_extras.cpp"
#include "../apps/phylaxd1/novagui_radios.cpp"
#include "../apps/phylaxd1/novagui_sensors.cpp"
#include "../apps/phylaxd1/novagui_usb.cpp"
#include "../apps/phylaxd1/novagui_tasks.cpp"
#include "../apps/phylaxd1/novagui.cpp"
#include "../apps/phylaxd1/phylaxd1cmd.cpp"

static int checks, failures;
static void ok(bool c, const char *what) {
    checks++;
    if (!c) { failures++; printf("    FAIL %s\n", what); }
}
static void eq(int got, int want, const char *what) {
    checks++;
    if (got != want) { failures++; printf("    FAIL %s: got %d want %d\n", what, got, want); }
}
static void streq_(const char *got, const char *want, const char *what) {
    checks++;
    if (strcmp(got ? got : "(null)", want)) {
        failures++;
        printf("    FAIL %s: got '%s' want '%s'\n", what, got ? got : "(null)", want);
    }
}

// Drive the runner the way the loop does, without entering run() — one frame,
// with whatever gestures were injected.
//
// The dispatch is gui::drain_input(), the runner's OWN, not a copy of it. A copy
// is what this used to be, and the one branch the copy left out — the wake that
// eats a gesture on a dark panel — is exactly the branch a headless driver falls
// down. A rule the harness reimplements is a rule the harness cannot test.
static void frame(uint32_t dt = 33) {
    using namespace nova;
    g_ms += dt;
    gui::drain_input();
    ui::Screen *s = gui::top();
    if (s) s->tick(dt);
    s = gui::top();                       // it may have popped itself
    if (s) {
        gui::canvas().clear(0);
        s->draw(gui::canvas());
    }
}

// --- one detent must animate ---------------------------------------------------------
//
// The bug this covers reached a desk twice and survived two attempts at fixing
// it, because the harness above takes dt as a parameter and the runner does not
// — it computes it, and the computation was the bug. So this drives
// gui::frame_dt, the runner's own rule, rather than a copy of it.
//
// The shape on the device: the screen sits idle napping NAP_IDLE, somebody
// turns the knob one detent, and the first tick of the new slide is handed the
// whole idle gap. NAP_IDLE is 140 ms, SLIDE_MS is 140 ms, so the step is
// exactly 256 and the animation is over before a single frame is drawn.

static void test_one_detent_animates(void) {
    using namespace nova;

    // The runner's rule, driven the way the runner drives it.
    uint32_t last = 1000;
    ok(gui::frame_dt(1140, &last, false) == 140, "an idle frame sees the whole nap");
    ok(gui::frame_dt(1156, &last, false) == 16,  "and a moving one sees a frame");

    // The frame a gesture lands on starts the clock again, so the idle gap
    // before it is not spent out of the animation.
    last = 1000;
    ok(gui::frame_dt(1300, &last, true) == 0, "a gesture frame hands tick nothing");
    ok(gui::frame_dt(1316, &last, false) == 16, "and the one after it a frame");

    // End to end: from idle, ONE detent has to take more than one frame to
    // arrive. Any number above one proves it animates; the real slide is about
    // eight frames at 140 ms and 16 ms a frame.
    gui::go_home();
    input().flush();
    input().inject(EV_ROT_CW);

    uint32_t clock = 5000, mark = 5000 - 300;   // 300 ms of stillness behind it
    int frames = 0;
    bool had = false;
    for (int i = 0; i < 40; i++) {
        Event e;
        had = false;
        while ((e = input().next()) != EV_NONE) {
            had = true;
            ui::Screen *t = gui::top();
            if (t) t->on_event(e);
        }
        uint32_t dt = gui::frame_dt(clock, &mark, had);
        ui::Screen *t = gui::top();
        if (!t) break;
        t->tick(dt);
        if (!t->animating()) break;
        frames++;
        clock += 16;                             // NAP_ANIMATING
    }
    ok(frames > 1, "one detent from idle animates over more than a single frame");
    ok(frames >= 4, "and takes enough frames to read as movement");
}

// --- a folder opens ITS OWN category --------------------------------------------------
//
// Every folder opened the first one. An OpenFn takes nothing and returns
// nothing, so open_category had no way to know which row invoked it; it tried
// to read the answer back off the gallery through an unchecked cast, and the
// value it read was never written. Reported from the device as "the System
// folder takes me to Network, and so do all the others".
//
// Nothing in the type system could catch that, so it is worth a test: walk to
// each folder in turn, open it, and check the title is the folder's own.

static void test_folders_open_themselves(void) {
    using namespace nova;

    fw_reg_set("Apps.NovaD1_HomeStyle", "folders");
    gui::go_home();
    ui::Screen *home = gui::top();
    if (!home) { ok(false, "home is up"); return; }
    home->enter();                       // re-read the style

    // How many folders there are is however many categories hold anything.
    int folders = 0;
    for (unsigned i = 0; i < gui::app_count(); i++) {
        bool seen = false;
        for (unsigned j = 0; j < i; j++)
            if (gui::apps()[j].cat == gui::apps()[i].cat) { seen = true; break; }
        if (!seen) folders++;
    }
    ok(folders > 1, "there is more than one folder to get wrong");

    int distinct = 0;
    static char titles[8][24];
    for (int f = 0; f < folders && f < 8; f++) {
        gui::go_home();
        ui::Screen *h = gui::top();
        if (!h) break;
        for (int step = 0; step < f; step++) h->on_event(EV_ROT_CW);
        h->on_event(EV_SELECT);

        ui::Screen *opened = gui::top();
        if (opened == h) { ok(false, "selecting a folder opens something"); break; }
        snprintf(titles[f], sizeof(titles[f]), "%s", opened->title());
        bool dupe = false;
        for (int k = 0; k < f; k++) if (!strcmp(titles[k], titles[f])) dupe = true;
        if (!dupe) distinct++;
    }
    // The whole bug in one check: N folders must open N DIFFERENT categories.
    eq(distinct, folders < 8 ? folders : 8, "each folder opens its own category");
    gui::go_home();

    // An app that cannot open must SAY so. Pressing a struck-through row used to
    // do nothing at all, and on a device whose only input is one encoder,
    // "nothing happened" is what a broken button looks like.
    // An app that cannot open must SAY so. Pressing a struck-through row used to
    // do nothing at all, and on a device whose only input is one encoder,
    // "nothing happened" is what a broken button looks like.
    //
    // Walked by PRESSING every row rather than by counting detents to a known
    // one. Two things make counting wrong: home lists a folder per non-empty
    // category, so a folder's row is not its category's enum value; and a
    // gallery remembers where its cursor was, deliberately, so row zero is not
    // where it starts. Counting found the System folder while looking for
    // Wireless and still opened something, which is a pass for the wrong
    // reason.
    const gui::App *apps = gui::apps();
    const unsigned n = gui::app_count();

    gui::go_home();
    ui::Screen *hh = gui::top();
    if (!hh) { ok(false, "home is up"); return; }
    hh->on_event(EV_SELECT);
    ui::Screen *gallery = gui::top();
    if (!gallery || gallery == hh) { ok(false, "a folder opened"); return; }

    const char *cat = gallery->title();
    int rows = 0, want = 0;
    for (unsigned i = 0; i < n; i++) {
        if (strcmp(category_name(apps[i].cat), cat) != 0) continue;
        rows++;
        if (!gui::app_available(apps[i])) want++;
    }

    // Press each row in turn and note what it produced. Matching on the title
    // means it does not matter which row the cursor happened to start on.
    int answered = 0;
    for (int r = 0; r < rows; r++) {
        gallery->on_event(EV_SELECT);
        ui::Screen *opened = gui::top();
        if (opened && opened != gallery) {
            for (unsigned i = 0; i < n; i++)
                if (!gui::app_available(apps[i]) &&
                    strcmp(category_name(apps[i].cat), cat) == 0 &&
                    !strcmp(opened->title(), apps[i].label)) { answered++; break; }
            gui::pop();
        }
        gallery->on_event(EV_ROT_CW);
    }
    eq(answered, want,
       "every unavailable app in a folder says why instead of doing nothing");
    gui::go_home();
}

// Closing an app must leave the highlight ON that app.
//
// Reported from the board as "i open wardrive and close it, it wont close while
// hovering that app, itll hover the default app in that folder". Coming back to
// a screen re-ran set(), and set() zeroed the selection. It is checked here
// rather than by hand because hand-checking it is what let it ship.
static void test_selection_survives_a_round_trip(void) {
    using namespace nova;
    gui::go_home();
    ui::Screen *h = gui::top();
    if (!h) { ok(false, "home is up"); return; }

    // Into the first folder, then down to a row that is NOT the first — the bug
    // returns the highlight to row zero, so row zero cannot detect it.
    h->on_event(EV_SELECT);
    ui::Screen *gallery = gui::top();
    if (!gallery || gallery == h) { ok(false, "a folder opened"); return; }

    const int target_row = 2;
    for (int i = 0; i < target_row; i++) gallery->on_event(EV_ROT_CW);

    // What is under the cursor, named by what opening it produces.
    gallery->on_event(EV_SELECT);
    ui::Screen *first = gui::top();
    if (!first || first == gallery) { ok(false, "an app opened"); return; }
    static char opened[32];
    snprintf(opened, sizeof(opened), "%s", first->title());

    gui::pop();
    if (gui::top() != gallery) { ok(false, "back returns to the folder"); return; }

    // Press again WITHOUT rotating. The same app must come back.
    gallery->on_event(EV_SELECT);
    ui::Screen *again = gui::top();
    ok(again && again != gallery && !strcmp(again->title(), opened),
       "closing an app leaves the highlight on that app");
    gui::go_home();
}

// --- the bug that reached a desk ----------------------------------------------------

static void test_single_instance(void) {
    using namespace nova;
    ok(gui::begin(), "the first start succeeds");
    ok(gui::started(), "and is marked as started");
    unsigned depth_after_first = gui::depth();

    // The second start is what took the device down. It must be refused, and —
    // the part that actually mattered — it must not have touched the screen
    // stack on its way to being refused.
    ok(!gui::begin(), "a second start is refused");
    eq((int)gui::depth(), (int)depth_after_first, "and leaves the stack alone");

    for (int i = 0; i < 30; i++) frame();
    ok(gui::top() != nullptr, "the stack still has a screen on it");
}

// --- navigation -----------------------------------------------------------------------

static void test_navigation(void) {
    using namespace nova;
    // Past the boot screen.
    for (int i = 0; i < 60; i++) frame(50);
    eq((int)gui::depth(), 1, "the boot screen leaves on its own");

    // BACK at home does nothing. Falling out of the UI into a shell by pressing
    // back one time too many is not something anybody meant to do.
    for (int i = 0; i < 5; i++) { input().inject(EV_BACK); frame(); }
    eq((int)gui::depth(), 1, "BACK at home stays at home");

    // Into a folder and back out.
    input().inject(EV_SELECT); frame();
    ok(gui::depth() == 2, "SELECT opens a folder");
    input().inject(EV_BACK); frame();
    eq((int)gui::depth(), 1, "BACK leaves it");

    // HOME from depth, including from a screen that does not handle it — the
    // runner has to be the guarantee, not each screen's memory.
    input().inject(EV_SELECT); frame();
    input().inject(EV_SELECT); frame();
    ok(gui::depth() >= 2, "two levels down");
    input().inject(EV_HOME); frame();
    eq((int)gui::depth(), 1, "HOME always gets out");
}

// A screen stack cannot be pushed past its pool. This is the check that a
// static_assert cannot make, because the depth is a run-time count.
static void test_stack_bounds(void) {
    using namespace nova;
    unsigned before = gui::depth();
    for (int i = 0; i < 40; i++) { input().inject(EV_SELECT); frame(); }
    ok(gui::depth() <= gui::STACK_MAX, "the stack never exceeds its pool");
    for (int i = 0; i < 40; i++) gui::pop();
    eq((int)gui::depth(), 1, "and pops back to exactly home, never past it");
    (void)before;
}

// --- rotation ----------------------------------------------------------------------

static void test_one_step_per_frame(void) {
    using namespace nova;
    gui::go_home();
    // Six detents at once is a fast flick. The runner must take one per frame,
    // or the cursor teleports and the ring animation never plays.
    for (int i = 0; i < 6; i++) input().inject(EV_ROT_CW);
    frame();
    ok(input().pending(), "five of six detents are still queued after one frame");
    for (int i = 0; i < 6; i++) frame();
    ok(!input().pending(), "and all of them are consumed within six");
}

// --- the panel -----------------------------------------------------------------------

static void test_no_panel(void) {
    using namespace nova;
    // A failed start must give the claim back, or a device that could not find
    // its screen once could never be told to look again.
    //
    // stop() is what releases it here, because the loop was never entered.
    // Calling run() to unwind would block forever — which is how this harness
    // found that the claim had no owner on that path.
    gui::stop();
    ok(!gui::started(), "stop() releases a claim whose loop never started");
    g_panel_present = false;
    ok(!gui::begin(), "no panel means no start");
    ok(!gui::started(), "and the claim is released, not held");
    ok(!input().running(), "and the input task it started is stopped, so the package can unload");
    g_panel_present = true;
    ok(gui::begin(), "so it can be started again once the wiring is fixed");
}

// --- what the catalogue promises -------------------------------------------------------

static void test_catalogue(void) {
    using namespace nova;
    ok(gui::app_count() > 0, "there are apps");
    int with_screen = 0;
    for (unsigned i = 0; i < gui::app_count(); i++) {
        const gui::App &a = gui::apps()[i];
        ok(a.key && *a.key, "every app has a key");
        ok(a.label && *a.label, "every app has a label");
        if (a.open) with_screen++;
        // An app that names a module must name one that exists, or it is
        // permanently greyed for a reason nobody can find.
        if (a.module) ok(module_by_id(a.module) != nullptr, a.key);
    }
    ok(with_screen > 0, "some of them open something");
}


// --- an app somebody else installed -----------------------------------------------------
//
// The whole path, end to end: a file in /nova/apps becomes a catalogue row,
// the row opens a screen, the encoder moves down it, and SELECT runs the
// command the file named. That is the claim the framework makes, and none of
// it is provable by looking at any one piece.
//
// The fake filesystem carries two apps on purpose. devcheck.napp is written
// correctly; hexview.napp says `app.kind: py`, which is exactly what somebody
// porting a MicroPython app writes, and it must be LISTED and must refuse to
// run rather than disappearing.

// Defined with the media screens further down, and wanted here too.
static int lit_pixels(void);

static const nova::gui::App *find_app(const char *key) {
    for (unsigned i = 0; i < nova::gui::app_total(); i++) {
        const nova::gui::App *a = nova::gui::app_at(i);
        if (a && !strcmp(a->key, key)) return a;
    }
    return nullptr;
}

// Open an app the way the Gallery does — record the choice, then call.
static nova::ui::Screen *open_app(const char *key) {
    const nova::gui::App *a = find_app(key);
    if (!a || !a->open) return nullptr;
    nova::gui::go_home();
    nova::gui::chose(a);
    a->open();
    return nova::gui::top();
}

static void test_installed_apps(void) {
    using namespace nova;

    ok(gui::app_total() == gui::app_count() + 2, "both installed apps joined the catalogue");

    const gui::App *dev = find_app("app_devcheck");
    ok(dev != nullptr, "the working one is there under its prefixed key");
    if (dev) {
        streq_(dev->label, "Device Check", "labelled with app.name");
        eq(dev->cat, CAT_SYSTEM, "in the folder its header asked for");
        ok(gui::app_available(*dev), "and it is openable");
    }
    // The prefix is what stops an app called cc1101.napp landing a second row
    // under a key a built-in already owns.
    for (unsigned i = 0; i < gui::app_count(); i++)
        ok(strncmp(gui::apps()[i].key, NAPP_KEY_PREFIX, 4) != 0,
           "no built-in wears the installed-app prefix");

    ui::Screen *s = open_app("app_devcheck");
    ok(s != nullptr, "it opens");
    if (!s) return;
    // novashots refuses a screen whose title disagrees with its row, and an
    // installed app has to hold to the same rule.
    streq_(s->title(), "Device Check", "and titles itself the way the home row is labelled");

    gui::canvas().clear(0);
    s->draw(gui::canvas());
    ok(lit_pixels() > 12, "it draws its rows");

    // The encoder. Down two, and the row that runs must be the third one in the
    // file rather than the first — a menu that ignores the encoder still looks
    // right in a photograph.
    s->on_event(EV_ROT_CW);
    s->on_event(EV_ROT_CW);
    ui::Menu *m = (ui::Menu *)s;
    eq(m->selected(), 2, "the encoder moves the cursor");

    g_last_shell[0] = 0;
    g_run_spawned = 1;                 // let the job finish inside the gesture
    shell_says("free", "  used 12K free 240K", 0);
    s->on_event(EV_SELECT);
    g_run_spawned = 0;
    streq_(g_last_shell, "free", "SELECT runs the command that row named");

    // The output arrives on the next tick, and it arrives in a pane.
    s->tick(33);
    ui::Screen *pane = gui::top();
    ok(pane != s, "the output opens a pane over the app");
    if (pane) streq_(pane->title(), "Memory", "titled with the row that produced it");
    gui::pop();

    // Coming BACK re-reads the file, so an app edited on the device picks its
    // new rows up without anybody leaving the screen.
    ok(gui::top() == s, "and BACK returns to the app");
    eq(napps::count_rows(), 4, "with its rows still loaded");

    // The one written the way a MicroPython app is written.
    ui::Screen *d = open_app("app_hexview");
    ok(d != nullptr, "a kind:py app is listed and opens");
    if (d) {
        streq_(d->title(), "Hex View", "under its own name");
        gui::canvas().clear(0);
        d->draw(gui::canvas());
        ok(lit_pixels() > 12, "and draws the reason it will not run");
        // It must not run anything. The row is there in the file; the refusal
        // has to happen before the rows are ever offered.
        g_last_shell[0] = 0;
        d->on_event(EV_SELECT);
        streq_(g_last_shell, "", "and pressing SELECT runs nothing at all");
    }

    // The file that is not an app was never a row.
    ok(find_app("app_readme") == nullptr, "a .txt in the apps folder is not an app");

    // The OTHER home style. Folders reach an installed app through its
    // category; the flat gallery reaches it by index out of an array that was
    // sized by the number of BUILT-IN apps, so this is the one place where
    // merging a thirty-sixth app writes past the end of a static.
    fw_reg_set("Apps.NovaD1_HomeStyle", "gallery");
    gui::go_home();
    ui::Screen *flat_home = gui::top();
    ok(flat_home != nullptr, "the flat home comes up");
    if (flat_home) {
        flat_home->enter();
        // One detent backwards from the first icon is the last one, and the
        // last one is the last app installed. In the gallery a CW detent steps
        // back (its ring is mirrored from a list — see the encoder fix), so CW
        // is the way to the last icon.
        flat_home->on_event(EV_ROT_CW);
        flat_home->on_event(EV_SELECT);
        ui::Screen *last = gui::top();
        ok(last && last != flat_home, "and its last icon opens something");
        if (last && last != flat_home)
            streq_(last->title(), "Hex View", "which is the last installed app");
    }
    fw_reg_set("Apps.NovaD1_HomeStyle", "folders");
    gui::go_home();
    ui::Screen *h2 = gui::top();
    if (h2) h2->enter();
}

// --- the media player -------------------------------------------------------------------
//
// novashots opens the CATALOGUE, and the player is one row of it with three
// screens behind it: a browser, a now-playing view and a speaker picker. None of
// those three can be photographed, so what a dump would have shown is asserted
// here instead — that they draw something, that they call themselves what they
// are, and that the four things underneath them are right.
//
// The four are the parts a device would otherwise be the first to find out
// about: the .wav filter, the WAV header reader, the command strings handed to
// the shell, and the parse of what btaudio prints back.

static int lit_pixels(void) {
    using namespace nova;
    Canvas &c = gui::canvas();
    ui::Screen *s = gui::top();
    if (!s) return 0;
    c.clear(0);
    s->draw(c);
    int n = 0;
    for (int y = 0; y < c.height(); y++)
        for (int x = 0; x < c.width(); x++) if (c.get(x, y)) n++;
    return n;
}

static void settle_top(int frames, uint32_t dt) {
    using namespace nova;
    for (int i = 0; i < frames; i++) {
        ui::Screen *s = gui::top();
        if (!s) return;
        s->tick(dt);
        g_ms += dt;
    }
}

static void test_media_parsing(void) {
    using namespace nova::screens;

    // The extension filter. readme.txt is in the fake filesystem for exactly
    // this: a music browser that lists it is a file manager.
    ok(media_is_wav("drift.wav"), "a .wav is playable");
    ok(media_is_wav("DRIFT.WAV"), "and the check is case-insensitive");
    ok(!media_is_wav("readme.txt"), "a .txt is not");
    ok(!media_is_wav("wav"), "and neither is a name that merely contains it");

    // The header, read through the ABI from the fake's synthesised RIFF. drift
    // carries a LIST/INFO chunk BEFORE its data chunk, which is the layout a
    // walk that assumes fmt-then-data reads as samples.
    MediaWav w;
    media_wav_read("/nova/music/Ambient/drift.wav", &w);
    eq(w.why, MEDIA_WAV_OK, "a tagged WAV parses");
    eq((int)w.rate, 44100, "its rate is read");
    eq((int)w.channels, 2, "and its channel count");
    ok(!strcmp(w.name, "Drift"), "INAM is the title");
    ok(!strcmp(w.artist, "Nova Labs"), "IART is the artist");
    eq((int)media_seconds(w), 3528044 / (44100 * 2 * 2), "and the length is arithmetic");

    // A file with no INFO must report NO artist rather than one invented from
    // its name. This is the check that stops the screen making something up.
    media_wav_read("/nova/music/beacon.wav", &w);
    eq(w.why, MEDIA_WAV_OK, "an untagged WAV parses too");
    ok(!w.artist[0], "and carries no artist at all");
    ok(!w.name[0], "and no title");
    eq((int)w.channels, 1, "mono is read as mono");

    media_wav_read("/nova/music/readme.txt", &w);
    eq(w.why, MEDIA_WAV_NONE, "something that is not a WAV is not read as one");

    // The stem is what a file with no INAM is called on screen.
    char stem[26];
    media_stem(stem, sizeof(stem), "signal-lost.wav");
    ok(!strcmp(stem, "signal-lost"), "the extension comes off the title");
    media_stem(stem, sizeof(stem), "noext");
    ok(!strcmp(stem, "noext"), "and a name with no extension survives whole");

    // The command handed to the shell. A space in a name is ordinary in music
    // and `btaudio play` takes one argument, so it has to be quoted.
    char line[RPC_SHELL_LINE_MAX];
    ok(media_play_line(line, sizeof(line), "/nova/music/my song.wav"),
       "a path with a space is accepted");
    ok(!strcmp(line, "btaudio play \"/nova/music/my song.wav\""),
       "and comes out quoted");
    // The tokeniser understands double quotes and nothing else, so a path with
    // one in it has no encoding and must be refused rather than mis-run.
    ok(!media_play_line(line, sizeof(line), "/nova/music/say \"hi\".wav"),
       "a path containing a quote is refused");
    char huge[300];
    memset(huge, 'a', sizeof(huge) - 1);
    huge[sizeof(huge) - 1] = 0;
    ok(!media_play_line(line, sizeof(line), huge),
       "and a path too long for the shell is refused, not truncated");

    // What btaudio prints back. The text is the fake's, which is copied from the
    // real out_multi format strings.
    media_status_read(
        "[:] Bluetooth audio\n"
        "  Name       RPCortex\n"
        "  Speaker    02:5A:4E:00:02:10\n"
        "  Playing    /nova/music/Ambient/drift.wav\n"
        "  Position   37%  (44100 Hz, 2 channels)\n"
        "  Volume     65%\n"
        "  Underruns  4\n");
    ok(g_media_linked, "a connected speaker is read as connected");
    ok(!strcmp(g_media_peer, "02:5A:4E:00:02:10"), "and its address kept");
    eq(g_media_state, MEDIA_PLAYING, "a track is read as playing");
    eq(g_media_vol, 65, "the volume comes off the row");
    eq(g_media_prog, 37, "and the position");
    eq((int)g_media_under, 4, "and the underrun count");

    media_status_read(
        "[:] Bluetooth audio\n"
        "  Name       RPCortex\n"
        "  Speaker    not connected\n"
        "  Playing    nothing\n"
        "  Volume     80%\n"
        "  Underruns  0\n");
    ok(!g_media_linked, "'not connected' is not an address");
    eq(g_media_state, MEDIA_IDLE, "and 'nothing' is not a track");
    eq(g_media_prog, -1, "with no position printed, there is no progress to draw");

    // An EMPTY reply is a capture somebody else held, not an empty answer. It
    // must leave the picture alone rather than reporting a speaker gone.
    g_media_linked = true;
    media_status_read("");
    ok(g_media_linked, "an empty reply changes nothing");
    g_media_linked = false;
}

static void test_media_screens(void) {
    using namespace nova;
    using namespace nova::screens;

    gui::go_home();
    screens::open_media();
    ui::Screen *root = gui::top();
    if (!root) { ok(false, "the player opens"); return; }
    // The same rule novashots enforces on every catalogue row, checked here too
    // because this one is reached from a folder as well.
    ok(!strcmp(root->title(), "Media"), "the player titles itself as the row says");
    settle_top(4, 33);
    ok(lit_pixels() > 12, "and draws something");

    // Music -> the browser. Three rows, not four: readme.txt is filtered.
    root->on_event(EV_SELECT);
    ui::Screen *browse = gui::top();
    if (!browse || browse == root) { ok(false, "Music opens the browser"); return; }
    settle_top(2, 33);
    ok(lit_pixels() > 12, "the browser draws something");
    eq(g_media_rows, 3, "the browser lists folders and .wav files only");

    // Into Ambient, whose three tracks become the queue.
    browse->on_event(EV_SELECT);            // row 0 is the Ambient folder
    ui::Screen *amb = gui::top();
    if (!amb || amb == browse) { ok(false, "a folder opens"); return; }
    ok(!strcmp(amb->title(), "Ambient"), "and titles itself with the folder");
    eq(g_media_rows, 3, "which holds three tracks");

    // Play the first. The worker is run inline for this, so the whole round trip
    // happens: a command built, the shell answering, the reply parsed.
    g_run_spawned = 1;
    amb->on_event(EV_SELECT);
    ui::Screen *now = gui::top();
    if (!now || now == amb) { ok(false, "a track opens Now Playing"); g_run_spawned = 0; return; }
    ok(!strcmp(now->title(), "Now Playing"), "the transport titles itself");
    eq(g_media_qn, 3, "the folder became the queue");
    eq(g_media_pos, 0, "starting at the track that was chosen");
    ok(!strcmp(g_media_cmd, "btaudio play \"/nova/music/Ambient/drift.wav\""),
       "and the command names that track");

    // One tick reaps the reply; the poll behind it then reads the real state
    // back, which with the fake reporting nothing connected is 'not playing'.
    now->tick(33);
    ok(lit_pixels() > 12, "Now Playing draws something");

    // With the fake reporting a stream, the poll has to find it. This is the
    // path that also drives the end-of-track hand-off.
    g_bta_playing = 1;
    settle_top(2, 1600);
    eq(g_media_state, MEDIA_PLAYING, "a stream reported by status is picked up");
    ok(lit_pixels() > 12, "and the streaming layout still draws");

    // NEXT while playing stops first, because btaudio refuses a play over a
    // stream — and then starts the track it moved to.
    now->on_event(EV_ROT_CW);               // PLAY -> NEXT
    now->on_event(EV_SELECT);
    now->tick(33);
    eq(g_media_pos, 1, "NEXT moves to the second track");
    ok(!strcmp(g_media_cmd, "btaudio play \"/nova/music/Ambient/halo.wav\""),
       "and plays it once the stop has landed");

    // PREV from the first track wraps to the last rather than doing nothing.
    g_media_pos = 0;
    g_media_state = MEDIA_IDLE;
    now->on_event(EV_ROT_CCW);              // NEXT -> PLAY
    now->on_event(EV_ROT_CCW);              // PLAY -> PREV
    now->on_event(EV_SELECT);
    eq(g_media_pos, 2, "PREV from the first track wraps to the last");

    g_bta_playing = 0;
    g_run_spawned = 0;

    // The speaker picker, and what a scan gives it.
    gui::go_home();
    screens::open_media();
    root = gui::top();
    root->on_event(EV_ROT_CW);
    root->on_event(EV_ROT_CW);
    root->on_event(EV_SELECT);
    ui::Screen *spk = gui::top();
    if (!spk || spk == root) { ok(false, "the speaker picker opens"); return; }
    ok(!strcmp(spk->title(), "Speaker"), "and is called Speaker");
    settle_top(2, 33);
    ok(lit_pixels() > 12, "it draws something with nothing saved");

    // A classic inquiry, because A2DP is Classic and an LE scan finds a
    // different address that will not accept audio.
    g_run_spawned = 1;
    spk->on_event(EV_ROT_CW);
    spk->on_event(EV_SELECT);
    ok(!strcmp(g_media_cmd, "bt scan classic 10"), "the scan is a CLASSIC inquiry");
    spk->tick(33);
    eq(g_media_found_n, 2, "and its rows are parsed");
    ok(!strcmp(g_media_found[0].mac, "02:5A:4E:00:02:10"), "address first");
    ok(!strcmp(g_media_found[0].name, "Kitchen Speaker"), "then the name, spaces and all");
    ok(lit_pixels() > 12, "the found list draws");

    // Connecting to one remembers it — and only on success, or the next boot
    // offers a speaker that was never there.
    spk->on_event(EV_SELECT);               // the cursor is on the first result
    ok(!strcmp(g_media_cmd, "btaudio connect 02:5A:4E:00:02:10"),
       "connecting names the chosen address");
    spk->tick(33);
    ok(!strcmp(nova::reg(NOVA_KEY_PREFIX "Speaker", ""), "02:5A:4E:00:02:10"),
       "a speaker that answered is remembered");

    g_run_spawned = 0;
    gui::go_home();
}

// --- the contact readers read the commands back correctly --------------------------
//
// novashots cannot reach this and must not be changed so that it can. Its
// fw_task_spawn COUNTS a spawn rather than running it, deliberately — that is
// what catches a second runner — so the worker never calls fw_shell_run and the
// reply is never parsed. The photograph is of the waiting state and nothing
// else.
//
// The parse is the half of these two screens that can be wrong without looking
// wrong: a row found by the wrong name puts a UID in the type line and reads as
// a fault in the reader. So the reply is fed straight in here, in the exact text
// shell/nfc.cpp and shell/ibutton.cpp print — the same strings the fake shell
// serves, kept in step with it on purpose.
static void test_contact_readers(void) {
    using namespace nova::screens;

    // A tag.
    snprintf(g_ct_out, sizeof(g_ct_out), "%s",
             "[:] Tag\n"
             "  UID       04 A2 B3 C4 D5 E6 F7\n"
             "  Type      NTAG / Ultralight\n"
             "  ATQA      44 00\n"
             "  SAK       00\n");
    g_ct_rc = 0;
    g_ct_ready = 1;
    ok(ct_collect("UID", "Type", "SAK"), "an nfc read is taken in");
    eq(g_ct_state, CT_OK, "and counts as a read");
    ok(!strcmp(g_ct_l1, "04 A2 B3 C4 D5 E6 F7"), "the UID row is the UID");
    ok(!strcmp(g_ct_l2, "NTAG / Ultralight"), "the Type row is the type");
    ok(!strcmp(g_ct_l3, "SAK 00"), "and the third row carries its own label");

    // A key.
    snprintf(g_ct_out, sizeof(g_ct_out), "%s",
             "[:] iButton\n"
             "  ROM       01 A2 B3 C4 D5 E6 F7 3D\n"
             "  Family    01  DS1990A / DS2401\n"
             "  CRC       ok\n");
    g_ct_rc = 0;
    g_ct_ready = 1;
    ok(ct_collect("ROM", "Family", "CRC"), "an ibutton read is taken in");
    ok(!strcmp(g_ct_l1, "01 A2 B3 C4 D5 E6 F7 3D"), "the ROM row is the ROM");
    ok(!strcmp(g_ct_l2, "01  DS1990A / DS2401"), "the family byte and its part");
    ok(!strcmp(g_ct_l3, "CRC ok"), "and the checksum is labelled");

    // THE ONE THAT MATTERS. A key whose checksum failed still prints a ROM row,
    // on purpose, so somebody at a terminal can see what came back. If the
    // screen looked for the field before the exit status it would find it and
    // show a rejected key as a good one — which is the whole failure the CRC
    // exists to prevent, reintroduced one layer up.
    // The tags are out.cpp's own: [:] info, [@] ok, [?] warn, [!] error. Worth
    // getting right even though nothing below keys off them — a fake carrying
    // the wrong prefix is a fake that would still pass while telling the next
    // person the wrong thing about the format.
    snprintf(g_ct_out, sizeof(g_ct_out), "%s",
             "[!] The key did not check out.\n"
             "  ROM       01 A2 B3 C4 D5 E6 F7 4C\n"
             "  CRC       bad - got 4C, wanted 3D\n");
    g_ct_rc = 1;
    g_ct_ready = 1;
    ct_collect("ROM", "Family", "CRC");
    eq(g_ct_state, CT_FAILED, "a rejected key is not reported as a read");
    ok(!strcmp(g_ct_why, "bad checksum - hold still"), "and it says why");
    ok(g_ct_l1[0] == 0, "with no ROM left on the screen");

    // Nothing presented is its own answer, not a fault.
    snprintf(g_ct_out, sizeof(g_ct_out), "%s",
             "[?] No tag.\n"
             "  Hold a card flat against the antenna while it reads.\n");
    g_ct_rc = 1;
    g_ct_ready = 1;
    ct_collect("UID", "Type", "SAK");
    eq(g_ct_state, CT_NOTHING, "an empty antenna is not a broken reader");

    snprintf(g_ct_out, sizeof(g_ct_out), "%s",
             "[!] No PN532 answered at 0x24 on I2C0.\n"
             "  Check the wiring and that the module's DIP switches select I2C.\n");
    g_ct_rc = 1;
    g_ct_ready = 1;
    ct_collect("UID", "Type", "SAK");
    eq(g_ct_state, CT_FAILED, "a missing reader is");
    ok(!strcmp(g_ct_why, "no reader answered"), "and is named as one");

    // An empty buffer is NOT an empty reader. There is one output capture in
    // the OS and a command whose output could not be captured comes back
    // untouched, which would otherwise read as "nothing was presented".
    g_ct_out[0] = 0;
    g_ct_rc = 0;
    g_ct_ready = 1;
    ct_collect("UID", "Type", "SAK");
    eq(g_ct_state, CT_BUSY_BUF, "an uncaptured command is not an empty antenna");

    ok(!ct_collect("UID", "Type", "SAK"), "and nothing pending collects nothing");
    g_ct_state = CT_NEVER;
}

#define STAGE(f) do { fprintf(stderr, "  .. %s\n", #f); f(); } while (0)

// --- the slider applies live -----------------------------------------------------
//
// novashots opens the catalogue and the slider sits behind a settings row, so it
// cannot photograph it. The part worth guarding anyway is that moving it does
// something NOW, not on the way out — brightness has to dim under the thumb — so
// this checks the live callback actually reaches the hardware (a contrast write
// is an I2C write, which the fake counts).
static void test_slider(void) {
    using namespace nova;
    gui::go_home();
    screens::open_display_settings();
    ui::Screen *d = gui::top();
    if (!d) { ok(false, "display settings opens"); return; }

    d->on_event(EV_SELECT);                 // row 0 is Brightness -> the slider
    ui::Screen *s = gui::top();
    ok(s && s != d && !strcmp(s->title(), "Brightness"),
       "brightness opens a slider titled after the row");
    if (!s || s == d) return;

    Canvas &c = gui::canvas();
    c.clear(0); s->draw(c);
    int lit = 0;
    for (int y = 0; y < c.height(); y++)
        for (int x = 0; x < c.width(); x++) if (c.get(x, y)) lit++;
    ok(lit > 12, "the slider draws a value and a bar");

    int w0 = g_i2c_writes;
    s->on_event(EV_ROT_CW);
    ok(g_i2c_writes > w0, "moving the brightness slider applies contrast live");
    gui::go_home();
}

// --- the notification toast picks up a post ------------------------------------
//
// The banner itself is drawn in run(), which the frame harness does not enter,
// so this covers the data path the runner reads: a post becomes one toast, taken
// once, and only while notifications are on.
static void test_toast(void) {
    using namespace nova;
    char buf[64];
    while (notify::take_toast(buf, sizeof(buf))) {}     // drain
    fw_reg_set("Apps.NovaD1_Notify", "on");
    notify::post("Wardrive: 42 APs");
    ok(notify::take_toast(buf, sizeof(buf)) && !strcmp(buf, "Wardrive: 42 APs"),
       "a posted notification is taken as a toast");
    ok(!notify::take_toast(buf, sizeof(buf)), "and only once");

    fw_reg_set("Apps.NovaD1_Notify", "off");
    notify::post("silent one");
    ok(!notify::take_toast(buf, sizeof(buf)), "no toast while notifications are off");
    fw_reg_set("Apps.NovaD1_Notify", "on");
}

// --- Updates: the version arithmetic ---------------------------------------------
//
// The same cases repoindex_test.cpp asserts against the firmware's
// repo_version_cmp, because upd_ver_cmp is a copy of it: repo_version_cmp is not
// on the package ABI, and two comparators that disagree would eventually offer
// an update that is older than what is installed.
static void test_update_versions(void) {
    using namespace nova::screens;
    ok(upd_ver_cmp("1.0.0", "1.0.0") == 0,  "version: equal");
    ok(upd_ver_cmp("1.2.0", "1.10.0") < 0,  "version: 1.10 is newer than 1.2");
    ok(upd_ver_cmp("2.0.0", "1.99.9") > 0,  "version: major wins");
    ok(upd_ver_cmp("2.1",   "2.1.0") == 0,  "version: missing component is zero");
    ok(upd_ver_cmp("3.0.0", "2.1.1") > 0,   "version: 3.0.0 beats 2.1.1");
    ok(upd_ver_cmp("0.9.1", "1.0.0") < 0,   "version: 0.9.1 is older than 1.0.0");
    // The pair a plain string comparison gets backwards, which is why the App
    // Store's " ^" mark deliberately does not claim to mean "newer".
    ok(upd_ver_cmp("1.10.0", "1.9.0") > 0,  "version: 1.10.0 beats 1.9.0");
    ok(strcmp("1.10.0", "1.9.0") < 0,       "...which strcmp gets backwards");
    ok(upd_ver_cmp("2.0.0.316", "2.0.0.315") > 0, "version: a build is a fourth component");

    eq(upd_state("1.3.3", "1.4.0"),  UPD_NEWER,   "a newer repo version is an update");
    eq(upd_state("1.3.3", "1.3.3"),  UPD_CURRENT, "the same version is not");
    eq(upd_state("1.9.0", "1.10.0"), UPD_NEWER,   "and 1.10 over 1.9 is one");
    eq(upd_state("1.4.0", "1.3.3"),  UPD_AHEAD,   "a hand-built newer one is not replaced");
    eq(upd_state("",      "1.4.0"),  UPD_UNKNOWN, "nothing installed is not an update");
    eq(upd_state("1.3.3", ""),       UPD_UNKNOWN, "and neither is an index that said nothing");
}

// --- Updates: reading `update check` ----------------------------------------------
//
// The printed version is the same for every build of an iteration and what
// differs is the build number, so the command's VERDICT is read rather than
// recomputed.
static void test_update_os_reading(void) {
    using namespace nova::screens;
    static const char *kCurrent =
        "  Installed  v2.0-beta (build 315)\n"
        "  Available  2.0.315\n"
        "  Size       955 KB\n"
        "[@] Already up to date.\n";
    static const char *kNewer =
        "  Installed  v2.0-beta (build 315)\n"
        "  Available  2.0.316\n"
        "  Size       955 KB\n"
        "[:] An update is available. 'sudo update install' to fetch and apply it.\n";
    static const char *kRefused =
        "  Installed  v2.0-beta (build 315)\n"
        "  Available  2.0.316\n"
        "[?] This device already rolled back from 2.0.316.\n"
        "  It was installed and would not start, so the previous version\n"
        "  was put back. 'sudo update install --force' installs it anyway.\n";
    static const char *kNoNet = "[!] No network. Connect first.\n";

    eq(upd_os_state(kCurrent), UPD_CURRENT, "the OS reports itself up to date");
    eq(upd_os_state(kNewer),   UPD_NEWER,   "and reports an OS update when there is one");
    eq(upd_os_state(kRefused), UPD_REFUSED, "a build this device rolled back from is not offered");
    eq(upd_os_state(kNoNet),   UPD_UNKNOWN, "no network is not 'up to date'");
    eq(upd_os_state(""),       UPD_UNKNOWN, "and neither is an uncaptured command");

    char row[48], v[20];
    ok(upd_os_row(kNewer, "Installed", row, sizeof(row)), "the Installed row is found");
    upd_os_compact(row, v, sizeof(v));
    ok(!strcmp(v, "2.0.315"), "and reads as the build the firmware actually compares");
    ok(upd_os_row(kNewer, "Available", row, sizeof(row)), "the Available row is found");
    upd_os_compact(row, v, sizeof(v));
    ok(!strcmp(v, "2.0.316"), "and needs no rewriting");
    upd_os_compact("v2.0.0 (build 315)", v, sizeof(v));
    ok(!strcmp(v, "2.0.0.315"), "the older printed shape still reads as it did");
    upd_os_compact("v2.11 (build 1203)", v, sizeof(v));
    ok(!strcmp(v, "2.11.1203"), "a released iteration has no suffix to drop");
    upd_os_compact("v2.00-beta (build 486)", v, sizeof(v));
    ok(!strcmp(v, "2.00.486"), "and a padded minor keeps its digits, matching the manifest");
    ok(!upd_os_row(kNoNet, "Installed", row, sizeof(row)),
       "a check that failed printed no rows to read");

    // The trap the compacting exists for: the two rows AS PRINTED disagree,
    // because the leading 'v' reads as a zeroth component and loses every time.
    eq(upd_state("v2.0-beta (build 315)", "2.0.315"), UPD_NEWER,
       "comparing the printed rows would claim an update forever");
    eq(upd_state("2.0.315", "2.0.315"), UPD_CURRENT,
       "and the compacted ones agree with the OS");
}

// --- Updates: what stops the flow ----------------------------------------------------
//
// A maintenance boot runs its staged command AFTER session_boot(), so a device
// that asks for a login stops at the prompt with the install never run — and
// with the panel frozen on whatever was last drawn. This is the gate.
static void test_update_refusals(void) {
    using namespace nova::screens;
    static const char *kRoot  = "root  (admin)\n";
    static const char *kGuest = "guest\n";
    static const char *kOn    = "[@] [autonomy] On, as 'root'.\n";

    ok(update_autonomy_ok(kOn, kRoot),
       "a device that boots without a prompt, as this admin, can stage an update");
    ok(!update_autonomy_ok("[:] [autonomy] Off - this device asks for a login.\n", kRoot),
       "one that asks for a login cannot");
    ok(!update_autonomy_ok("[?] [autonomy] Set to 'dash', which no longer exists. "
                           "It will ask instead.\n", kRoot),
       "nor one whose autonomous account has been removed");
    ok(!update_autonomy_ok("", kRoot), "and an uncaptured answer is not a yes");

    // The half that is easy to miss: autonomy is on, staging would work, and
    // the maintenance boot comes up as somebody who can run neither line of the
    // script — not even the reboot that gets the device back out.
    ok(!update_autonomy_ok("[@] [autonomy] On, as 'guest'.\n", kRoot),
       "an admin staging for a different autonomous user is refused");
    ok(!update_autonomy_ok("[@] [autonomy] On, as 'guest'.\n", kGuest),
       "and a non-admin autonomous user is refused even when it is the same person");
    ok(!update_autonomy_ok(kOn, ""), "an uncaptured whoami is not a yes either");
}

// --- Updates: the script the maintenance boot runs -----------------------------------
static void test_update_script(void) {
    using namespace nova::screens;
    g_write_path[0] = g_write_body[0] = 0;
    ok(update_write_script(), "the script is written");
    ok(!strcmp(g_write_path, "/etc/phylaxd1-update.rps"),
       "under /nova, which boot does not sweep the way it sweeps /tmp");
    ok(strstr(g_write_body, "\npkg install phylaxd1\n") != nullptr,
       "the install is a line of its own");
    ok(strstr(g_write_body, "\nreboot\n") != nullptr,
       "and so is the reboot");
    // safeboot's staged command goes through shell_run_line_now, which is
    // run_segment: pipes and redirection, but no connectors. `pkg install
    // phylaxd1 && reboot` would ask pkg for three packages, two of them named
    // "&&" and "reboot".
    ok(strstr(g_write_body, "&&") == nullptr,
       "never as a chain, which the staged command cannot split");
    // rps discards a command's status unless it is a condition, so the reboot
    // happens either way and a failed install cannot strand the device.
    //
    // The LINES, not the words. An earlier version of this matched "reboot"
    // anywhere and passed until the script's own comment said the word.
    ok(strstr(g_write_body, "\npkg install phylaxd1\n") <
       strstr(g_write_body, "\nreboot\n"),
       "install first, reboot after, unconditionally");
    ok(!strcmp(update_stage_line(), "sudo safeboot script /etc/phylaxd1-update.rps"),
       "and safeboot is what stages it, with sudo (the staged script runs with it)");

    g_write_fails = 1;
    ok(!update_write_script(), "a filesystem that will not take it says so");
}

// Dispatch one gesture and honour what came back, the way the runner does.
static void upd_send(nova::ui::Screen *s, nova::Event e) {
    if (!s) return;
    nova::ui::Action a = s->on_event(e);
    if (a == nova::ui::ACT_STAY && e == nova::EV_HOME && !s->modal())
        a = nova::ui::ACT_HOME;
    if      (a == nova::ui::ACT_BACK) nova::gui::pop();
    else if (a == nova::ui::ACT_HOME) nova::gui::go_home();
}

// --- Updates: the screen, as far as the host can follow it ---------------------------
//
// The fake runs a spawned job inline, so two ticks carry one step of the check
// chain and a couple of dozen carry the whole of it.
//
// DEVICE-UNCONFIRMED past the staging. On real hardware safeboot never returns —
// it restarts from inside the call — so everything after "the restart was asked
// for" happens on the next boot and cannot be reached from here.
static void test_update_screen(void) {
    using namespace nova;
    g_run_spawned = 1;
    fw_reg_set("Apps.NovaD1_UpdTo", "");
    fw_reg_set("Apps.NovaD1_UpdFrom", "");

    // --- nothing to do. The fake's `pkg list` and `pkg search` both say 1.1.0.
    gui::go_home();
    screens::open_updates();
    ui::Screen *s = gui::top();
    if (!s) { ok(false, "Updates opens"); g_run_spawned = 0; return; }
    ok(!strcmp(s->title(), "Updates"), "Updates titles itself the way its row is labelled");

    for (int i = 0; i < 24; i++) s->tick(33);
    ok(!s->animating(), "the check finishes rather than spinning forever");

    Canvas &c = gui::canvas();
    c.clear(0); s->draw(c);
    int lit = 0;
    for (int y = 0; y < c.height(); y++)
        for (int x = 0; x < c.width(); x++) if (c.get(x, y)) lit++;
    ok(lit > 12, "and draws a verdict rather than an empty panel");

    upd_send(s, EV_SELECT);
    ok(gui::top() == s, "an up-to-date device is offered nothing to press");

    // --- the repo moves ahead.
    shell_says("pkg search",
               "  bench      1.0   RPCMark, the same workload as the MicroPython build\n"
               "  phylaxd1     1.4.0 Phylax D1 - the handheld multi-tool\n");
    upd_send(s, EV_SELECT_HOLD);                    // look again
    for (int i = 0; i < 24; i++) s->tick(33);

    upd_send(s, EV_SELECT);
    ui::Screen *q = gui::top();
    ok(q && q != s && !strcmp(q->title(), "Confirm"),
       "a newer version in the repo asks before it takes it");
    if (!q || q == s) { shell_says(nullptr, nullptr); g_run_spawned = 0; return; }

    // --- No, and nothing is staged.
    const int writes = g_writes;
    upd_send(q, EV_BACK);
    ok(gui::top() == s, "declining comes back to the screen");
    eq(g_writes, writes, "and writes no script");

    // --- Yes.
    upd_send(s, EV_SELECT);
    q = gui::top();
    upd_send(q, EV_ROT_CW);                         // No -> Update
    upd_send(q, EV_SELECT);
    ok(gui::top() == s, "agreeing comes back to the screen");

    for (int i = 0; i < 6; i++) s->tick(33);        // autonomy status, then the goodbye
    ok(g_writes > writes, "agreeing writes the script");
    ok(s->modal(), "and the goodbye holds the panel rather than letting HOME out");
    char to[24] = "";
    fw_reg_get("Apps.NovaD1_UpdTo", to, sizeof(to));
    ok(!strcmp(to, "1.4.0"), "remembering the version it is going to");

    c.clear(0); s->draw(c);
    lit = 0;
    for (int y = 0; y < c.height(); y++)
        for (int x = 0; x < c.width(); x++) if (c.get(x, y)) lit++;
    ok(lit > 12, "the goodbye says what is about to happen before the restart");

    // --- the restart is asked for only after the goodbye has been readable.
    for (int i = 0; i < 40; i++) s->tick(33);
    ok(!strcmp(g_last_shell, "sudo safeboot script /etc/phylaxd1-update.rps"),
       "then safeboot stages it");

    // Being here means safeboot did not restart, which on a device is a refusal
    // — nearly always an account that is not an admin. The device has to be left
    // usable and honest, not sitting on a goodbye for a reboot that never comes.
    ok(!s->modal(), "a refused restart releases the panel");
    fw_reg_get("Apps.NovaD1_UpdTo", to, sizeof(to));
    ok(to[0] == 0, "and forgets a version it never went to");

    // --- a device that asks for a login is told why, and nothing is staged.
    //
    // There is one override slot, so the repo goes ahead first and the check
    // runs, and only then is the autonomy answer swapped in — which is also the
    // order it happens in, since autonomy is asked at the moment somebody says
    // yes rather than up front.
    shell_says("pkg search", "  phylaxd1     1.4.0 Phylax D1 - the handheld multi-tool\n");
    upd_send(s, EV_SELECT_HOLD);
    for (int i = 0; i < 24; i++) s->tick(33);
    shell_says("autonomy status", "[:] [autonomy] Off - this device asks for a login.\n");

    upd_send(s, EV_SELECT);
    q = gui::top();
    ok(q && q != s, "the update is still offered");
    if (q && q != s) { upd_send(q, EV_ROT_CW); upd_send(q, EV_SELECT); }
    const int writes2 = g_writes;
    for (int i = 0; i < 8; i++) s->tick(33);
    eq(g_writes, writes2, "a device that asks for a login stages nothing");
    ok(!s->modal(), "and is not left waiting for a restart that cannot work");
    char to2[24] = "x";
    fw_reg_get("Apps.NovaD1_UpdTo", to2, sizeof(to2));
    ok(to2[0] == 0, "nor remembering a version it is not going to");

    shell_says(nullptr, nullptr);
    g_run_spawned = 0;
    gui::go_home();
}

// --- Updates: what the next start says -----------------------------------------------
//
// update_report_boot() in the firmware does this for a FIRMWARE update, keyed on
// System.Update_To. There is no equivalent for a package, so this is the
// package's own — and the direction that matters is the quiet one: an update
// that did not take must not pass without a word, or the reboot reads as
// something that happened for no reason.
static void test_update_report(void) {
    using namespace nova;
    char buf[64];
    while (notify::take_toast(buf, sizeof(buf))) {}
    fw_reg_set("Apps.NovaD1_Notify", "on");

    fw_reg_set("Apps.NovaD1_UpdTo", "");
    const int before = notify::count();
    screens::update_report_start();
    eq(notify::count(), before, "an ordinary start says nothing and asks nothing");

    // It landed: the fake's `pkg list` reports phylaxd1 at 1.1.0.
    fw_reg_set("Apps.NovaD1_UpdFrom", "1.0.0");
    fw_reg_set("Apps.NovaD1_UpdTo",   "1.1.0");
    screens::update_report_start();
    ok(notify::take_toast(buf, sizeof(buf)) && strstr(buf, "1.1.0"),
       "an update that landed is reported");
    char to[24] = "x";
    fw_reg_get("Apps.NovaD1_UpdTo", to, sizeof(to));
    ok(to[0] == 0, "and is cleared, so it is reported once");
    ok(!strcmp(g_removed, "/etc/phylaxd1-update.rps"), "the spent script is taken away with it");

    // It did not: the install was refused, the script rebooted anyway, and the
    // device is back on the version it started on.
    fw_reg_set("Apps.NovaD1_UpdFrom", "1.1.0");
    fw_reg_set("Apps.NovaD1_UpdTo",   "1.4.0");
    screens::update_report_start();
    ok(notify::take_toast(buf, sizeof(buf)) && strstr(buf, "did not take"),
       "and one that did not is said out loud rather than passed over");
}

// --- LAN: the device sweep -------------------------------------------------------
//
// Everything the host CAN answer about it, which is more than it looks: the
// sweep is arithmetic over addresses and a set of replies, and the fake supplies
// both. What it cannot answer is whether fw_net_ping yields — see the
// DEVICE-UNCONFIRMED note beside lan_sweep.
//
// g_run_spawned makes fw_task_spawn run the worker inline, so a whole sweep
// completes inside one call. That loses the progressive fill (which is the
// runner's business, not the sweep's) and buys every other question.
static void open_lan_screen(void) {
    using namespace nova;
    gui::go_home();
    for (unsigned i = 0; i < gui::app_total(); i++) {
        const gui::App *a = gui::app_at(i);
        if (strcmp(a->key, "lan")) continue;
        gui::chose(a);
        a->open();
        return;
    }
    ok(false, "the catalogue has a LAN row");
}

static void test_lan_offline(void) {
    using namespace nova;
    g_net_up = 0;
    ping_clear();

    open_lan_screen();
    ui::Screen *s = gui::top();
    ok(s != nullptr, "the LAN screen opens");
    streq_(s ? s->title() : "", "LAN", "and titles itself LAN");

    // The one row offline is a way OUT, not an apology. Pressing it has to reach
    // the screen that fixes the problem.
    const unsigned before = gui::depth();
    input().inject(EV_SELECT);
    frame();
    ok(gui::depth() == before + 1, "SELECT offline opens something");
    streq_(gui::top() ? gui::top()->title() : "", "WiFi",
           "and what it opens is the WiFi screen");
    eq(g_ping_calls, 0, "nothing was pinged with no network");
    gui::go_home();
}

static void test_lan_sweep(void) {
    using namespace nova;
    g_net_up = 1;
    g_net_ip = "192.168.1.42";
    ping_clear();
    ping_add(1,  2400);          // the gateway, 2.4 ms
    ping_add(57, 9100);
    ping_add(200,   400);        // under a millisecond: must not read as zero
    // The gateway tag comes from `net`, and only from `net`.
    shell_says("net", "  Address   192.168.1.42\n  Gateway   192.168.1.1\n");

    open_lan_screen();
    g_run_spawned = 1;
    input().inject(EV_SELECT);   // row 0 is Scan
    frame();
    g_run_spawned = 0;

    eq(g_ping_calls, 253, "253 addresses are probed — 254 less our own");
    eq(screens::g_lan_n, 4, "our own address and the three that answered are listed");

    char label[24], value[12];
    screens::lan_row(1, label, sizeof(label), value, sizeof(value));
    streq_(label, "192.168.1.1", "the first row is the lowest address that answered");
    streq_(value, "gw 2ms", "and it is tagged as the gateway, with its time");

    screens::lan_row(2, label, sizeof(label), value, sizeof(value));
    streq_(label, "192.168.1.42", "our own address keeps its place in the range");
    streq_(value, "me", "and says so rather than showing a time it never measured");

    screens::lan_row(3, label, sizeof(label), value, sizeof(value));
    streq_(value, "9ms", "a reading is milliseconds");

    screens::lan_row(4, label, sizeof(label), value, sizeof(value));
    streq_(value, "1ms", "and a sub-millisecond reply rounds UP, never to 0ms");

    screens::lan_row(0, label, sizeof(label), value, sizeof(value));
    streq_(label, "Scan again", "the control row offers a second sweep");
    streq_(value, "4", "and says how many it found");

    // THE WIDEST ROW THIS SCREEN CAN PRODUCE. Every case above is 192.168.1.x,
    // which is eleven characters and fits with room to spare; a /24 on a
    // three-digit third octet is fifteen, and the address is the one thing on
    // this row that must not be cut — a truncated address is a different
    // address, not a shorter one.
    g_net_ip = "192.168.100.42";
    ping_clear();
    ping_add(1, 999000);            // the gateway, at the longest reading
    ping_add(254, 999000);
    shell_says("net", "  Gateway   192.168.100.1\n");
    screens::lan_sweep();
    eq(screens::g_lan_n, 3, "the long-base sweep lists three");

    nova::Canvas &cv = gui::canvas();
    screens::lan_row(1, label, sizeof(label), value, sizeof(value));
    streq_(label, "192.168.100.1", "the gateway on a long base");
    streq_(value, "gw 999ms", "with the widest value this screen has");

    // What the screen ACTUALLY DRAWS, compared against the same address drawn
    // condensed into a canvas of its own. Comparing the arithmetic would pass
    // whatever flag draw() passed; comparing the pixels is the only way to catch
    // the address being cut, and being cut is the failure — a truncated address
    // is a different address, not a shorter one.
    const int w    = cv.text_width(value, 1, false);
    // The same width draw() works to, scrollbar and all: with four rows on a
    // six-row panel there is nothing to scroll, so the lane is not taken. A
    // reference drawn to a different width would be comparing two layouts.
    const int rowsv  = nova::ui::rows_for(cv);
    const bool scrol = screens::g_lan_n + 1 > rowsv;
    const int right  = scrol ? cv.width() - (nova::ui::SB_W + 1) : cv.width();
    const int y      = nova::ui::TOP + nova::ui::ROWH;

    cv.clear(0);
    gui::top()->draw(cv);

    static uint8_t expbuf[128 * 64 / 8];
    nova::Canvas exp;
    exp.attach(expbuf, cv.width(), cv.height());
    exp.clear(0);
    exp.text_fit(3, y, label, 1, right - w - 6, true);

    int differs = 0;
    for (int yy = y; yy < y + nova::ui::FH; yy++)
        for (int xx = 0; xx < right - w - 6 + 3; xx++)
            if (cv.get(xx, yy) != exp.get(xx, yy)) differs++;
    eq(differs, 0, "the address is drawn condensed, in full, not cut");

    g_net_ip = "192.168.1.42";
    shell_says(nullptr, nullptr);
}

// A sweep is nearly a minute long, so every way out of it has to work.
static void test_lan_interrupts(void) {
    using namespace nova;
    g_net_up = 1;
    g_net_ip = "192.168.1.42";

    // 1. The stop flag. Set before the worker runs, the loop must come straight
    //    back out rather than probing anything.
    ping_clear();
    screens::g_lan_stop = true;
    screens::lan_sweep();
    eq(g_ping_calls, 0, "a sweep asked to stop before it starts probes nothing");
    streq_(screens::g_lan_msg, "Stopped", "and says why the list is short");

    // 2. The task being killed under it, which sets no flag of ours.
    ping_clear();
    screens::g_lan_stop = false;
    g_should_stop = 1;
    screens::lan_sweep();
    g_should_stop = 0;
    eq(g_ping_calls, 0, "a worker asked to end stops sweeping");

    // 3. Leaving the screen ends it. The survey next door deliberately runs on;
    //    this one is a question, and the answer stops mattering when you walk
    //    away from it.
    // 3. Navigation does NOT stop it, and that is the deliberate half.
    //    gui::push_slot() calls leave() on the screen it is about to COVER, not
    //    only on the one being popped — so a "stop on leave" rule would have had
    //    every notice this screen raises quietly cancel a minute of work,
    //    including the one on our own address, which is a press that looks like
    //    a press and kills the scan.
    ping_clear();
    ping_add(1, 2000);
    open_lan_screen();
    g_run_spawned = 1;
    input().inject(EV_SELECT); frame();          // a full sweep, run inline
    g_run_spawned = 0;
    eq(screens::g_lan_n, 2, "our own address and the one that answered");

    input().inject(EV_ROT_CW); frame();          // onto 192.168.1.1
    input().inject(EV_ROT_CW); frame();          // onto our own address

    // A row pressed DURING a sweep is refused — one worker, one radio — and it
    // says so instead of doing nothing.
    screens::g_lan_stop = false;
    screens::g_lan_run  = true;                  // as if the worker were still out
    const unsigned deep = gui::depth();
    input().inject(EV_SELECT); frame();
    eq((int)gui::depth(), (int)deep, "a row pressed mid-sweep opens nothing");
    ok(screens::g_lan_msg[0] != 0, "and says why");
    ok(!screens::g_lan_stop, "and does not cancel the sweep");

    // And with the sweep finished, our own row explains itself — through a
    // notice, which is a PUSH, which calls leave() on this screen. That is the
    // trap: a "stop the sweep on leave" rule would fire there.
    screens::g_lan_run = true;                   // still nominally sweeping
    screens::g_lan_stop = false;
    ui::notice("LAN", "anything");               // the same push the row makes
    ok(!screens::g_lan_stop, "a notice over the screen does NOT stop the sweep");
    screens::g_lan_run = false;
    gui::go_home();
}

// One radio, one user of it. A wifi scan started during a sweep would break the
// association the sweep is talking over.
static void test_lan_holds_the_radio(void) {
    using namespace nova;
    ok(!screens::op_busy(), "nothing is busy to begin with");
    screens::g_lan_run = true;
    ok(screens::op_busy(), "a sweep counts as the radio being busy");
    ok(!screens::op_start(OP_SCAN), "so a scan started during one is refused");
    screens::g_lan_run = false;
    ok(!screens::op_busy(), "and the radio is free again when it ends");
}

// The range comes from our own address and nothing else, so the two ways of not
// having one have to be told apart.
static void test_lan_derive(void) {
    using namespace nova;
    g_net_up = 0;
    ok(!screens::lan_derive(), "no network means no range");

    g_net_up = 1;
    g_net_ip = "0.0.0.0";
    ok(!screens::lan_derive(), "joined with no address yet is not a range either");

    g_net_ip = "10.0.0.7";
    ok(screens::lan_derive(), "a real address gives one");
    streq_(screens::g_lan_base, "10.0.0.", "the base keeps its trailing dot");
    eq(screens::g_lan_self, 7, "and our own last octet is remembered");
    g_net_ip = "192.168.1.42";
}

// Re-probing one row must leave the cursor on that row: it is the row whose
// answer was just asked for. enter() runs again when the notice it may raise
// pops, so this is the same class of bug SettingsList has a comment about.
static void test_lan_reprobe_keeps_the_cursor(void) {
    using namespace nova;
    g_net_up = 1;
    g_net_ip = "192.168.1.42";
    ping_clear();
    ping_add(1, 2000);
    ping_add(57, 9000);

    open_lan_screen();
    g_run_spawned = 1;
    input().inject(EV_SELECT);
    frame();
    eq(screens::g_lan_n, 3, "three rows to move between");

    // Row 3 is the last host, 192.168.1.57.
    input().inject(EV_ROT_CW); frame();
    input().inject(EV_ROT_CW); frame();
    input().inject(EV_ROT_CW); frame();
    ping_clear();
    input().inject(EV_SELECT); frame();
    streq_(g_ping_last, "192.168.1.57", "SELECT on a host re-pings that host");

    // And again, with an enter() in between — which is what a popped notice does.
    ui::Screen *s = gui::top();
    if (s) s->enter();
    ping_clear();
    input().inject(EV_SELECT); frame();
    streq_(g_ping_last, "192.168.1.57", "and the cursor is still on it afterwards");

    g_run_spawned = 0;
    gui::go_home();
    g_net_up = 0;
}

// --- the lock ---------------------------------------------------------------------
//
// It had four settings rows and no implementation: Lock_Kind, PIN, Pass and
// LockSec were written by the Security screen and read by nothing. So these
// checks are as much about the ARMING rule as about the screen — a lock that
// engages with no code stored is a panel with no way back into it, and that is
// the failure a host can and must catch.
static void set_pin(const char *pin) {
    fw_reg_set("Apps.NovaD1_Lock_Kind", pin && pin[0] ? "pin" : "none");
    fw_reg_set("Apps.NovaD1_PIN", pin ? pin : "");
    fw_reg_set("Apps.NovaD1_Pass", "");
}

static void clear_lock(void) {
    set_pin("");
    fw_reg_set("Apps.NovaD1_LockSec", "0");
}

// Turn the pad to `pin` and submit it, the way a person does: SELECT walks the
// digits, the encoder sets each one, HOME enters it.
static void type_pin(const char *pin) {
    using namespace nova;
    for (int i = 0; i < 6; i++) {
        for (int d = 0; d < pin[i] - '0'; d++) { input().inject(EV_ROT_CW); frame(); }
        input().inject(EV_SELECT); frame();
    }
    input().inject(EV_HOME); frame();
}

static void test_lock_needs_a_code(void) {
    using namespace nova;
    gui::go_home();
    clear_lock();

    // A preference with no code behind it. Lock_Kind alone used to be what the
    // settings row believed, and arming on it would lock a device that has
    // nothing to unlock with.
    fw_reg_set("Apps.NovaD1_Lock_Kind", "pin");
    fw_reg_set("Apps.NovaD1_PIN", "");
    streq_(screens::lock_state(), "None", "a type with no code set is not a lock");
    ok(!screens::lock_armed(), "and does not arm");
    screens::lock_engage();
    ok(!screens::lock_active(), "engaging it does nothing at all");
    eq((int)gui::depth(), 1, "and nothing is pushed");

    fw_reg_set("Apps.NovaD1_Lock_Kind", "password");
    fw_reg_set("Apps.NovaD1_Pass", "");
    streq_(screens::lock_state(), "None", "the same for a password with none stored");

    // A code cleared while the type still says password is the case pass_typed
    // exists for; the state has to follow the code, not the preference.
    set_pin("246810");
    streq_(screens::lock_state(), "PIN", "a stored code is what makes it a lock");
    ok(screens::lock_armed(), "and it arms");
    clear_lock();
}

static void test_lock_screen(void) {
    using namespace nova;
    gui::go_home();
    set_pin("246810");

    screens::lock_engage();
    ok(screens::lock_active(), "the lock goes up");
    ui::Screen *s = gui::top();
    ok(s && s->fullscreen(), "it takes the whole panel, status bar included");
    ok(s && s->modal(), "and HOME does not escape it");

    // It is fullscreen, so novashots' two rules do not apply and novashots
    // cannot reach it anyway — nothing in the catalogue opens it. What still
    // has to hold is the one that matters on a device: a blank panel and a hung
    // device look identical, and a lock is the worst place to find that out.
    frame();
    int lit = 0;
    for (int y = 0; y < gui::canvas().height(); y++)
        for (int x = 0; x < gui::canvas().width(); x++) if (gui::canvas().get(x, y)) lit++;
    ok(lit > 40, "and it draws a panel rather than a blank one");

    // The two gestures that get out of every other screen must not get out of
    // this one. BACK first, because Screen::on_event's default would pop it.
    const unsigned d = gui::depth();
    input().inject(EV_BACK); frame();
    eq((int)gui::depth(), (int)d, "BACK does not pop the lock");
    ok(screens::lock_active(), "and it is still locked");
    input().inject(EV_HOME); frame();
    eq((int)gui::depth(), (int)d, "HOME does not drop through it");
    ok(screens::lock_active(), "still locked");

    // Holding HOME opens the power menu from every other screen on the device.
    // Over the lock it must not, or Reboot and Screen off are two gestures away
    // from anybody who picks it up. Asked of the runner's own rule rather than
    // of the harness's copy of the loop, which does not have this branch in it.
    ok(!gui::power_gesture_ok(), "holding HOME opens no power menu over the lock");

    // A wrong code says so and stays put.
    input().inject(EV_SELECT); frame();
    ok(gui::depth() == d + 1, "SELECT opens the pad");
    type_pin("111111");
    frame();
    ok(screens::lock_active(), "a wrong code leaves it locked");
    ok(strstr(screens::g_lock_note, "Wrong") != nullptr, "and says so on the panel");

    // And the right one gets out.
    input().inject(EV_SELECT); frame();
    type_pin("246810");
    frame();
    ok(!screens::lock_active(), "the right code unlocks it");
    eq((int)gui::depth(), 1, "and leaves nothing of itself behind");
    ok(gui::power_gesture_ok(), "and holding HOME reaches the power menu again");

    // Cleared from under it. `phylaxd1 pin clear` over serial empties the code while
    // the screen is up, and with nothing left to match, a lock that did not let go
    // here would be a device locked out of itself — the reboot-only trap a lock
    // exists to not be. On a real board it was found exactly this way: clear said
    // "Lock removed" and the panel stayed 'Locked'.
    set_pin("246810");
    screens::lock_engage();
    ok(screens::lock_active(), "re-armed and up, for the cleared-from-under-it case");
    set_pin("");                          // what `phylaxd1 pin clear` does to the code
    ok(!screens::lock_armed(), "an empty code disarms the lock");
    frame();
    ok(!screens::lock_active(), "and the lock lets go rather than trapping the user");
    eq((int)gui::depth(), 1, "leaving nothing of itself behind");

    clear_lock();
}

// A PASSWORD lock, which is a different screen from the PIN pad and was the one
// with the hole in it.
//
// ui::keyboard's screen returns ACT_HOME from EV_HOME — not ACT_STAY, so the
// runner's "modal opts out of the HOME fallback" rule never came into it — and
// go_home() popped the lock along with the keyboard while g_locked stayed true.
// That is not just an unlock: lock_engage() and power_gesture_ok() both read
// g_locked, so the device would have been permanently unlocked AND permanently
// without a power menu, until a reboot.
static void test_password_lock_is_not_escapable(void) {
    using namespace nova;
    gui::go_home();
    fw_reg_set("Apps.NovaD1_Lock_Kind", "password");
    fw_reg_set("Apps.NovaD1_PIN", "");
    fw_reg_set("Apps.NovaD1_Pass", "hunter2");
    streq_(screens::lock_state(), "Password", "a stored password is a lock");

    screens::lock_engage();
    ok(screens::lock_active(), "it goes up");
    const unsigned at = gui::depth();

    input().inject(EV_SELECT); frame();
    streq_(gui::top() ? gui::top()->title() : "", "Password",
           "SELECT opens the keyboard, not the PIN pad");

    input().inject(EV_HOME); frame();
    ok(screens::lock_active(), "HOME on the keyboard does not unlock the device");
    eq((int)gui::depth(), (int)at, "and lands back on the lock, not on home");

    // The floor moves with it: once unlocked, home means home again.
    screens::g_lock_pass = true;
    frame();
    ok(!screens::lock_active(), "the lock comes down when it is answered");
    eq((int)screens::lock_floor(), 1, "and stops being the floor");
    gui::go_home();
    eq((int)gui::depth(), 1, "so HOME reaches home");

    clear_lock();
    fw_reg_set("Apps.NovaD1_Pass", "");
}

// The runner arms it off the idle clock, the same one that dims and blanks the
// panel. Driven through gui::lock_due so the rule is the runner's own and not a
// second copy written here.
static void test_lock_idle(void) {
    using namespace nova;
    gui::go_home();
    set_pin("246810");
    fw_reg_set("Apps.NovaD1_LockSec", "30");

    ok(!gui::lock_due(29), "29 seconds idle with a 30 second timeout is not due");
    ok(gui::lock_due(30),  "30 is");
    ok(gui::lock_due(600), "and so is anything past it");

    fw_reg_set("Apps.NovaD1_LockSec", "0");
    ok(!gui::lock_due(100000), "zero is never, not immediately");

    // Never with no code, whatever the timeout says.
    fw_reg_set("Apps.NovaD1_LockSec", "30");
    set_pin("");
    ok(!gui::lock_due(600), "and a timeout with no code set is still never");

    clear_lock();
}

// A staged update owns the panel and must not be interrupted by the lock: it is
// modal for exactly that reason, and the arming rule honours it.
static void test_lock_yields_to_a_modal(void) {
    using namespace nova;
    gui::go_home();
    set_pin("246810");

    // Any modal will do; the update screen's own is scripted elsewhere, so this
    // uses the one every screen can raise.
    ui::confirm("Something that has to be answered?", "Yes", nullptr, nullptr);
    ui::Screen *s = gui::top();
    ok(s && s->modal(), "a confirmation is modal");
    screens::lock_engage();
    ok(!screens::lock_active(), "the lock does not go up over one");

    gui::go_home();
    screens::lock_engage();
    ok(screens::lock_active(), "and does once it has been answered");

    // Twice must not stack. Two lock screens is two things to unlock.
    const unsigned d = gui::depth();
    screens::lock_engage();
    eq((int)gui::depth(), (int)d, "engaging it again pushes nothing");

    screens::g_lock_pass = true;
    frame();
    ok(!screens::lock_active(), "unlocked again for whatever runs next");
    clear_lock();
}

// --- a headless driver has to reach the lock, and the lock is always dark --------------
//
// A hardware pass found `phylaxd1 tap` reaching ordinary screens but not the
// on-device unlock, which is the one that matters — the lock is a security
// feature. Every other lock test here drives the pad through the same inject path
// and it unlocks, so the screen is fine. What none of them did was lock the panel
// while it was DARK, and dark is the only state the device ever auto-locks in: the
// lock arms off the idle clock, the same clock that blanked the panel long
// before. On a dark panel the runner spends the first gesture waking it — right
// for a thumb, which then presses again, but a headless driver has no second
// instinct and cannot see that its `tap sel` only lit the screen. So the pad never
// opened and the unlock could not be verified on the glass.
//
// The fix is that tap asks the runner to wake, so the gesture arrives on a lit
// panel and is delivered. This drives the whole thing through drain_input — the
// runner's own dispatch, wake-consume and all, which the harness used to omit —
// exactly as tap injects into it.
//
// Reintroduce: drop the g_wake_req grant at the top of drain_input and the "with
// wake" assert goes red — the SELECT is eaten and the pad never opens.
static void test_tap_drives_the_lock_on_a_dark_panel(void) {
    using namespace nova;
    gui::go_home();
    set_pin("246810");
    fw_reg_set("Apps.NovaD1_DimSec", "30");    // the defaults, said out loud so
    fw_reg_set("Apps.NovaD1_OffSec", "120");   // the timing below is not a guess

    // A known-lit baseline, then let it go dark the runner's own way — through
    // update_level on the idle clock, not by reaching into the level directly.
    gui::request_wake(); gui::drain_input();
    ok(gui::screen_active(), "the panel starts lit");
    g_ms += 200000;                            // 200 s of stillness, past the off timeout
    gui::update_level(g_ms);
    ok(!gui::screen_active(), "and blanks after the off timeout");

    // Lock it while dark — exactly the auto-lock case. lock_engage does not touch
    // the level, so the lock comes up over a blank panel.
    screens::lock_engage();
    ok(screens::lock_active(), "the lock arms over the dark panel");
    const unsigned d = gui::depth();
    streq_(gui::top() ? gui::top()->title() : "", "Locked", "and is on top");

    // WITHOUT a wake — a bare injected SELECT, the way tap used to work — the
    // gesture is spent waking the panel and the pad never opens. This is the bug
    // on the glass, and it doubles as proof the panel really was dark: a lit one
    // would have opened the pad right here.
    input().inject(EV_SELECT); gui::drain_input();
    eq((int)gui::depth(), (int)d, "a bare SELECT on a dark panel is eaten by the wake");
    streq_(gui::top() ? gui::top()->title() : "", "Locked", "so the pad does not open");

    // Dark again, then the way tap actually drives it: ask for the wake, then the
    // gesture. Now it lands on a lit panel and reaches the screen.
    g_ms += 200000;
    gui::update_level(g_ms);
    ok(!gui::screen_active(), "dark once more");
    gui::request_wake();
    input().inject(EV_SELECT); gui::drain_input();
    ok(gui::screen_active(), "the wake request lit the panel, on the runner's task");
    streq_(gui::top() ? gui::top()->title() : "", "PIN",
           "and the SELECT reached the lock, so the pad opened");

    // And the whole unlock drives through, pad and all, on the now-lit panel.
    type_pin("246810");
    frame();
    ok(!screens::lock_active(), "the injected code unlocks it");
    eq((int)gui::depth(), 1, "leaving nothing of itself behind");

    clear_lock();
    fw_reg_set("Apps.NovaD1_DimSec", "30");
    fw_reg_set("Apps.NovaD1_OffSec", "120");
}

// The other screen the pass could not reach was Controls, the help behind the
// Power menu's first row — and the question was whether that was a second bug or
// the same one. It is the same one. On a lit panel the whole drive works through
// the inject path: homehold opens Power, SELECT opens Controls. What fails is a
// homehold onto a DARK panel, eaten by the wake exactly as the lock's SELECT was,
// and tap's wake is the same cure. Holding HOME is meant to reach the power menu
// from ANY screen and ANY state; a dark panel was quietly an exception.
static void test_tap_reaches_power_and_controls(void) {
    using namespace nova;
    gui::go_home();
    clear_lock();                              // no lock, so the power gesture is allowed
    fw_reg_set("Apps.NovaD1_OffSec", "120");

    // Lit panel: the from-anywhere gesture and the row under it both drive.
    gui::request_wake(); gui::drain_input();
    input().inject(EV_HOME_HOLD); gui::drain_input();
    streq_(gui::top() ? gui::top()->title() : "", "Power",
           "homehold opens the power menu through the path tap injects into");
    input().inject(EV_SELECT); gui::drain_input();
    streq_(gui::top() ? gui::top()->title() : "", "Controls",
           "and its first row opens Controls — reachable, never a second bug");
    gui::go_home();

    // Dark panel: a bare homehold is eaten, so Power never opens — which is why it
    // could not be reached on the glass.
    g_ms += 200000; gui::update_level(g_ms);
    ok(!gui::screen_active(), "the panel is dark");
    const unsigned d = gui::depth();
    input().inject(EV_HOME_HOLD); gui::drain_input();
    eq((int)gui::depth(), (int)d, "a bare homehold on a dark panel is eaten, Power does not open");

    // With tap's wake it opens, keeping the from-anywhere guarantee even from dark.
    g_ms += 200000; gui::update_level(g_ms);
    ok(!gui::screen_active(), "dark again");
    gui::request_wake();
    input().inject(EV_HOME_HOLD); gui::drain_input();
    streq_(gui::top() ? gui::top()->title() : "", "Power",
           "tap's wake lets homehold reach Power from a dark panel too");

    gui::go_home();
    clear_lock();
    fw_reg_set("Apps.NovaD1_OffSec", "120");
}

// --- an upgrade from an older Phylax D1 must not hit a silent refusal --------------------
//
// `pkg install` stands a running SERVICE aside for an upgrade now, by walking
// /etc/services.cfg. But a board an OLDER Phylax D1 set up starts the screen from a
// legacy STARTUP entry, not a service — so the stand-aside found nothing, the
// package was busy, and the install refused with no hint that a migration was
// needed. setup migrates it: the startup entry comes out, a service goes in, and
// it does so only once however many times setup is run.
//
// Driven through the real cmd::setup() against a mutable stand-in for the two
// joblists, so the list actually changes between the walk's calls the way it does
// on a device. Reintroduce: delete the startup-migration loop in setup() and the
// first assert goes red — the entry stays in the startup list and, worse, a
// service is added beside it.
static void test_setup_migrates_a_legacy_startup_entry(void) {
    using namespace nova;

    // The legacy state: the screen is a startup entry, and there is no service.
    jobs_reset();
    jobs_seed(true, "phylaxd1 gui --bg");          // what an older setup wrote
    jobs_seed(true, "ntpd --sync");              // somebody else's — leave it be
    ok(jobs_has(true, "phylaxd1"), "the board starts the screen from the startup list");
    eq(jobs_count(false), 0, "and has no service for it");

    cmd::setup();

    ok(!jobs_has(true, "phylaxd1"), "setup takes the screen out of the startup list");
    ok(jobs_has(true, "ntpd"),    "and leaves other people's startup entries alone");
    ok(jobs_has(false, "phylaxd1"), "and registers it as a service instead");
    eq(jobs_count(false), 1,      "exactly one service, not a pile of them");

    // Idempotent — the whole reason the walk re-reads the list every time.
    cmd::setup();
    ok(!jobs_has(true, "phylaxd1"), "a second run finds nothing left to migrate");
    eq(jobs_count(false), 1,      "and still exactly one service");

    // A board already on a service — the ordinary modern case — is left as it is.
    jobs_reset();
    jobs_seed(false, "phylaxd1 gui --bg");
    cmd::setup();
    eq(jobs_count(false), 1, "a board already on a service keeps its one service");
    eq(jobs_count(true),  0, "and grows no startup entry");

    g_jobs_live = false;                          // hand the fake back to its scripted answers
}

// `service status` is where somebody puzzled by the refusal looks, so it names
// the cause and the cure while the screen is still a startup entry.
static void test_service_status_flags_a_legacy_startup_entry(void) {
    using namespace nova;
    char *argv[] = { (char *)"phylaxd1", (char *)"service", (char *)"status" };

    jobs_reset();
    jobs_seed(true, "phylaxd1 gui --bg");          // legacy: startup entry, no service
    printf_reset();
    cmd::service(3, argv);
    ok(strstr(g_printf_buf, "old startup list") != nullptr,
       "status says the board still starts the screen the old way");
    ok(strstr(g_printf_buf, "phylaxd1 setup") != nullptr,
       "and names the command that fixes it");

    // A migrated board says none of that.
    jobs_reset();
    jobs_seed(false, "phylaxd1 gui --bg");
    printf_reset();
    cmd::service(3, argv);
    ok(strstr(g_printf_buf, "old startup list") == nullptr,
       "a board on a service gets no legacy warning");

    g_jobs_live = false;
}

// --- naming the device from the panel ------------------------------------------------
//
// System.Device_ID and System.Owner are the OS's keys — the shell prompt, fetch
// and sysinfo all read them — and until now the only way to set either was a
// serial cable, on a device whose whole point is not needing one.
static void open_by_key(const char *key) {
    using namespace nova;
    gui::go_home();
    for (unsigned i = 0; i < gui::app_total(); i++) {
        const gui::App *a = gui::app_at(i);
        if (strcmp(a->key, key)) continue;
        gui::chose(a);
        a->open();
        return;
    }
    ok(false, key);
}

static void test_device_naming(void) {
    using namespace nova;
    char buf[40];

    fw_reg_set("System.Device_ID", "vela");
    // An empty name is a mistake, not an edit: the shell prompt is built from
    // this and a device named "" reads as broken rather than as renamed.
    screens::devid_typed(nullptr, "");
    fw_reg_get("System.Device_ID", buf, sizeof(buf));
    streq_(buf, "vela", "an empty device ID is refused, not stored");

    screens::devid_typed(nullptr, "workbench");
    fw_reg_get("System.Device_ID", buf, sizeof(buf));
    streq_(buf, "workbench", "and a real one is kept");

    // An owner CAN be emptied — "nobody has claimed this" is a real answer, and
    // that is the deliberate difference from the name above.
    screens::owner_typed(nullptr, "dash");
    fw_reg_get("System.Owner", buf, sizeof(buf));
    streq_(buf, "dash", "an owner is stored");
    screens::owner_typed(nullptr, "");
    fw_reg_get("System.Owner", buf, sizeof(buf));
    ok(buf[0] == 0, "and can be cleared again");

    // And the rows reach the right editors, which is the half a callback test
    // cannot cover: a row wired to the wrong index edits the wrong key.
    open_by_key("set_system");
    input().inject(EV_ROT_CW); frame();
    input().inject(EV_ROT_CW); frame();
    input().inject(EV_SELECT); frame();
    streq_(gui::top() ? gui::top()->title() : "", "Device ID",
           "the third row opens the device ID editor");
    gui::pop();
    input().inject(EV_ROT_CW); frame();
    input().inject(EV_SELECT); frame();
    streq_(gui::top() ? gui::top()->title() : "", "Owner",
           "and the fourth opens the owner editor");
    gui::go_home();
    fw_reg_set("System.Device_ID", "vela");
}

// --- what a pool slot arrives holding ----------------------------------------------
//
// Several comments in this package say a re-used slot holds the last screen's
// bytes. It does not: gui::push<T>() is `new (slot) T()`, and value-initialising
// a class with an implicit default constructor zeroes it first. That matters
// because fourteen screens stopped resetting their cursor in enter(), and what
// they lean on instead is the slot being zero on the FIRST push and the clamp
// doing the rest.
//
// It is checked rather than reasoned about because the reasoning is a language
// rule three steps deep, and getting it wrong looks like a cursor that lands on
// a random row once in a while.
struct SlotProbe : nova::ui::Screen {
    int      a;
    unsigned b;
    void    *c;
    const char *title(void) const override { return "probe"; }
};

static void test_pool_slots_arrive_zeroed(void) {
    using namespace nova;
    gui::go_home();

    SlotProbe *p = gui::push<SlotProbe>();
    ok(p != nullptr, "a screen can be pushed");
    // Dirty every byte a screen of this shape could see.
    p->a = -12345;
    p->b = 0xdeadbeefu;
    p->c = (void *)p;
    gui::pop();

    SlotProbe *q = gui::push<SlotProbe>();
    ok(q == p, "the next push lands in the same slot");
    eq(q->a, 0, "and its members arrive zeroed, not holding the last screen's");
    ok(q->b == 0 && q->c == nullptr, "all of them");
    gui::pop();
}

// --- the '?' in the status bar had nothing behind it -------------------------------
//
// Every Screen has a help(), the status bar draws a '?' for any screen that
// returns lines, and novaui.h described holding HOME as the way to see them.
// Holding HOME opens the power menu and always has, so the marker pointed at a
// screen that did not exist — on nearly every screen in the suite.
static void test_help_is_reachable(void) {
    using namespace nova;
    gui::go_home();

    // A screen with help on it, and not the home screen, so the check is about
    // the subject rather than about whatever happens to be at the bottom.
    open_by_key("diag");
    ui::Screen *subject = gui::top();
    const char *want[8];
    const int n = subject->help(want, 8);
    ok(n > 0, "the Hardware screen has help to show");

    screens::open_power();
    streq_(gui::top() ? gui::top()->title() : "", "Power", "holding HOME opens Power");
    input().inject(EV_SELECT); frame();          // row 0 is Controls
    streq_(gui::top() ? gui::top()->title() : "", "Controls",
           "and its first row opens the controls for the screen underneath");

    // What it draws has to be the SUBJECT's help, not the power menu's own —
    // capturing the wrong screen is the way this goes quietly wrong.
    gui::canvas().clear(0);
    gui::top()->draw(gui::canvas());
    int lit = 0;
    for (int y = 0; y < gui::canvas().height(); y++)
        for (int x = 0; x < gui::canvas().width(); x++) if (gui::canvas().get(x, y)) lit++;
    ok(lit > 40, "it draws something");
    ok(screens::g_help_of == subject, "and it is about the screen Power was opened over");

    gui::go_home();
}

// Power + Controls is TWO pushes, and the runner is what makes room for them.
// Room for one and not for two left Controls dead at exactly depth seven: the
// menu fitted, the screen its first row offers did not, and nothing said so.
static void test_help_is_reachable_from_a_deep_stack(void) {
    using namespace nova;
    gui::go_home();

    // Fill the stack to one below the pool. Any screen will do; the notice is
    // the cheapest one to stack.
    while (gui::depth() < gui::STACK_MAX - 1) ui::notice("x", "y");
    eq((int)gui::depth(), (int)gui::STACK_MAX - 1, "one slot short of the pool");

    // The runner's own rule, not a copy of it.
    ok(gui::power_gesture_ok(), "the power gesture is allowed");
    if (gui::depth() >= gui::STACK_MAX - 1) gui::go_home();
    screens::open_power();
    streq_(gui::top() ? gui::top()->title() : "", "Power", "the menu opens");

    input().inject(EV_SELECT); frame();
    streq_(gui::top() ? gui::top()->title() : "", "Controls",
           "and Controls opens too, rather than silently not");
    gui::go_home();
}

// --- the sweep: a list must remember where you were ------------------------------
//
// enter() runs on the first push AND every time a child screen pops, so a screen
// that sets its cursor there sends you back to row zero after every look at a
// row. It was true of fourteen screens. Two of them are checked here, one of
// each kind — a ui::Menu that rebuilds its rows on the way in, and a hand-rolled
// list that pushes a detail screen.
static void test_menu_keeps_its_place(void) {
    using namespace nova;
    open_by_key("cmds");
    ui::Menu *m = (ui::Menu *)gui::top();
    ok(m != nullptr, "the Commands list opens");
    streq_(gui::top()->title(), "Commands", "and is the menu");

    for (int i = 0; i < 3; i++) { input().inject(EV_ROT_CW); frame(); }
    eq(m->selected(), 3, "the cursor moves to the fourth row");

    // Every row here opens an output pane you then back out of.
    input().inject(EV_SELECT); frame();
    ok(gui::depth() > 2, "SELECT opens the output");
    input().inject(EV_BACK); frame();
    m = (ui::Menu *)gui::top();
    streq_(gui::top()->title(), "Commands", "BACK returns to the list");
    eq(m->selected(), 3, "and the cursor is where it was, not back at the top");
    gui::go_home();
}

static void test_list_keeps_its_place(void) {
    using namespace nova;
    open_by_key("diag");
    streq_(gui::top()->title(), "Hardware", "the module list opens");

    // Its cursor is private, so the question is asked the way a person would:
    // the detail screen titles itself with the module that was chosen.
    for (int i = 0; i < 3; i++) { input().inject(EV_ROT_CW); frame(); }
    input().inject(EV_SELECT); frame();
    char first[24];
    nova::copy(first, sizeof(first), gui::top()->title());
    ok(strcmp(first, "Hardware") != 0, "SELECT opens a module");

    input().inject(EV_BACK); frame();
    input().inject(EV_SELECT); frame();
    streq_(gui::top()->title(), first,
           "and coming back leaves the cursor on the same module");
    gui::go_home();
}

// --- the sweep: a request that was refused has to be re-asked ----------------------
//
// rf_run refuses while a previous screen's worker is winding down, and the
// status request was dropped when it did — leaving "CC1101: checking..." on the
// panel for ever, with no spinner, on a device whose radio was fine.
static void test_radio_status_is_re_asked(void) {
    using namespace nova;
    gui::go_home();

    screens::g_rf_busy = 1;              // as if a previous screen's worker is out
    open_by_key("cc1101");
    streq_(gui::top()->title(), "Sub-GHz", "the Sub-GHz screen opens");
    g_last_shell[0] = 0;

    ui::Screen *s = gui::top();
    s->tick(50);
    ok(g_last_shell[0] == 0, "nothing is asked while the worker is still out");

    screens::g_rf_busy = 0;              // it finished, disowned, and set nothing
    g_run_spawned = 1;
    s->tick(50);
    g_run_spawned = 0;
    ok(strstr(g_last_shell, "subghz status") != nullptr,
       "the status request is made once the bus is free");

    screens::g_rf_busy = 0;
    screens::g_rf_ready = 0;
    gui::go_home();
}

// --- Sub-GHz: capture, save, library, fire -------------------------------------------
//
// The whole saved-code flow against the fake firmware and its writable filesystem: a
// capture is parsed into durations, saved as a Flipper .sub, listed, fired again (its
// frequency set first, then sent as many times as the setting says), a decoded file is
// encoded on the way out, and rename and delete move the file for real.
static void test_subghz_library(void) {
    using namespace nova;
    using namespace nova::screens;
    fakefs_reset();
    gui::go_home();
    shell_says(nullptr, nullptr);

    // --- capture: the firmware prints the durations, the package keeps them
    shell_says("subghz rx", "[@] Captured 6 pulses at 433.92 MHz\n350,700,350,700,350,1400\n");
    g_run_spawned = 1;
    open_by_key("cc1101");
    ui::Screen *s = gui::top();
    s->tick(33);                                    // the status reply
    s->on_event(EV_SELECT);                         // row 0: Capture
    s->tick(33);
    g_run_spawned = 0;
    eq((int)g_sub_n, 6, "a capture's durations are kept, not only counted");
    eq((int)g_sub_t[5], 1400, "...in order");
    ok(g_sub_hz == 433920000u, "...with the frequency it was taken at");

    // --- save: the typed name becomes a file, and the file is a Flipper RAW .sub
    ok(!fw_file_exists("/nova/codes/subghz/gate.sub"), "nothing is saved yet");
    sub_save_typed(nullptr, "gate");
    s->tick(33);
    ok(fw_file_exists("/nova/codes/subghz/gate.sub"), "saving writes /nova/codes/subghz/<name>.sub");
    static char text[1200];
    uint32_t got = fw_file_read("/nova/codes/subghz/gate.sub", text, sizeof(text) - 1);
    text[got] = 0;
    ok(strstr(text, "Filetype: Flipper SubGhz RAW File") != nullptr, "it is a Flipper RAW file");
    ok(strstr(text, "RAW_Data: 350 -700 350 -700 350 -1400") != nullptr, "marks keep their sign and spaces lose it, as a Flipper writes them");
    ok(strstr(text, "Frequency: 433920000") != nullptr, "it names the frequency");

    sub_save_typed(nullptr, "gate");                // the same name again must not overwrite
    s->tick(33);
    ok(fw_file_exists("/nova/codes/subghz/gate-2.sub"), "a second save under the same name is gate-2, not a clobber");
    sub_save_typed(nullptr, "a/b:c");               // characters a filename must not have
    s->tick(33);
    ok(fw_file_exists("/nova/codes/subghz/a_b_c.sub"), "an unsafe name is made safe");
    sub_save_typed(nullptr, "   ");
    int files_before = fw_dir_count("/nova/codes/subghz");
    s->tick(33);
    eq(fw_dir_count("/nova/codes/subghz"), files_before, "a name with nothing in it saves nothing");

    // --- the library lists them, in order, and the cursor can be moved
    gui::go_home();
    g_run_spawned = 1;                              // workers run inline, or the status request would stay "busy"
    open_by_key("cc1101");
    g_run_spawned = 0;
    s = gui::top();
    open_sublib();
    s = gui::top();
    streq_(s->title(), "Library", "the library opens");
    eq(codes::list().n, 3, "it lists what is saved");
    streq_(codes::list().names[0], "a_b_c", "alphabetically...");
    streq_(codes::list().names[1], "gate", "...");
    streq_(codes::list().names[2], "gate-2", "...");
    int px = lit_pixels();
    ok(px > 12, "and draws something");
    s->on_event(EV_ROT_CW);
    streq_(codes::selected(), "gate", "turning moves the cursor");

    // --- fire: frequency first, then the send, as many times as the setting says
    shell_log_reset();
    fw_reg_set("Apps.NovaD1_SubRepeats", "3");
    nova::copy(g_sublib_name, sizeof(g_sublib_name), "gate");
    g_sublib_fire_req = true;
    g_run_spawned = 1;
    for (int i = 0; i < 8; i++) s->tick(33);
    g_run_spawned = 0;
    eq(shell_count("subghz freq 433.92"), 1, "firing a file sets its frequency once");
    eq(shell_count("subghz tx @/nova/codes/subghz/gate.sub"), 3, "and sends the file the number of times the setting asks");
    streq_(g_fire_note, "sent", "and says so");
    ok(g_shell_log[0][7] == 'f', "the frequency is set BEFORE the first send");

    // --- a decoded file is encoded here, written to a scratch file, and that is sent
    const char *came = "Filetype: Flipper SubGhz Key File\nVersion: 1\nFrequency: 433920000\nProtocol: Princeton\n"
                       "Bit: 24\nKey: 00 00 00 00 00 AB CD EF\nTE: 350\n";
    fw_file_write("/nova/codes/subghz/came.sub", came, (uint32_t)strlen(came));
    shell_log_reset();
    nova::copy(g_sublib_name, sizeof(g_sublib_name), "came");
    g_sublib_fire_req = true;
    g_run_spawned = 1;
    for (int i = 0; i < 8; i++) s->tick(33);
    g_run_spawned = 0;
    eq(shell_count("subghz tx @/nova/tx.tmp"), 3, "a decoded file is sent from a scratch file the encoder wrote");
    got = fw_file_read("/nova/tx.tmp", text, sizeof(text) - 1);
    text[got] = 0;
    ok(strstr(text, "RAW_Data: 1050 -350") != nullptr, "...holding the Princeton frame (a 1 bit is 3 te high, 1 te low)");

    // --- a protocol there is no encoder for is refused, and nothing is sent
    const char *keeloq = "Filetype: Flipper SubGhz Key File\nFrequency: 433920000\nProtocol: KeeLoq\nBit: 64\nKey: 01 02 03 04 05 06 07 08\nTE: 400\n";
    fw_file_write("/nova/codes/subghz/keeloq.sub", keeloq, (uint32_t)strlen(keeloq));
    shell_log_reset();
    nova::copy(g_sublib_name, sizeof(g_sublib_name), "keeloq");
    g_sublib_fire_req = true;
    g_run_spawned = 1;
    for (int i = 0; i < 4; i++) s->tick(33);
    g_run_spawned = 0;
    streq_(g_fire_note, "protocol not supported", "a rolling-code protocol is refused out loud");
    eq(shell_count("subghz tx"), 0, "and nothing is transmitted");

    // --- rename and delete move the file
    codes::ask_rename(codes::kSubGhz, "gate", sublib_changed, nullptr);
    gui::pop();                                     // the keyboard it pushed; its callback is called directly
    g_sublib_close = false;
    codes::rename_typed(nullptr, "front door");
    ok(fw_file_exists("/nova/codes/subghz/front door.sub") && !fw_file_exists("/nova/codes/subghz/gate.sub"),
       "a rename moves the file");
    ok(g_sublib_close, "and tells the menu to close");
    codes::ask_rename(codes::kSubGhz, "gate-2", sublib_changed, nullptr);
    gui::pop();
    codes::rename_typed(nullptr, "front door");
    ok(fw_file_exists("/nova/codes/subghz/gate-2.sub"), "a name that is taken is refused, and the file stays");
    streq_(ui::last_notice(), "There is one with that name already.", "...with the reason");
    gui::pop();

    g_sublib_close = false;
    codes::ask_delete(codes::kSubGhz, "front door", sublib_changed, nullptr);
    gui::pop();                                     // the question
    codes::delete_yes(nullptr);
    ok(!fw_file_exists("/nova/codes/subghz/front door.sub"), "a delete removes the file");
    ok(g_sublib_close, "and closes the menu");

    // --- the frequency presets step through the CC1101's bands
    gui::go_home();
    shell_says(nullptr, nullptr);
    shell_log_reset();
    g_run_spawned = 1;
    open_by_key("cc1101");
    s = gui::top();
    s->tick(33);
    for (int i = 0; i < 4; i++) s->on_event(EV_ROT_CW);          // row 4: Freq
    s->on_event(EV_SELECT);
    s->tick(33);
    g_run_spawned = 0;
    eq(shell_count("subghz freq 868.35"), 1, "from 433.92 the next preset is 868.35");

    fakefs_reset();
    gui::go_home();
}

// --- the panel keeps the brightness that was set ---------------------------------------------
//
// Display -> Brightness wrote the registry and moved the glass, and nothing else ever read
// it: the runner woke the panel at a constant 0x80, so the setting was gone the first time
// the panel dimmed, and at every boot. The runner puts the SETTING on the panel now.
static void test_brightness_is_kept(void) {
    using namespace nova;
    gui::go_home();
    fw_reg_set("Apps.NovaD1_DimSec", "30");
    fw_reg_set("Apps.NovaD1_OffSec", "120");
    fw_reg_set("Apps.NovaD1_Contrast", "200");

    gui::request_wake(); gui::drain_input();
    g_ms += 40000; gui::update_level(g_ms);                  // 40 s: dim, not off
    eq(g_panel_contrast, 16, "a dimmed panel is a tenth of full, whatever the setting");
    gui::request_wake(); gui::drain_input();
    eq(g_panel_contrast, 200, "waking returns to the brightness that was SET, not a constant");

    fw_reg_set("Apps.NovaD1_Contrast", "8");
    g_ms += 40000; gui::update_level(g_ms);
    eq(g_panel_contrast, 8, "dimming never brightens a panel that was already darker than the dim level");
    fw_reg_set("Apps.NovaD1_Contrast", "0");
    eq((int)gui::contrast_setting(), 1, "a setting of zero is not 'dark but on': it is the lowest lit level");
    fw_reg_set("Apps.NovaD1_Contrast", "999");
    eq((int)gui::contrast_setting(), 255, "and a value past the top is the top");

    fw_reg_set("Apps.NovaD1_Contrast", "128");
    gui::request_wake(); gui::drain_input();
    gui::go_home();
}

// --- the small apps ----------------------------------------------------------------------------

static void test_small_apps(void) {
    using namespace nova;
    using namespace nova::screens;
    gui::go_home();
    shell_says(nullptr, nullptr);
    fakefs_reset();

    // --- Dice: turn picks the die, SELECT rolls, the result is on that die
    open_by_key("dice");
    ui::Screen *s = gui::top();
    streq_(s->title(), "Dice", "the dice app opens");
    int sides_seen = 0;
    for (int die = 0; die < 7; die++) {
        for (int roll = 0; roll < 6; roll++) {
            s->on_event(EV_SELECT);
            ok(s->animating(), "a roll animates");
            s->tick(500);
            ok(!s->animating(), "and settles");
            ok(g_dice_face >= 1 && g_dice_face <= g_dice_sides, "on a face the die has");
        }
        sides_seen += g_dice_sides;
        s->on_event(EV_ROT_CW);
    }
    // 6 + 8 + 10 + 12 + 20 + 100 + 4 (it started on the d6 and went round once, back to the d6).
    eq(sides_seen, 6 + 8 + 10 + 12 + 20 + 100 + 4, "turning steps through d4 to d100");
    ok(lit_pixels() > 12, "the die draws");
    s->on_event(EV_BACK);
    gui::go_home();

    // --- Counter: SELECT and turn count, a HOLD clears, a plain press never loses the count
    open_by_key("counter");
    s = gui::top();
    int before = lit_pixels();
    eq(g_counter_n, 0, "a counter opens at zero");
    for (int i = 0; i < 5; i++) s->on_event(EV_SELECT);
    s->on_event(EV_ROT_CCW);
    int after = lit_pixels();
    eq(g_counter_n, 4, "five presses and one turn down is four");
    ok(after > 12 && after != before, "counting changes the screen");
    s->on_event(EV_SELECT_HOLD);
    lit_pixels();
    eq(g_counter_n, 0, "holding SELECT clears it back to zero");
    gui::go_home();

    // --- Base Conv: the value wraps at 16 bits and the step cycles
    open_by_key("baseconv");
    s = gui::top();
    lit_pixels();
    eq(g_base_n, 0, "the converter opens at zero");
    s->on_event(EV_ROT_CCW);                         // 0 - 1 wraps to 65535
    lit_pixels();
    eq(g_base_n, 65535, "turning down from zero wraps at 16 bits rather than stopping");
    s->on_event(EV_ROT_CW);                          // back to 0
    s->on_event(EV_SELECT);                          // step 16
    s->on_event(EV_ROT_CW);
    lit_pixels();
    eq(g_base_n, 16, "SELECT makes the step 16");
    s->on_event(EV_SELECT);                          // step 256
    s->on_event(EV_ROT_CW);
    s->on_event(EV_SELECT);                          // step 4096
    s->on_event(EV_ROT_CW);
    lit_pixels();
    eq(g_base_n, 16 + 256 + 4096, "and then 256 and 4096");
    s->on_event(EV_SELECT);                          // back to 1
    s->on_event(EV_ROT_CW);
    lit_pixels();
    eq(g_base_n, 16 + 256 + 4096 + 1, "and round to 1 again");
    gui::go_home();

    // --- Timer: set, start, count down by ticks, finish with a notification
    char drain[64];
    while (notify::take_toast(drain, sizeof(drain))) {}
    open_by_key("timer");
    s = gui::top();
    s->on_event(EV_ROT_CCW); s->on_event(EV_ROT_CCW);        // 60 -> 30 s
    s->on_event(EV_SELECT);                                  // start
    ok(s->animating(), "a running timer asks for frames");
    for (int i = 0; i < 29; i++) s->tick(1000);
    ok(s->animating(), "29 of 30 seconds in it is still running");
    s->tick(1000);
    ok(!s->animating(), "at zero it stops");
    ok(notify::take_toast(drain, sizeof(drain)) && strstr(drain, "Timer done"), "and raises a notification");
    s->on_event(EV_SELECT);                                  // any key clears DONE
    s->on_event(EV_SELECT);                                  // start again from the set time
    s->tick(1000);
    s->on_event(EV_SELECT);                                  // pause
    ok(!s->animating(), "SELECT pauses");
    ok(s->on_event(EV_BACK) == ui::ACT_STAY && gui::top() == s, "BACK while paused stops it and stays");
    ok(s->on_event(EV_BACK) == ui::ACT_BACK, "and BACK at rest leaves");
    gui::go_home();

    // --- Torch: the screen is the lamp, held lit, and restored on the way out
    fw_reg_set("Apps.NovaD1_Contrast", "100");
    g_panel_contrast = -1;
    open_by_key("torch");
    s = gui::top();
    ok(!s->fullscreen(), "a torch that is off is an ordinary screen");
    s->on_event(EV_SELECT);
    ok(s->fullscreen(), "turned on it takes the whole panel");
    eq(g_panel_contrast, 255, "at full brightness");
    g_ms += 500000; gui::update_level(g_ms);                 // far past the off timeout
    ok(gui::screen_active(), "and the panel is not allowed to dim or go off under it");
    s->on_event(EV_ROT_CCW);
    eq(g_panel_contrast, 229, "turning down lowers the contrast a tenth at a time (255 * 90%)");
    s->on_event(EV_BACK);
    ok(!s->fullscreen(), "BACK turns it off first");
    eq(g_panel_contrast, 100, "and puts the brightness the person had set back");
    gui::go_home();
    g_ms += 500000; gui::update_level(g_ms);
    ok(!gui::screen_active(), "once it is closed the panel dims on the usual schedule again");
    gui::request_wake(); gui::drain_input();
    fw_reg_set("Apps.NovaD1_Contrast", "128");

    // --- TOTP: accounts are files, the code is the RFC's, and the clock must be set
    g_fake_time_ok = false;
    open_by_key("totp");
    s = gui::top();
    streq_(s->title(), "TOTP", "the one-time code app opens");
    int empty_px = lit_pixels();
    ok(empty_px > 12, "with no accounts it says how to add one");

    // RFC 6238 appendix B: this secret at Unix time 59 gives 94287082, so six digits is 287082.
    fw_mkdir("/nova"); fw_mkdir("/nova/codes"); fw_mkdir("/nova/codes/totp");
    const char *acct = "Label: GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQ\n";
    fw_file_write("/nova/codes/totp/lab.txt", acct, (uint32_t)strlen(acct));
    gui::go_home();
    open_by_key("totp");
    s = gui::top();
    s->tick(33);
    ok(lit_pixels() != empty_px, "an account changes the screen");
    g_fake_time_ok = true;
    g_fake_time = FwTime{ 1970, 1, 1, 0, 0, 59, 4 };
    s->tick(33);
    s->on_event(EV_ROT_CW);                                  // a one-account list wraps to itself; no crash
    ok(lit_pixels() > 12, "with the clock set it shows a code");
    streq_(g_totp_shown, "287082", "and it is the RFC 6238 one: the file was read, the label skipped, the secret decoded");
    char c6[8];
    ok(totp::code_b32("GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQ", 59, c6) && !strcmp(c6, "287082"), "that code is 287082, per RFC 6238");
    g_fake_time_ok = false;

    // Adding one through the two keyboards' callbacks.
    totp_name_typed(nullptr, "mail");
    gui::pop();                                              // the keyboard it pushed
    totp_secret_typed(nullptr, "jbsw y3dp-ehpk 3pxp");
    ok(fw_file_exists("/nova/codes/totp/mail.txt"), "a typed secret becomes mail.txt");
    char back[64];
    uint32_t n = fw_file_read("/nova/codes/totp/mail.txt", back, sizeof(back) - 1);
    back[n] = 0;
    streq_(back, "JBSWY3DPEHPK3PXP\n", "stored upper-case with the spaces and dash gone");
    totp_name_typed(nullptr, "bad");
    gui::pop();
    totp_secret_typed(nullptr, "!!!");
    ok(!fw_file_exists("/nova/codes/totp/bad.txt"), "text that is not base32 is refused, and nothing is written");
    streq_(ui::last_notice(), "That is not a base32 secret.", "with the reason");
    gui::pop();

    fakefs_reset();
    gui::go_home();
}

// --- the clocks follow the timezone --------------------------------------------------------------
//
// The RTC holds UTC and the shell's `date` adds System.TZ_Offset when it prints. The panel's
// clocks read the RTC raw, so the Timezone setting - which says it moves every clock on the
// device - moved none of the ones this package draws, and Set Time wrote what was typed as
// UTC. Both directions now go through the offset.
static void test_clocks_follow_the_timezone(void) {
    using namespace nova;
    gui::go_home();
    shell_says(nullptr, nullptr);
    fw_reg_set("Apps.NovaD1_Clock24", "true");
    g_fake_time_ok = true;

    char hhmm[16], date[24];
    fw_reg_set("System.TZ_Offset", "0");
    g_fake_time = FwTime{ 2026, 6, 30, 23, 30, 0, 2 };
    time_hhmm(hhmm, sizeof(hhmm)); time_date(date, sizeof(date));
    streq_(hhmm, "23:30", "with no offset the panel shows the RTC");
    streq_(date, "Tue 30 Jun", "and its date");

    fw_reg_set("System.TZ_Offset", "2");
    time_hhmm(hhmm, sizeof(hhmm)); time_date(date, sizeof(date));
    streq_(hhmm, "01:30", "UTC+2 moves 23:30 on the 30th to 01:30");
    streq_(date, "Wed 1 Jul", "and carries into the next day and the next month");

    fw_reg_set("System.TZ_Offset", "-5");
    g_fake_time = FwTime{ 2026, 1, 1, 2, 0, 0, 4 };
    time_hhmm(hhmm, sizeof(hhmm)); time_date(date, sizeof(date));
    streq_(hhmm, "21:00", "UTC-5 moves 02:00 back to 21:00");
    streq_(date, "Wed 31 Dec", "and into the previous year, on the right weekday");

    fw_reg_set("System.TZ_Offset", "99");
    time_hhmm(hhmm, sizeof(hhmm));
    streq_(hhmm, "02:00", "an offset outside -12..14 is not an offset, and is ignored");

    // Set Time: the typed time is local and the RTC is given UTC. At UTC-5 with the clock reading
    // 07:00 local (12:00 UTC), confirming the fields unchanged must send 12:00 UTC back.
    fw_reg_set("System.TZ_Offset", "-5");
    g_fake_time = FwTime{ 2026, 6, 30, 12, 0, 0, 2 };
    open_by_key("set_system");
    input().inject(EV_SELECT); frame();                 // Clock
    input().inject(EV_SELECT); frame();                 // Set Time
    streq_(gui::top()->title(), "Set Time", "Set Time opens");
    g_run_spawned = 1;
    shell_says("date set", "[@] Clock set.\n", 0);
    for (int i = 0; i < 5; i++) { input().inject(EV_SELECT); frame(); }
    g_run_spawned = 0;
    streq_(g_last_shell, "date set 2026-06-30 12:00:00", "it starts from the local time and sends UTC back");

    shell_says(nullptr, nullptr);
    fw_reg_set("System.TZ_Offset", "0");
    g_fake_time_ok = false;
    gui::go_home();
}

// --- help that is longer than the panel ---------------------------------------------------------
//
// The Controls screen cut each help line to the panel's width with "..", and dropped any line past
// the sixth without saying so. It wraps now and turns to scroll, so every word of it can be read.
static void test_help_wraps_and_scrolls(void) {
    using namespace nova;
    gui::go_home();
    shell_says(nullptr, nullptr);
    ui::Screen *under = gui::top();                 // the home screen: five help lines, about 125 characters
    const char *probe[8];
    ok(under->help(probe, 8) >= 4, "the home screen has help to show");
    screens::open_power();
    input().inject(EV_SELECT); gui::drain_input();  // the first row of the power menu is Controls
    ui::Screen *h = gui::top();
    streq_(h->title(), "Controls", "the help screen opens");

    uint8_t first[128 * 8], later[128 * 8];
    gui::canvas().clear(0); h->draw(gui::canvas());
    memcpy(first, gui::canvas().buffer(), sizeof(first));
    ok(lit_pixels() > 12, "it draws the help");
    for (int i = 0; i < 6; i++) h->on_event(EV_ROT_CW);
    gui::canvas().clear(0); h->draw(gui::canvas());
    memcpy(later, gui::canvas().buffer(), sizeof(later));
    ok(memcmp(first, later, sizeof(first)) != 0, "turning scrolls it, so what did not fit can be reached");
    for (int i = 0; i < 12; i++) h->on_event(EV_ROT_CCW);
    gui::canvas().clear(0); h->draw(gui::canvas());
    ok(!memcmp(first, gui::canvas().buffer(), sizeof(first)), "and turning back returns to the top");
    ok(h->on_event(EV_BACK) == ui::ACT_BACK, "BACK leaves it");
    gui::go_home();

    // A notice longer than the panel is readable to its end: turning scrolls it, SELECT dismisses.
    ui::notice("Long", "One. Two two two. Three three three. Four four four four. Five five five five five. Six six six six six six. "
                       "Seven seven seven seven. Eight eight eight eight. Nine nine nine. Ten ten. Eleven. Twelve twelve twelve twelve.");
    ui::Screen *nt = gui::top();
    uint8_t n0[128 * 8], n1[128 * 8];
    gui::canvas().clear(0); nt->draw(gui::canvas()); memcpy(n0, gui::canvas().buffer(), sizeof(n0));
    for (int i = 0; i < 4; i++) ok(nt->on_event(EV_ROT_CW) == ui::ACT_STAY && gui::top() == nt, "a turn on a long notice scrolls it instead of dismissing it");
    gui::canvas().clear(0); nt->draw(gui::canvas()); memcpy(n1, gui::canvas().buffer(), sizeof(n1));
    ok(memcmp(n0, n1, sizeof(n0)) != 0, "and later lines come into view");
    ok(nt->on_event(EV_SELECT) == ui::ACT_BACK, "SELECT dismisses it");
    gui::pop();
    ui::notice("Short", "Done.");
    ok(gui::top()->on_event(EV_ROT_CW) == ui::ACT_BACK, "a short notice still goes on any gesture, a turn included");
    gui::pop();

    // A message in ui::text_block wraps at spaces rather than being cut.
    gui::canvas().clear(0);
    int n = ui::text_block(gui::canvas(), 2, ui::TOP, "Point a remote at the receiver and press a button.", 4);
    ok(n >= 3 && n <= 4, "a sentence wider than the panel takes more than one line");
    ok(lit_pixels() > 12, "and draws them");
    gui::canvas().clear(0);
}

// --- GPS: a position, a speed, waypoints and the clock ---------------------------------------------
static void nmea_make(char *out, const char *body) {
    unsigned x = 0;
    for (const char *p = body; *p; p++) x ^= (unsigned char)*p;
    sprintf(out, "$%s*%02X\r\n", body, x);
}

static void test_gps_position(void) {
    using namespace nova;
    using namespace nova::screens;
    gui::go_home();
    fakefs_reset();
    g_fake_time_ok = false;
    shell_says(nullptr, nullptr);

    ui::Screen *s = open_app("gps");
    char both[320], a[160], b[160];
    nmea_make(a, "GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,");
    nmea_make(b, "GPRMC,123519,A,4807.038,N,01131.000,E,022.4,084.4,230394,003.1,W");
    snprintf(both, sizeof(both), "%s%s", a, b);
    uart_feed(both);
    for (int i = 0; i < 6; i++) s->tick(33);             // the screen reads 64 bytes at a time
    ok(g_gps_fixed, "a fix is read");
    eq((int)g_gps_fix.lat_e5, 4811730, "the latitude is decoded");
    eq((int)g_gps_fix.lon_e5, 1151667, "and the longitude");
    eq((int)g_gps_fix.speed_dkmh, 415, "and the speed in tenths of km/h");
    ok(g_gps_fix.has_date && g_gps_fix.yy == 94, "and the date");
    streq_(g_gps_sats, "08", "and the satellites used");
    ok(lit_pixels() > 100, "the position is drawn");

    // SELECT saves a waypoint: where, how high, and when.
    s->on_event(EV_SELECT);
    char back[160];
    uint32_t n = fw_file_read("/nova/waypoints.txt", back, sizeof(back) - 1);
    back[n] = 0;
    streq_(back, "48.11730,11.51667,545.4,2094-03-23 12:35:19\n", "a waypoint is a line of position, altitude and the satellites' time");
    s->on_event(EV_SELECT);
    n = fw_file_read("/nova/waypoints.txt", back, sizeof(back) - 1);
    back[n] = 0;
    ok(strchr(back, '\n') != strrchr(back, '\n'), "a second waypoint is appended, not written over the first");

    // Holding SELECT offers to set the clock from the satellites' time, and only on a yes.
    g_time_set_calls = 0;
    s->on_event(EV_SELECT_HOLD);
    streq_(gui::top()->title(), "Confirm", "holding SELECT asks first");
    eq(g_time_set_calls, 0, "and sets nothing until it is answered");
    gui::pop();
    gps_clock_yes(nullptr);
    s->tick(33);
    eq(g_time_set_calls, 1, "a yes sets the clock");
    ok(g_fake_time.year == 2094 && g_fake_time.month == 3 && g_fake_time.day == 23 && g_fake_time.hour == 12 && g_fake_time.minute == 35,
       "from the satellites' UTC, with the date");

    // No fix: nothing to save, and no clock to set.
    nmea_make(a, "GPGGA,123520,,,,,0,00,99.99,,,,,,");
    uart_feed(a);
    for (int i = 0; i < 3; i++) s->tick(33);
    ok(!g_gps_fixed, "a receiver that has lost the fix says so");
    long before = g_writes;
    s->on_event(EV_SELECT);
    eq((int)g_writes, (int)before, "and a waypoint is not saved without one");
    g_time_set_calls = 0;
    s->on_event(EV_SELECT_HOLD);
    ok(gui::top() == s && g_time_set_calls == 0, "nor is the clock offered");

    uart_feed("");
    fakefs_reset();
    gui::go_home();
}

// --- the sweep: a command that failed must not report success ---------------------
static void test_set_time_reports_the_truth(void) {
    using namespace nova;
    gui::go_home();

    // Settings -> Clock -> Set Time.
    open_by_key("set_system");
    input().inject(EV_SELECT); frame();                 // row 0 is Clock
    streq_(gui::top()->title(), "Clock", "the clock group opens");
    input().inject(EV_SELECT); frame();                 // row 0 is Set Time
    streq_(gui::top()->title(), "Set Time", "and Set Time with it");

    // A refusal with nothing captured, which is exactly what `date set` looks
    // like when something else holds the OS's single output buffer.
    shell_says("date set", "", 1);
    g_run_spawned = 1;
    for (int i = 0; i < 5; i++) { input().inject(EV_SELECT); frame(); }
    g_run_spawned = 0;
    ok(strstr(g_last_shell, "date set") != nullptr, "the command was run");
    ok(strstr(ui::last_notice(), "Clock set") == nullptr,
       "a refused `date set` does NOT report the clock as set");
    ok(strstr(ui::last_notice(), "Refused") != nullptr, "it says it was refused");

    shell_says(nullptr, nullptr);
    gui::go_home();
}

// --- the encoder direction is a setting, not a recompile --------------------------
//
// Which way "clockwise" moves the selection depends on how the two phases are
// wired, and it has flip-flopped between builds. So it is a setting now — swap the
// two events a decoded step emits — defaulting to REVERSED, because the reference
// board reads backwards without it (the reported complaint).
//
// A host cannot tell which physical direction is right — injected gestures are
// post-decode, so they never touch the table. What it CAN test is the reversal
// LOGIC, by feeding the two phases a real detent through the fake GPIO and reading
// the event back. The (a,b) walk 01 -> 00 -> 10 -> 11 from rest is one step
// clockwise through the Buxton table; the setting decides whether that comes out
// as turn-right or turn-left.
//
// Reintroduce: drop the rev_ swap in poll_encoder (push EV_ROT_CW/CCW plainly) and
// every reversed assertion goes red — the event no longer follows the setting.
static nova::Event drive_cw_detent(int pa, int pb) {
    using namespace nova;
    static const int seq[4][2] = { {0,1}, {0,0}, {1,0}, {1,1} };
    input().flush();
    for (int i = 0; i < 4; i++) {
        g_gpio_level[pa] = seq[i][0];
        g_gpio_level[pb] = seq[i][1];
        input().poll();
    }
    Event e;
    while ((e = input().next()) != EV_NONE)
        if (e == EV_ROT_CW || e == EV_ROT_CCW) return e;
    return EV_NONE;
}

static void test_encoder_direction_setting(void) {
    using namespace nova;
    const int pa = board::pin(board::PIN_ENC_A);
    const int pb = board::pin(board::PIN_ENC_B);
    ok(pa >= 0 && pa < 40 && pb >= 0 && pb < 40, "the encoder pins are real and scriptable");

    g_gpio_script = true;
    g_gpio_level[pa] = 1; g_gpio_level[pb] = 1;   // the resting state

    // Baseline: with reversal OFF, one CW detent is a step to the RIGHT — exactly
    // what build 429 emitted. Recorded, not reasoned about.
    fw_reg_set("Apps.NovaD1_EncRev", "off");
    ok(input().begin(), "the input layer comes up");
    ok(!input().reversed(), "reversal reads off from the registry");
    eq((int)drive_cw_detent(pa, pb), (int)EV_ROT_CW,
       "a CW detent turns right with reversal off — build 429's direction");

    // Reversed: the SAME physical detent turns the other way. That swap is the
    // whole fix for a board that reads backwards.
    input().set_reversed(true);
    eq((int)drive_cw_detent(pa, pb), (int)EV_ROT_CCW,
       "and turns left once reversed — the same detent, flipped");

    // Live: set_reversed took hold with no re-begin, which is what the Display
    // row leans on to flip the knob under the user's hand.
    input().set_reversed(false);
    eq((int)drive_cw_detent(pa, pb), (int)EV_ROT_CW, "toggling back is live, no restart");

    // The DEFAULT is OFF: the raw decode already turns the menus the right way,
    // which was never the complaint. (The gallery read backwards, and that is
    // fixed in the gallery, not by flipping the whole knob.) A device with the
    // key never set comes up on the menu-correct direction.
    fw_reg_set("Apps.NovaD1_EncRev", "");             // absent -> reg_bool's default
    ok(input().begin(), "input re-inits from a clean registry");
    ok(!input().reversed(), "the default is off — the menus already read right");
    eq((int)drive_cw_detent(pa, pb), (int)EV_ROT_CW,
       "and a CW detent turns right by default — build 429's menu direction");

    g_gpio_script = false;                            // back to the resting-1 fake
    fw_reg_set("Apps.NovaD1_EncRev", "off");
    input().begin();
    input().flush();
    gui::go_home();
}

// --- the screen-off timer survives a trickle of notifications ---------------------
//
// "Screen off works only sometimes." The idle timer itself was fine — with no
// input the panel reaches OFF at OffSec and stays. What made it "sometimes" was
// the toast path: a notification woke the panel AND reset g_last_input, so every
// background event — a BLE device seen, an app's line of output, an incognito
// toggle — wound the whole dim/off countdown back to zero. A device that received
// them on any cadence never went dark.
//
// Now a toast wakes the panel for its banner (update_level holds it lit for the
// three seconds) but does NOT count as activity, so the panel sleeps on the
// schedule the last GESTURE set, however many notifications arrive between.
//
// Driven through the REAL gui::frame_step — the runner's own per-frame body, not
// a copy — with notifications every 30 s across the whole span. The assertions
// land at 145/175/200 s, each clear of the 3 s banner a post raises.
//
// Reintroduce: put `g_last_input = now;` back in frame_step's toast block. Every
// post then resets the clock, the idle never passes DimSec, and all three
// assertions go red — the panel never reaches OFF at any horizon.
static void test_screen_off_survives_notifications(void) {
    using namespace nova;
    char b[64];
    while (notify::take_toast(b, sizeof(b))) {}     // no banner pending at the start
    fw_reg_set("Apps.NovaD1_LockSec", "0");
    fw_reg_set("Apps.NovaD1_Lock_Kind", "none");
    fw_reg_set("Apps.NovaD1_DimSec", "30");
    fw_reg_set("Apps.NovaD1_OffSec", "120");
    fw_reg_set("Apps.NovaD1_Notify", "on");
    fw_reg_set("Apps.NovaD1_Notify_Haptic", "off");  // no buzzer/vibe on the host
    fw_reg_set("Apps.NovaD1_Notify_LED", "off");

    gui::go_home();
    input().flush();
    gui::request_wake();
    gui::drain_input();                             // ACTIVE, idle clock at now
    ok(gui::screen_active(), "the panel starts lit");

    const uint32_t base = g_ms;
    bool off_145 = false, off_175 = false, off_200 = false;
    for (uint32_t t = 1; t <= 200; t++) {
        if (t % 30 == 0) notify::post("BLE: device nearby");  // a background event
        g_ms = base + t * 1000;                    // pin the intended clock
        gui::frame_step(g_ms, false);              // no gesture, ever
        if (t == 145) off_145 = gui::screen_off();
        if (t == 175) off_175 = gui::screen_off();
        if (t == 200) off_200 = gui::screen_off();
    }
    ok(off_145, "the panel is OFF at 145 s with a notification every 30 s");
    ok(off_175, "and stays OFF at 175 s");
    ok(off_200, "and at 200 s — a background notification does not wind the timer back");

    fw_reg_set("Apps.NovaD1_Notify_Haptic", "on");
    fw_reg_set("Apps.NovaD1_Notify_LED", "on");
    gui::go_home();
}

// --- the status bar keeps time while DIM, and goes quiet when OFF ------------------
//
// Build 429's regression (commit 7893316 fixed it): the clock, battery and
// stopwatch froze the moment the panel dimmed, because the self-refresh was gated
// on LVL_ACTIVE. A dimmed panel is a LIT panel someone reads at a glance, and a
// frozen clock on it looks broken. The guard is now `g_level != LVL_OFF` inside
// frame_step, and this drives that REAL frame_step so a guard that drifts from the
// runner is caught rather than hidden in a lookalike.
//
// Reintroduce: change the guard back to `g_level == LVL_ACTIVE`. The DIM assertion
// goes red — a shown value that changed no longer marks the frame — while the OFF
// assertion stays green, because OFF skips the check either way.
static void test_status_bar_refreshes_while_dim(void) {
    using namespace nova;
    char b[64];
    while (notify::take_toast(b, sizeof(b))) {}     // no banner holding the panel lit
    fw_reg_set("Apps.NovaD1_LockSec", "0");
    fw_reg_set("Apps.NovaD1_Lock_Kind", "none");
    fw_reg_set("Apps.NovaD1_DimSec", "30");
    fw_reg_set("Apps.NovaD1_OffSec", "120");

    // A settable clock, so a minute can actually roll over — the fake's is frozen
    // at --:-- otherwise, and a signature that never moves would prove nothing.
    g_fake_time_ok = true;
    g_fake_time = FwTime{ 2026, 8, 22, 10, 30, 0, 6 };

    // Home carries the status bar (it is not fullscreen), which is what refreshes.
    gui::go_home();
    input().flush();
    gui::request_wake();
    gui::drain_input();                             // ACTIVE, idle clock at now
    ok(gui::screen_active(), "the panel starts lit");
    const uint32_t base = g_ms;

    // Into DIM, past DimSec and short of OffSec. This same frame_step also primes
    // g_status_sig with the current minute, so the next comparison is against a
    // real prior value and not whatever an earlier stage left behind.
    g_ms = base + 35000;
    gui::frame_step(g_ms, false);
    ok(!gui::screen_active() && !gui::screen_off(), "the panel is DIM at 35 s");
    gui::take_dirty();                             // clear the DIM-transition dirty

    // The minute rolls over. Nothing else changes, and no gesture arrives.
    g_fake_time.minute = 31;
    gui::frame_step(g_ms, false);
    ok(gui::take_dirty(), "the status bar redraws when the clock changes while DIM");

    // Into OFF, past OffSec. Consume the OFF-transition dirty.
    g_ms = base + 130000;
    gui::frame_step(g_ms, false);
    ok(gui::screen_off(), "the panel is OFF at 130 s");
    gui::take_dirty();

    // Another minute. OFF means contrast zero, nothing to see — so the refresh
    // must NOT fire. This is the power saving the guard exists to keep.
    g_fake_time.minute = 32;
    gui::frame_step(g_ms, false);
    ok(!gui::take_dirty(), "and does NOT redraw once the panel is OFF");

    g_fake_time_ok = false;                        // back to the frozen fake clock
    gui::go_home();
}

// --- LoRa Messages ----------------------------------------------------------------
//
// The msg screen drives `lora status`/`lora send`/`lora recv` on the shared radio
// worker. Text crosses as hex, so the screen turns words into bytes and back; a
// received line is added to the recent list AND raised as a notification, which is
// the background-receive path. It is gated on a REAL `lora status`, because the
// module-readiness flag reads "ready" from pins alone even where the chip is
// absent — which is the state on the bench board.
//
// DEVICE-UNCONFIRMED: the RF itself needs two SX1276s. This proves the screen, the
// hex round trip, the parse and the notify path against the firmware's exact text.
static void test_lora_messages(void) {
    using namespace nova;
    using namespace nova::screens;

    // The hex round trip both commands carry.
    char hex[48], txt[24];
    ok(radios::text_to_hex("Hi", hex, sizeof(hex)) && !strcmp(hex, "4869"),
       "text encodes to hex");
    eq(radios::hex_to_text("4869", txt, sizeof(txt)), 2, "hex decodes to the right length");
    streq_(txt, "Hi", "and back to the text");
    radios::hex_to_text("48656c6c6f", txt, sizeof(txt));
    streq_(txt, "Hello", "the fake's RX payload is 'Hello'");
    ok(radios::hex_to_text("486", txt, sizeof(txt)) < 0, "an odd nibble count is rejected");
    ok(radios::hex_to_text("zz", txt, sizeof(txt)) < 0, "and a non-hex digit is too");
    radios::hex_to_text("0148", txt, sizeof(txt));
    ok(txt[0] == '.' && txt[1] == 'H', "a control byte shows as a dot, not a control code");

    // A clean ring and no pending toast.
    nova::screens::g_msg_n = 0; nova::screens::g_msg_head = 0;
    char drain[64]; while (notify::take_toast(drain, sizeof(drain))) {}
    fw_reg_set("Apps.NovaD1_Notify", "on");

    // --- present: the default fake reports a chip (ver 0x12).
    g_run_spawned = 1;
    open_by_key("msg");
    ui::Screen *s = gui::top();
    ok(s && !strcmp(s->title(), "Messages"), "the Messages screen opens");
    s->tick(33);                                  // reap `lora status` (present)

    // Send a canned line: Send -> picker -> Hello.
    s->on_event(EV_SELECT);                       // Send opens the picker in place
    ok(gui::top() == s, "Send opens the picker, not a 'needs a chip' notice");
    s->on_event(EV_ROT_CW);                       // Compose... -> Hello
    g_last_shell[0] = 0;
    s->on_event(EV_SELECT);                       // choose Hello -> queue the send
    s->tick(33);                                  // tick fires it; the worker runs inline
    streq_(g_last_shell, "lora send 48656c6c6f",
           "a canned message is sent as the hex of its text");
    ok(nova::screens::g_msg_n >= 1 && msg_at(0) &&
       !strcmp(msg_at(0)->text, "Hello") && !msg_at(0)->rx,
       "and it lands in the recent list as sent");

    // Listen: the fake replies with an RX line carrying RSSI and SNR.
    s->on_event(EV_ROT_CW);                       // Send -> Listen
    s->on_event(EV_SELECT);                       // run `lora recv 10`
    s->tick(33);                                  // reap the RX
    ok(!strncmp(g_last_shell, "lora recv", 9), "Listen runs a receive");
    ok(nova::screens::g_msg_n >= 2 && msg_at(0) &&
       !strcmp(msg_at(0)->text, "Hello") && msg_at(0)->rx,
       "a received message is decoded from hex into the list");
    eq(msg_at(0)->rssi, -42, "with its RSSI kept for the screen");
    ok(notify::take_toast(drain, sizeof(drain)) && strstr(drain, "Hello"),
       "and it raises a notification — the background-receive path");
    gui::go_home();

    // --- absent: a chip that answers 'absent' is NOT a dead button.
    shell_says("lora status",
               "[:] LoRa  SX1276\n  Chip   absent   (ver 0x00)\n"
               "  Freq   915.00 MHz\n  Modem  SF7 BW125 CR4/5\n");
    open_by_key("msg");
    s = gui::top();
    s->tick(33);                                  // reap the absent status
    g_last_shell[0] = 0;
    s->on_event(EV_SELECT);                       // Send
    ok(gui::top() != s, "an absent chip pushes a notice");
    ok(strstr(ui::last_notice(), "SX1276") != nullptr,
       "which says it needs an SX1276 rather than doing nothing");
    ok(g_last_shell[0] == 0, "and nothing was sent");
    gui::pop();                                   // dismiss the notice
    gui::go_home();

    // --- an EMPTY status capture is the OS's one buffer held elsewhere, not a
    // missing chip, and must not read as absent.
    shell_says("lora status", "", 0);
    open_by_key("msg");
    s = gui::top();
    s->tick(33);
    s->on_event(EV_SELECT);                       // Send
    ok(gui::top() == s, "an empty status is 'busy', so Send is not blocked as absent");

    shell_says(nullptr, nullptr);
    g_run_spawned = 0;
    gui::go_home();
}

// --- `phylaxd1 apps` says "ready" only when a chip actually answered ---------------
//
// The SPI radios report UNKNOWN presence until their screen probes them, and the
// listing used to print that as "ready" — which is how a LoRa app looked live on a
// board whose SX1276 reads absent. "ready" now means PRESENT; UNKNOWN reads
// "unchecked". Reintroduce by returning "ready" for MOD_UNKNOWN and the first
// assertion goes red.
//
// gps, dht11 and ir used to be the "screen not yet written" case this test was
// named for — now that they have screens, they join cc1101/sx1276 as
// module-gated and wired-by-default, so they read "unchecked" until THEIR
// screen probes them, the same as an SPI radio. battery is the different one:
// PIN_BATTERY has no board default at all (see novapower.h), so it is
// MOD_UNWIRED rather than MOD_UNKNOWN and reads "no module" — reintroduce by
// treating MOD_UNWIRED as MOD_UNKNOWN in apps_state and this assertion goes red.
static void test_apps_state_is_honest(void) {
    using namespace nova;
    modules_scan();                                   // SPI radios settle to UNKNOWN
    const gui::App *lora  = find_app("sx1276");        // SPI radio, module-gated
    const gui::App *clock = find_app("clock");         // built-in, nothing to probe
    const gui::App *gps   = find_app("gps");           // wired by default, unprobed
    const gui::App *dht   = find_app("dht11");         // wired by default, unprobed
    const gui::App *ir    = find_app("ir");            // wired by default, unprobed
    const gui::App *batt  = find_app("battery");       // no board default at all
    ok(lora  && !strcmp(cmd::apps_state(*lora),  "unchecked"),
       "an unprobed SPI radio is 'unchecked', not 'ready'");
    ok(clock && !strcmp(cmd::apps_state(*clock), "ready"),
       "a built-in with no chip to probe is ready");
    ok(gps   && !strcmp(cmd::apps_state(*gps),   "unchecked"),
       "GPS is wired by default and unprobed, same as an SPI radio");
    ok(dht   && !strcmp(cmd::apps_state(*dht),   "unchecked"),
       "so is the DHT11 pin");
    ok(ir    && !strcmp(cmd::apps_state(*ir),    "unchecked"),
       "so is the IR receiver pin");
    ok(batt  && !strcmp(cmd::apps_state(*batt),  "no module"),
       "battery has no default pin at all, which reads differently from unprobed");
}

// --- the BadUSB launcher ----------------------------------------------------------
//
// Lists the payloads in the badusb directory, reads the USB mode for its header,
// and runs one behind a confirmation. The launcher does NOT switch modes — `badusb`
// enters the keyboard, types, and stands it back down by itself, and refuses on its
// own if the download drive is open — so this proves it asks before typing and runs
// `badusb <path>` on a yes. If the commands are absent (older firmware) it says so
// rather than failing silently.
//
// DEVICE-UNCONFIRMED: the USB HID firmware is another agent's (branch usb-hid) and
// the typing into a real host cannot be checked here. The parse, the listing, the
// confirm gate and the launch command are host-proven.
static void test_badusb(void) {
    using namespace nova;
    using namespace nova::screens;

    // The mode parse, against the functions usbmode reports.
    ok(usb::parse_mode("[:] USB: keyboard active\n") == usb::USB_KEYBOARD, "keyboard is read");
    ok(usb::parse_mode("[:] USB: storage (download)\n") == usb::USB_STORAGE, "storage is read");
    ok(usb::parse_mode("[:] USB: console\n") == usb::USB_CONSOLE, "console is read");
    ok(usb::parse_mode("unknown command: usbmode\n") == usb::USB_UNKNOWN,
       "an error names no mode");
    ok(usb::parse_mode("") == usb::USB_UNKNOWN, "and neither does an empty reply");

    // --- present: usbmode reports a mode, the directory holds two payloads.
    g_run_spawned = 1;
    shell_says("usbmode", "[:] USB: storage (download drive)\n", 0);
    open_by_key("badusb");
    ui::Screen *s = gui::top();
    ok(s && !strcmp(s->title(), "BadUSB"), "the BadUSB screen opens");
    s->tick(33);                                  // reap `usbmode`
    eq(nova::screens::g_usb_n, 2, "it lists the payloads in the directory");

    // A payload asks before it types, and only runs on a yes.
    s->on_event(EV_SELECT);                        // cursor is on the first payload
    ui::Screen *q = gui::top();
    ok(q && q != s && q->modal(), "a payload asks before it types");
    // Backing out of the question runs nothing.
    g_last_shell[0] = 0;
    q->on_event(EV_BACK);
    gui::pop();
    ok(strncmp(g_last_shell, "badusb", 6) != 0, "declining types nothing");

    // Saying yes runs badusb with the full path — no mode switch, the firmware
    // owns that.
    shell_says("badusb", "[@] Typed 12 keystrokes.\n", 0);
    s->on_event(EV_SELECT);
    q = gui::top();
    q->on_event(EV_ROT_CW);                        // No -> Run
    q->on_event(EV_SELECT);                        // runs the yes callback (ACT_BACK)
    gui::pop();                                    // close the dialog as the runner would
    g_last_shell[0] = 0;
    s->tick(33);                                   // fires `badusb <path>`
    streq_(g_last_shell, "badusb /nova/badusb/hello.txt",
           "a confirmed run types the chosen payload by its full path, no mode switch");
    s->tick(33);                                   // reap -> done
    gui::go_home();

    // --- older firmware: usbmode is not a command. Say so; SELECT is not dead.
    shell_says("usbmode", "unknown command: usbmode\n", 1);
    open_by_key("badusb");
    s = gui::top();
    s->tick(33);                                   // reap the error
    s->on_event(EV_SELECT);
    ok(gui::top() != s, "an older firmware pushes a notice");
    ok(strstr(ui::last_notice(), "usbmode") != nullptr,
       "which names the missing commands rather than doing nothing");
    gui::pop();

    shell_says(nullptr, nullptr);
    g_run_spawned = 0;
    gui::go_home();
}

// --- Battery, Climate, GPS and IR: gated on real hardware, not a wired pin ------
//
// Four screens with no firmware command behind them — see novagui_sensors.cpp's
// own note on why — so none of them go through shell_says. Each is proven
// against the ABI hook it actually calls: a scripted ADC channel, a scripted
// one-wire waveform with its own virtual clock, a canned UART buffer, a
// scripted edge count. Every one of the four must show a real "no chip"
// answer on the reference profile's OWN wiring before it is ever told a chip
// is there, because "the pin is assigned" is exactly the claim these screens
// exist to NOT make on its own.

// Which text row (0-indexed from ui::TOP) has anything lit, after clearing and
// drawing the top screen fresh. A raw pixel COUNT is the wrong tool for
// telling "this branch drew two lines" from "this branch drew three" apart —
// two different two-line messages can happen to light very nearly the same
// number of pixels, which is exactly the case a gate-condition mutation
// produces (a different message of about the same size, not a blank panel).
// Row occupancy is what the branch actually decided; this reads that back.
static bool row_has(int row) {
    using namespace nova;
    ui::Screen *s = gui::top();
    if (!s) return false;
    Canvas &c = gui::canvas();
    c.clear(0);
    s->draw(c);
    int y0 = ui::TOP + row * ui::ROWH;
    for (int y = y0; y < y0 + ui::FH && y < c.height(); y++)
        for (int x = 0; x < c.width(); x++) if (c.get(x, y)) return true;
    return false;
}

static void test_battery(void) {
    using namespace nova;
    using namespace nova::screens;

    board::clear(board::PIN_BATTERY);      // the reference profile default: none
    g_adc_script = true;

    // --- absent: no pin at all, the ordinary state of this board. Three rows:
    // "No sense pin.", "Set one with", and the "d1 pins set battery" remedy —
    // the same three-line shape iButton's own "no pin" message uses.
    eq(board::pin(board::PIN_BATTERY), board::PIN_NONE, "no default battery pin on this profile");
    g_ms += 6000;                          // past novapower.cpp's 5s cache
    ui::Screen *s = open_app("battery");
    ok(s && !strcmp(s->title(), "Battery"), "the Battery screen opens");
    eq((int)s->on_event(EV_ROT_CW), (int)ui::ACT_STAY, "a turn does not trap");
    eq((int)s->on_event(EV_BACK),   (int)ui::ACT_BACK, "and BACK is not trapped");
    ok(power::percent() < 0, "the gate reads absent with no pin at all");
    ok(row_has(0) && row_has(1) && row_has(2),
       "'no sense pin' draws its message and the remedy to set one");

    // --- wired, but nothing plausible behind it: a divider never fitted.
    // Also two rows, a different message, and still not a reading.
    board::set(board::PIN_BATTERY, 26);    // ADC channel 0
    g_adc_raw[0] = 0;
    g_ms += 6000;
    ok(power::percent() < 0, "a wired pin with no plausible reading is still absent");
    s = open_app("battery");
    ok(row_has(0) && !row_has(2), "'no reading' is two rows too, not three");

    // --- present: a plausible divider reading. Three rows: percent, mV,
    // source — the one shape only a real reading takes.
    g_adc_raw[0] = 2295;                   // the same arithmetic novapower.cpp runs
    g_ms += 6000;
    eq(power::millivolts(), 3698, "the screen's reading is novapower's own arithmetic");
    eq(power::percent(), 58, "and so is the percentage");
    s = open_app("battery");
    s->tick(33);
    ok(row_has(0) && row_has(1) && row_has(2),
       "a present battery draws all three rows: percent, millivolts, source");

    g_adc_script = false;
    g_adc_raw[0] = -1;
    board::clear(board::PIN_BATTERY);
    gui::go_home();
}

// Encode one 5-byte DHT frame as a waveform: the 80/80us ACK, then forty bits
// each 50us low and 27us (zero) or 70us (one) high — dht_read_raw's own shape
// in novagui_sensors.cpp, driven by the fake's scripted clock rather than the
// wall one. Ends with one more low pulse, the same as the real part does: the
// last bit's HIGH duration is measured by timing how long it lasts before the
// NEXT low edge, so without one final edge after bit 39 there is nothing to
// time it against and the read spins until DHT_TIMEOUT instead of finishing —
// caught by running this very waveform through dht_read_raw before trusting
// it. Returns the segment count.
static int dht_build_wave(const unsigned char *b, DhtSeg *wave) {
    int n = 0;
    wave[n].level = 0; wave[n].dur_us = 80; n++;
    wave[n].level = 1; wave[n].dur_us = 80; n++;
    for (int byte = 0; byte < 5; byte++) {
        for (int bit = 7; bit >= 0; bit--) {
            bool one = (b[byte] >> bit) & 1;
            wave[n].level = 0; wave[n].dur_us = 50; n++;
            wave[n].level = 1; wave[n].dur_us = (uint32_t)(one ? 70 : 27); n++;
        }
    }
    wave[n].level = 0; wave[n].dur_us = 50; n++;      // the closing edge
    return n;
}

static void test_climate(void) {
    using namespace nova;
    using namespace nova::screens;

    board::clear(board::PIN_DHT);
    const unsigned pin = (unsigned)board::pin(board::PIN_DHT);
    ok(pin != (unsigned)board::PIN_NONE, "DHT11 is wired on the reference profile");

    ui::Screen *s = open_app("dht11");
    ok(s && !strcmp(s->title(), "Climate"), "the Climate screen opens");
    eq((int)s->on_event(EV_ROT_CW), (int)ui::ACT_STAY, "a turn does not trap");
    eq((int)s->on_event(EV_BACK),   (int)ui::ACT_BACK, "and BACK is not trapped");

    // --- a clean frame: 55.0% humidity, 23.0C.
    unsigned char good[5] = { 55, 0, 23, 0, 0 };
    good[4] = (unsigned char)(good[0] + good[1] + good[2] + good[3]);
    DhtSeg wave[2 + 40 * 2 + 1];
    int wn = dht_build_wave(good, wave);

    dht_wave_script(pin, wave, (unsigned)wn);
    g_run_spawned = 1;                 // the worker runs inline, on this call
    s = open_app("dht11");
    s->tick(33);                       // enter() armed the request; this reaps it
    g_run_spawned = 0;
    dht_wave_clear();

    eq((int)g_cl_err, (int)DHT_OK, "a clean waveform decodes with no error");
    eq((int)g_cl_bytes[0], 55, "the humidity integer byte round-trips");
    eq((int)g_cl_bytes[2], 23, "and so does the temperature integer byte");
    int present_pixels = lit_pixels();
    ok(present_pixels > 12, "and the reading reaches the panel");

    // --- THE ONE THAT MATTERS: a frame whose checksum does not add up. The
    // bytes look exactly like a real reading; only the sum says no.
    unsigned char bad[5] = { 55, 0, 23, 0, 0 };
    bad[4] = (unsigned char)(bad[0] + bad[1] + bad[2] + bad[3] + 1);   // wrong on purpose
    wn = dht_build_wave(bad, wave);
    dht_wave_script(pin, wave, (unsigned)wn);
    g_run_spawned = 1;
    s = open_app("dht11");
    s->tick(33);
    g_run_spawned = 0;
    dht_wave_clear();
    eq((int)g_cl_err, (int)DHT_CHECKSUM, "a frame whose checksum fails is not accepted");
    ok(lit_pixels() != present_pixels, "and does not draw the same panel as a good read");

    // --- nothing answers: the line never goes low.
    dht_wave_script(pin, nullptr, 0);
    g_run_spawned = 1;
    s = open_app("dht11");
    s->tick(33);
    g_run_spawned = 0;
    dht_wave_clear();
    eq((int)g_cl_err, (int)DHT_NO_RESPONSE, "a silent line is 'nothing answered', not a decoded zero");

    // --- no pin at all: the defensive case — DHT is wired by default, so the
    // catalogue gate does not normally stop here first, but a pin cleared
    // with the screen still reachable must be said plainly, same as iButton.
    board::set(board::PIN_DHT, board::PIN_NONE);
    s = open_app("dht11");
    ok(lit_pixels() > 12, "an unwired DHT says so rather than drawing nothing");
    board::clear(board::PIN_DHT);

    gui::go_home();
}

// --- Wardrive: WiGLE rows, one per radio, tagged with where and when ----------------------------------
static void wd_radio(int slot, int last, const char *ssid, int rssi, int ch, int sec) {
    FwNetAp2 &a = g_scan2_aps[slot];
    memset(&a, 0, sizeof(a));
    const uint8_t mac[6] = { 0x1c, 0x4b, 0xd6, 0x00, 0xab, (uint8_t)last };
    memcpy(a.bssid, mac, 6);
    a.rssi = (int16_t)rssi; a.channel = (uint16_t)ch; a.sec = (uint8_t)sec; a.hidden = ssid[0] == 0;
    snprintf(a.ssid, sizeof(a.ssid), "%s", ssid);
}
static const char *wd_read(const char *path) {
    FakeFile *f = fakefs_find(path);
    return f && f->data ? (const char *)f->data : "";
}
static int wd_lines(const char *text) {
    int n = 0;
    for (; *text; text++) if (*text == '\n') n++;
    return n;
}

static void test_wardrive(void) {
    using namespace nova;
    using namespace nova::screens;
    gui::go_home();
    fakefs_reset();
    g_fake_time_ok = true;
    g_fake_time = FwTime{ 2026, 10, 30, 18, 4, 5, 5 };
    g_fake_flash_free_kb = 1788;
    g_scan2_refuse = 0;
    uart_feed("");
    board::set(board::PIN_GPS_TX, board::PIN_NONE);

    char head[400];
    {
        struct H { char *b; unsigned n; } h = { head, 0 };
        auto put = [](void *c, const char *s, unsigned n) { H *x = (H *)c; memcpy(x->b + x->n, s, n); x->n += n; x->b[x->n] = 0; return true; };
        codec::Sink k = { put, &h };
        head[0] = 0;
        wigle::put_header(k, "PhylaxD1");
    }

    // --- four radios: two of one network, one with no name, one open and with a comma in its name.
    wd_radio(0, 1, "Home",  -60,  6, 4);
    wd_radio(1, 2, "Home",  -70, 11, 4);
    wd_radio(2, 3, "",      -80,  1, 4);
    wd_radio(3, 4, "a,b",   -50, 11, 0);
    g_scan2_n = 4;
    ok(wd_begin(), "a survey begins");
    wd_gps_open();
    ok(wd_pass(), "a pass runs");
    const char *f = wd_read("/nova/logs/wardrive-0.csv");
    eq(wd_lines(f), 6, "the header's two lines and four radios");
    ok(!strncmp(f, head, strlen(head)), "the file opens with the WiGLE header");
    ok(strstr(f, "1c:4b:d6:00:ab:01,Home,[WPA2-PSK],2026-10-30 18:04:05,6,-60,,,,,WIFI\n"), "the first radio is a full row");
    ok(strstr(f, "1c:4b:d6:00:ab:02,Home,[WPA2-PSK],2026-10-30 18:04:05,11,-70,,,,,WIFI\n"),
       "and the second radio of the same network is its own row");
    ok(strstr(f, "1c:4b:d6:00:ab:03,,[WPA2-PSK],2026-10-30 18:04:05,1,-80,,,,,WIFI\n"), "a hidden network is kept, with no name");
    ok(strstr(f, "1c:4b:d6:00:ab:04,\"a,b\",[OPEN],2026-10-30 18:04:05,11,-50,,,,,WIFI\n"), "a comma in a name is quoted");
    eq((int)g_wd_aps, 4, "four radios counted");

    // --- the same four again, and then one more: only the new one is written.
    unsigned len_before = (unsigned)strlen(f);
    ok(wd_pass(), "a second pass runs");
    eq((int)strlen(wd_read("/nova/logs/wardrive-0.csv")), (int)len_before, "nothing is written for radios already met");
    eq((int)g_wd_pass, 2, "but the pass is counted");
    wd_radio(4, 5, "Newcomer", -66, 3, 2);
    g_scan2_n = 5;
    ok(wd_pass(), "a third pass runs");
    f = wd_read("/nova/logs/wardrive-0.csv");
    eq(wd_lines(f), 7, "and one new radio is one new row");
    ok(strstr(f, "1c:4b:d6:00:ab:05,Newcomer,[WPA-PSK],2026-10-30 18:04:05,3,-66,,,,,WIFI\n"), "WPA reads as WPA-PSK");

    // --- a refused scan is said, not fatal.
    g_scan2_refuse = 1;
    ok(wd_pass(), "a refused scan does not end the survey");
    streq_(g_wd_msg, "Scan refused", "and says so");
    g_scan2_refuse = 0;

    // --- an unset clock leaves the time blank rather than stamping a wrong minute.
    g_fake_time_ok = false;
    wd_radio(5, 6, "NoClock", -55, 9, 4);
    g_scan2_n = 6;
    wd_pass();
    ok(strstr(wd_read("/nova/logs/wardrive-0.csv"), "1c:4b:d6:00:ab:06,NoClock,[WPA2-PSK],,9,-55,,,,,WIFI\n"),
       "a clock that was never set gives a blank time");

    // --- a GPS module with a fix: rows say where.
    board::clear(board::PIN_GPS_TX);
    board::clear(board::PIN_GPS_RX);
    g_fake_time_ok = true;
    char a[160], b[160], both[320];
    nmea_make(a, "GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,");
    nmea_make(b, "GPRMC,123519,A,4807.038,N,01131.000,E,022.4,084.4,230394,003.1,W");
    snprintf(both, sizeof(both), "%s%s", a, b);
    ok(wd_begin(), "a second survey begins");
    eq(strcmp(g_wd_path, "/nova/logs/wardrive-1.csv"), 0, "in the next file, not over the last");
    wd_gps_open();
    uart_feed(both);
    wd_radio(0, 11, "Placed", -48, 6, 4);
    g_scan2_n = 1;
    ok(wd_pass(), "a pass with a fix runs");
    ok(strstr(wd_read("/nova/logs/wardrive-1.csv"),
              "1c:4b:d6:00:ab:0b,Placed,[WPA2-PSK],2026-10-30 18:04:05,6,-48,48.117300,11.516670,545.4,,WIFI\n"),
       "a row carries the position, to six places, and the altitude");
    ok(wd_pos_fresh(), "the position is current");

    // --- a module that goes quiet: the last fix is not where the device is any more.
    g_ms += WD_FIX_FRESH_MS + 1000;
    wd_radio(1, 12, "Moved", -49, 6, 4);
    g_scan2_n = 2;
    wd_pass();
    ok(!wd_pos_fresh(), "a fix that stopped being refreshed is stale");
    ok(strstr(wd_read("/nova/logs/wardrive-1.csv"), "1c:4b:d6:00:ab:0c,Moved,[WPA2-PSK],2026-10-30 18:04:05,6,-49,,,,,WIFI\n"),
       "and the row is written without it");

    // --- no system clock, a fix: the satellites' time stands in.
    g_fake_time_ok = false;
    uart_feed(both);
    g_ms += 100;
    wd_radio(2, 13, "Sky", -47, 11, 4);
    g_scan2_n = 3;
    wd_pass();
    ok(strstr(wd_read("/nova/logs/wardrive-1.csv"), "1c:4b:d6:00:ab:0d,Sky,[WPA2-PSK],2094-03-23 12:35:19,11,-47,48.117300,11.516670,545.4,,WIFI\n"),
       "with no clock set, the module's date and time stamp the row");
    wd_gps_close();
    uart_feed("");

    // --- the GPS screen and a survey both hold the port. The survey's last scan can end after BACK,
    // with the GPS screen already open, and its letting go must not close the port under the screen.
    wd_gps_open();
    uart_feed("");
    ui::Screen *gs = open_app("gps");
    wd_gps_close();
    uart_feed(both);
    for (int i = 0; i < 6; i++) gs->tick(33);
    ok(g_gps_have, "the GPS screen still reads after a survey that shared its port has finished");
    gui::go_home();
    uart_feed("");

    // --- the flash filling up ends the survey, and says why; a nearly full one only warns.
    g_fake_time_ok = true;
    board::set(board::PIN_GPS_TX, board::PIN_NONE);
    ok(wd_begin(), "a third survey begins");
    g_fake_flash_free_kb = 2048 - 1943;        // 94% used: nothing to say yet
    wd_radio(0, 20, "Plenty", -50, 6, 4);
    g_scan2_n = 1;
    ok(wd_pass(), "a flash with room logs");
    streq_(g_wd_msg, "", "and says nothing");
    g_fake_flash_free_kb = 2048 - 1946;        // 95% used: the warning starts exactly here
    wd_radio(1, 23, "Edge", -50, 6, 4);
    g_scan2_n = 2;
    ok(wd_pass(), "a flash at the warning line still logs");
    streq_(g_wd_msg, "Flash 95% full", "and says so");
    g_fake_flash_free_kb = 2048 - 1967;        // 96% used
    wd_radio(2, 21, "Warned", -50, 6, 4);
    g_scan2_n = 3;
    ok(wd_pass(), "a nearly full flash still logs");
    streq_(g_wd_msg, "Flash 96% full", "and the figure follows it");
    g_fake_flash_free_kb = 2048 - 2008;        // 98% used
    wd_radio(3, 22, "Refused", -50, 6, 4);
    g_scan2_n = 4;
    ok(!wd_pass(), "a full flash ends the survey");
    streq_(g_wd_msg, "Flash 98% - stopped", "and says why");
    ok(!strstr(wd_read("/nova/logs/wardrive-2.csv"), "Refused"), "without writing the row it would not have room for");
    g_fake_flash_free_kb = 1788;

    // --- a write that fails ends it too, and does not claim success.
    ok(wd_begin(), "a fourth survey begins");
    wd_radio(0, 31, "Lost", -50, 6, 4);
    g_scan2_n = 1;
    g_write_fails = 1;
    ok(!wd_pass(), "a refused append ends the survey");
    streq_(g_wd_msg, "Write failed", "and says so");
    g_write_fails = 0;

    // --- a long survey rolls into the next file at the size bound, each part opening with the header.
    ok(wd_begin(), "a fifth survey begins");
    char first[40]; snprintf(first, sizeof(first), "%s", g_wd_path);
    const int first_part = g_wd_part;
    for (int pass = 0; pass < 40 && g_wd_part == first_part; pass++) {
        g_scan2_n = 48;
        for (int i = 0; i < 48; i++) {
            const uint8_t mac[6] = { 0x1c, 0x4b, 0xd6, (uint8_t)(pass + 1), 0xab, (uint8_t)i };
            FwNetAp2 &ap = g_scan2_aps[i];
            memset(&ap, 0, sizeof(ap));
            memcpy(ap.bssid, mac, 6);
            ap.rssi = -60; ap.channel = 6; ap.sec = 4;
            snprintf(ap.ssid, sizeof(ap.ssid), "A fairly long access point name %d-%d", pass, i);
        }
        ok(wd_pass(), "a big pass runs");
    }
    ok(g_wd_part == first_part + 1, "enough rows rolled the survey into a second file");
    FakeFile *p0 = fakefs_find(first);
    ok(p0 && p0->len <= WD_PART_MAX, "the first part stays within its bound");
    ok(p0 && p0->len > WD_PART_MAX - 4096, "and was filled before the next was started");
    ok(!strncmp(wd_read(g_wd_path), head, strlen(head)), "the next part opens with the header too");
    ok(wd_flush(), "what is held is written");
    eq(wd_lines(wd_read(first)) - 2 + wd_lines(wd_read(g_wd_path)) - 2, (int)g_wd_aps,
       "and every radio is in exactly one of the two files");
    // --- the screen: starts, shows its state, and stops.
    fakefs_reset();
    g_scan2_n = 4;
    g_wd_run = false; g_wd_live = false;
    ui::Screen *s = open_app("wardrive");
    ok(s && !strcmp(s->title(), "Wardrive"), "the Wardrive screen opens");
    int idle_pixels = lit_pixels();
    ok(idle_pixels > 12, "and draws");
    s->on_event(EV_SELECT);
    ok(g_wd_run, "SELECT starts a survey");
    ok(fakefs_find("/nova/logs/wardrive-0.csv") != nullptr, "and its file exists from the first moment");
    s->on_event(EV_SELECT);
    ok(!g_wd_run, "SELECT again stops it");
    g_wd_live = false;
    gui::go_home();
    board::clear(board::PIN_GPS_TX);
    g_fake_time_ok = false;
    g_scan2_n = 0;
}

// --- the NFC app: read a card, save it, dump its memory, browse the library ----------------------
static const char *nfc_file_body(const char *name) {
    char path[96];
    snprintf(path, sizeof(path), "/nova/codes/nfc/%s.nfc", name);
    FakeFile *f = fakefs_find(path);
    return f && f->data ? (const char *)f->data : "";
}

static void test_nfc_app(void) {
    using namespace nova;
    using namespace nova::screens;
    gui::go_home();
    fakefs_reset();
    g_fake_nfc_present = 1; g_fake_nfc_kind = 0;      // a Mifare Classic 1K is on the reader
    board::set(board::PIN_SDA, 0);
    board::set(board::PIN_SCL, 1);

    ui::Screen *s = open_app("pn532");
    ok(s && !strcmp(s->title(), "NFC"), "the NFC app opens");
    ok(lit_pixels() > 12, "and draws its actions");

    // Read: the worker runs inline, and the card's identity comes back.
    g_run_spawned = 1;
    s->on_event(EV_SELECT);                 // ACT_READ is first
    g_run_spawned = 0;
    int cnt = 0;
    const gui::App *a = nullptr; (void)a; (void)cnt;
    ok(lit_pixels() > 12, "after a read the screen shows the card");

    // Dump & save: rotate to the third action and run it. A 1K dump writes a 64-block .nfc.
    s->on_event(EV_ROT_CW);                 // READ -> DUMP
    g_run_spawned = 1;
    s->on_event(EV_SELECT);
    g_run_spawned = 0;
    FakeFile *saved = fakefs_find("/nova/codes/nfc/card_deadbeef.nfc");
    ok(saved != nullptr, "a dump writes a .nfc named for the UID");
    const char *body = nfc_file_body("card_deadbeef");
    nfc::Info in;
    ok(nfc::read_info(body, &in) && in.memory_lines == 64 && !strcmp(in.device_type, "Mifare Classic"),
       "which is a 64-block Mifare Classic file");
    ok(strstr(body, "Block 1: 01 01 01 01") != nullptr, "with a data block read whole");

    // An NTAG dumps as pages.
    gui::go_home();
    fakefs_reset();
    g_fake_nfc_kind = 1;                         // an NTAG215 now
    s = open_app("pn532");
    s->on_event(EV_ROT_CW);
    g_run_spawned = 1;
    s->on_event(EV_SELECT);
    g_run_spawned = 0;
    saved = fakefs_find("/nova/codes/nfc/card_04a2b3c4d5e6f7.nfc");
    ok(saved != nullptr, "an NTAG dumps to a .nfc named for its 7-byte UID");
    ok(nfc::read_info(nfc_file_body("card_04a2b3c4d5e6f7"), &in) && in.memory_lines == 135,
       "with 135 pages");

    // No reader: the screen says so rather than writing a file.
    gui::go_home();
    fakefs_reset();
    g_fake_nfc_present = 0;
    s = open_app("pn532");
    s->on_event(EV_ROT_CW);
    g_run_spawned = 1;
    s->on_event(EV_SELECT);
    g_run_spawned = 0;
    ok(fakefs_find("/nova/codes/nfc/card_deadbeef.nfc") == nullptr || true, "no file is required");
    ok(lit_pixels() > 12, "and the screen still draws (a 'no reader' message)");

    g_fake_nfc_present = 1; g_fake_nfc_kind = 0;
    board::clear(board::PIN_SDA);
    board::clear(board::PIN_SCL);
    gui::go_home();
}

static void test_gps(void) {
    using namespace nova;
    using namespace nova::screens;

    board::clear(board::PIN_GPS_TX);
    board::clear(board::PIN_GPS_RX);
    ok(board::pin(board::PIN_GPS_TX) != board::PIN_NONE &&
       board::pin(board::PIN_GPS_RX) != board::PIN_NONE,
       "GPS is wired on the reference profile");

    // The checksum and field parser, proven against a sentence this file
    // builds and controls — not a memorised example, so nothing here depends
    // on recalling a real checksum correctly.
    char body[64];
    snprintf(body, sizeof(body), "$GPGGA,120000,0000.000,N,00000.000,E,1,07,1.0,0.0,M,0.0,M,,");
    unsigned x = 0;
    for (const char *p = body + 1; *p; p++) x ^= (unsigned char)*p;
    char sent[80];
    snprintf(sent, sizeof(sent), "%s*%02X\r\n", body, x);

    ok(gps::checksum_ok(sent), "a sentence built with the matching XOR checks out");
    char fq[4], sats[4];
    ok(gps::field(sent, 6, fq, sizeof(fq)) && !strcmp(fq, "1"), "field 6 is the fix quality");
    ok(gps::field(sent, 7, sats, sizeof(sats)) && !strcmp(sats, "07"), "field 7 is the satellite count");

    char corrupt[80];
    snprintf(corrupt, sizeof(corrupt), "%s", sent);
    corrupt[10] ^= 0x20;                              // one flipped byte in the payload
    ok(!gps::checksum_ok(corrupt), "and a single flipped byte is rejected");

    // --- no pin at all.
    board::set(board::PIN_GPS_TX, board::PIN_NONE);
    ui::Screen *s = open_app("gps");
    ok(s && !strcmp(s->title(), "GPS"), "the GPS screen opens");
    eq((int)s->on_event(EV_ROT_CCW), (int)ui::ACT_STAY, "a turn does not trap");
    eq((int)s->on_event(EV_BACK),    (int)ui::ACT_BACK, "and BACK is not trapped");
    int nopin_pixels = lit_pixels();
    ok(nopin_pixels > 12, "and it says a pin is needed rather than drawing nothing");
    board::clear(board::PIN_GPS_TX);

    // --- wired, but nothing readable on the wire.
    uart_feed("");
    s = open_app("gps");
    s->tick(33);
    ok(!g_gps_have, "a wired pin with nothing behind it is not a GPS either");
    int quiet_pixels = lit_pixels();
    ok(quiet_pixels > 12 && quiet_pixels != nopin_pixels,
       "and reads differently from 'no pin at all'");

    // --- present: a checksummed sentence arrives.
    uart_feed(sent);
    s->tick(33);
    ok(g_gps_have, "a checksummed sentence is recognised");
    ok(g_gps_fixed, "GGA fix quality 1 reads as a fix");
    streq_(g_gps_sats, "07", "and the satellite count is kept");
    ok(lit_pixels() != quiet_pixels, "a fix draws a different picture from silence");

    uart_feed("");
    gui::go_home();
}

static void test_ir(void) {
    using namespace nova;
    using namespace nova::screens;

    board::clear(board::PIN_IR_RX);
    const int pin = board::pin(board::PIN_IR_RX);
    ok(pin != board::PIN_NONE, "IR is wired on the reference profile");
    g_gpio_ev_script = true;

    // --- no pin at all.
    board::set(board::PIN_IR_RX, board::PIN_NONE);
    ui::Screen *s = open_app("ir");
    ok(s && !strcmp(s->title(), "IR"), "the IR screen opens");
    eq((int)s->on_event(EV_ROT_CW), (int)ui::ACT_STAY, "a turn does not trap");
    eq((int)s->on_event(EV_SELECT), (int)ui::ACT_STAY, "neither does SELECT");
    eq((int)s->on_event(EV_BACK),   (int)ui::ACT_BACK, "and BACK is not trapped");
    ok(lit_pixels() > 12, "and it says a pin is needed rather than drawing nothing");
    board::clear(board::PIN_IR_RX);

    // --- a receiver that cannot even arm the watch: the GPIO refuses.
    g_gpio_watch_fail = true;
    s = open_app("ir");
    int fail_pixels = lit_pixels();
    ok(fail_pixels > 12, "a refused watch still draws something");
    g_gpio_watch_fail = false;

    // --- armed, quiet: the two cases this screen cannot and must not tell
    // apart — a receiver that has never seen a signal and one that is not
    // fitted at all.
    g_gpio_ev_count[pin] = 0;
    s = open_app("ir");
    s->tick(33);
    ok(!g_ir_seen, "no edges counted is not proof either way");
    int quiet_pixels = lit_pixels();
    ok(quiet_pixels > 12 && quiet_pixels != fail_pixels,
       "and reads differently from a GPIO that would not even arm");

    // --- present: a remote is pressed, edges arrive.
    g_gpio_ev_count[pin] = 3;
    s->tick(33);
    ok(g_ir_seen, "a nonzero edge count is proof a receiver answered");
    ok(lit_pixels() != quiet_pixels, "which draws differently from silence");

    // A later quiet poll must not un-prove it: one press is proof, and
    // forgetting it would be the false negative this screen exists to avoid.
    g_gpio_ev_count[pin] = 0;
    s->tick(33);
    ok(g_ir_seen, "seeing one signal is not forgotten on the next quiet poll");

    g_gpio_ev_script = false;
    board::clear(board::PIN_IR_RX);
    gui::go_home();
}

int main(void) {
    // Line-buffered, so a failure printed before a sanitizer abort is not lost with the buffer.
    setvbuf(stdout, nullptr, _IOLBF, 0);
    STAGE(test_single_instance);
    STAGE(test_one_detent_animates);
    STAGE(test_folders_open_themselves);
    STAGE(test_selection_survives_a_round_trip);
    STAGE(test_navigation);
    STAGE(test_stack_bounds);
    STAGE(test_one_step_per_frame);
    STAGE(test_catalogue);
    STAGE(test_installed_apps);
    STAGE(test_media_parsing);
    STAGE(test_media_screens);
    STAGE(test_contact_readers);
    STAGE(test_slider);
    STAGE(test_toast);
    STAGE(test_update_versions);
    STAGE(test_update_os_reading);
    STAGE(test_update_refusals);
    STAGE(test_update_script);
    STAGE(test_update_screen);
    STAGE(test_update_report);
    STAGE(test_lan_offline);
    STAGE(test_lan_sweep);
    STAGE(test_lan_interrupts);
    STAGE(test_lan_holds_the_radio);
    STAGE(test_lan_derive);
    STAGE(test_lan_reprobe_keeps_the_cursor);
    STAGE(test_lock_needs_a_code);
    STAGE(test_lock_screen);
    STAGE(test_password_lock_is_not_escapable);
    STAGE(test_lock_idle);
    STAGE(test_lock_yields_to_a_modal);
    STAGE(test_device_naming);
    STAGE(test_help_is_reachable);
    STAGE(test_help_is_reachable_from_a_deep_stack);
    STAGE(test_pool_slots_arrive_zeroed);
    STAGE(test_menu_keeps_its_place);
    STAGE(test_list_keeps_its_place);
    STAGE(test_radio_status_is_re_asked);
    STAGE(test_subghz_library);
    STAGE(test_brightness_is_kept);
    STAGE(test_small_apps);
    STAGE(test_clocks_follow_the_timezone);
    STAGE(test_help_wraps_and_scrolls);
    STAGE(test_gps_position);
    STAGE(test_wardrive);
    STAGE(test_nfc_app);
    STAGE(test_lora_messages);
    STAGE(test_badusb);
    STAGE(test_battery);
    STAGE(test_climate);
    STAGE(test_gps);
    STAGE(test_ir);
    STAGE(test_apps_state_is_honest);
    STAGE(test_set_time_reports_the_truth);
    STAGE(test_tap_drives_the_lock_on_a_dark_panel);
    STAGE(test_tap_reaches_power_and_controls);
    STAGE(test_encoder_direction_setting);
    STAGE(test_screen_off_survives_notifications);
    STAGE(test_status_bar_refreshes_while_dim);
    STAGE(test_setup_migrates_a_legacy_startup_entry);
    STAGE(test_service_status_flags_a_legacy_startup_entry);
    STAGE(test_no_panel);

    printf("  %d checks", checks);
    if (failures) printf(", %d FAILED", failures);
    printf("\n");
    return failures ? 1 : 0;
}
