// help: the shell's front door (help.cpp).
#ifndef RPC_HELP_H
#define RPC_HELP_H

void help_register(void);

// Print the "Usage:" block help keeps for `name`, the same lines `help <name>`
// shows, so a command's own usage and its help page are one text. False when
// help has no usage for it, so the caller can say something of its own.
bool help_usage(const char *name);

// After an unknown command: "Did you mean 'swap'?" when a command, alias or
// package command is a typo away. Prints nothing when nothing is close.
void help_suggest(const char *word);

#endif  // RPC_HELP_H
