/*
 * The WAMR platform layer for RPCortex (BH_PLATFORM_RPC).
 *
 * WAMR asks every platform for a header of this name. This one describes a
 * system with no threads, no files and no virtual memory as far as the runtime
 * is concerned: everything it allocates comes from one pool the wasm package
 * hands it (Alloc_With_Pool), and everything it does to the outside world goes
 * through the import layer (imports.cpp), never through these functions.
 *
 * It is included both when the runtime is a package (os/apps/wasm, the fw_*
 * calls resolved by the loader) and when it is built into the firmware (the
 * ESP32-S3, which cannot load ARM packages), and has to suit both.
 */
#ifndef _PLATFORM_INTERNAL_H
#define _PLATFORM_INTERNAL_H

#include <stdint.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <errno.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef BH_PLATFORM_RPC
#define BH_PLATFORM_RPC
#endif

#define BH_APPLET_PRESERVED_STACK_SIZE (2 * 1024)
#define BH_THREAD_DEFAULT_PRIORITY 0

/* One wasm app runs at a time (wasm.cpp refuses a second), and the runtime is
 * built without its thread manager, so none of these ever wait on anything. */
typedef int korp_tid;
typedef int korp_mutex;
typedef int korp_cond;
typedef int korp_thread;
typedef int korp_sem;
typedef struct { int dummy; } korp_rwlock;
#define OS_THREAD_MUTEX_INITIALIZER 0

/* No files through the platform: WASI is not built. */
typedef int os_file_handle;
typedef void *os_dir_stream;
typedef int os_raw_file_handle;
typedef int os_poll_file_handle;
typedef unsigned int os_nfds_t;
typedef int os_timespec;

static inline os_file_handle
os_get_invalid_handle(void)
{
    return -1;
}

/* WAMR rounds an app's linear memory up to this. Small, because there is no
 * MMU to page anything and every byte of an app's memory is real RAM. */
static inline int
os_getpagesize(void)
{
    return 64;
}

/* The math the interpreter's float opcodes call, from WAMR's own copy of
 * FreeBSD's msun (core/shared/platform/common/math/math.c). A package cannot
 * reach the firmware's libm: it is not in the ABI. */
double sqrt(double x);
double floor(double x);
double ceil(double x);
double fmin(double x, double y);
double fmax(double x, double y);
double rint(double x);
double fabs(double x);
double trunc(double x);
float sqrtf(float x);
float floorf(float x);
float ceilf(float x);
float fminf(float x, float y);
float fmaxf(float x, float y);
float rintf(float x);
float fabsf(float x);
float truncf(float x);
int signbit(double x);
int isnan(double x);

/* Where the native stack of the task running the interpreter ends, for
 * WAMR's own native-stack check (wasmrt.cpp sets it before each run). */
void rpcw_set_stack_boundary(uint8_t *boundary);

#ifdef __cplusplus
}
#endif

#endif /* _PLATFORM_INTERNAL_H */
