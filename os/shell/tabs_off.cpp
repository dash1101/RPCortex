// tabs, in an image built without them (tools/features.py: the Pico and Pico W
// leave them out of their standard images to keep room in the firmware slot).
// The command is still there, so `tabs` says why rather than "unknown command".
#include "command.h"
#include "imagefeatures.h"

static int cmd_tabs(int, char **) { return feature_missing(FEAT_TABS); }

void tabs_register(void) {
    static const Command c{"tabs", "Several shells in this terminal, with a bar of tabs",
                           cmd_tabs, nullptr};
    cmd_register(&c);
}
