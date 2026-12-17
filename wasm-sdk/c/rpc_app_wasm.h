/*
 * rpc_app_wasm.h - a native package's source, built as a WebAssembly app.
 *
 * A native package is written against os/include/rpc_app.h: it calls fw_*
 * and registers its commands from app_main. rpc_app_wasm.cpp implements the
 * part of that ABI the WebAssembly import module ("rpc", rpc.h) can carry, so
 * the same source also builds into a .wasm that runs on every board with the
 * runtime, the ESP32-S3 included. tools/pkgwasm.py does the build; the source
 * is not changed for it.
 *
 * What the layer does:
 *
 *   - rpc_main runs app_main(0), which registers the package's commands, then
 *     runs one of them. The app is installed under the package's name. When
 *     argv[1] names another of the package's commands, that one runs with the
 *     rest of the line ("gzip gunzip x.gz", "gzip tar tzf x.tgz", "fileexp
 *     files /home"); otherwise the command named argv[0]; otherwise the first
 *     command registered, with its own name as argv[0].
 *   - fw_printf, snprintf and vsnprintf are one small formatter: %d %i %u %x %X
 *     %o %s %c %p %%, the flags - 0 + space #, a width and a precision (either
 *     can be *), and the hh h l ll z j t lengths. Floating point is not
 *     formatted (no package prints a double through printf); %f %e %g print
 *     the conversion as written.
 *   - fw_malloc and fw_free share out a static arena of RPCW_HEAP_KB kilobytes
 *     (pkgwasm.py passes what the package's RPC_APP_HEAP_KB asks for, else the
 *     native default of 12). The arena is part of the app's data, so the
 *     runtime gives the app exactly the memory it uses: a module that could
 *     grow its memory would be given whole 64 KB pages instead, more than a
 *     Pico has for an app. An app that never calls fw_malloc carries no arena.
 *   - Files, the registry, the time, the full screen and the network map onto
 *     their rpc calls, with the native return conventions (1 on success, 0 on
 *     failure; 0 for a missing file's size). fw_file_copy is streamed through
 *     file_read and file_append.
 *
 * What has no WebAssembly equivalent returns what the native ABI documents for
 * failure, so the package prints its own message:
 *
 *   - fw_shell_run: -1, with "not available to a WebAssembly app" in the
 *     capture buffer. One line is answered: "pwd" gives ".", and the runtime
 *     takes every relative path from the shell's working directory itself.
 *   - fw_reboot prints that a WebAssembly app cannot restart the board and
 *     ends the app with status 1.
 *   - fw_net_connected answers 1, so a failed fetch is reported as the
 *     request's failure rather than as no network (the runtime's http_get
 *     goes through the network bridge when there is no Wi-Fi).
 *   - fw_progress (a crash checkpoint) does nothing.
 *
 * Settings are the app's own: the runtime keeps them as Wasm.<app>.<key>, so a
 * package built both ways does not share them between its two builds.
 *
 * __wasm__ is defined when a source is built this way, for the rare part of a
 * package that has to behave differently (backup refuses a restore it could
 * not finish with a reboot).
 */
#ifndef RPC_APP_WASM_H
#define RPC_APP_WASM_H

/* The fw_malloc arena, in KB. */
#ifndef RPCW_HEAP_KB
#define RPCW_HEAP_KB 12
#endif

/* The command line: at most this many arguments, this many bytes in all. */
#define RPCW_ARGS_MAX   32
#define RPCW_ARGS_BYTES 1024

/* Commands a package may register (rpc_register_command). */
#define RPCW_CMDS_MAX   8

#endif /* RPC_APP_WASM_H */
