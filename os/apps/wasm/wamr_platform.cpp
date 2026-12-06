/*
 * The functions WAMR's platform API asks for, on RPCortex.
 *
 * Deliberately thin. The runtime's memory is a pool (Alloc_With_Pool), so
 * os_malloc is only WAMR's fallback and has nothing behind it; there are no
 * threads, so the mutexes are counters nobody waits on; and printing goes to
 * the console through fw_printf with the text as an argument, never as the
 * format.
 */
#include "platform_api_vmcore.h"
#include "platform_api_extension.h"
#include "rpc_app.h"
#include "wasm_export.h"
#include <string.h>

int
bh_platform_init(void)
{
    return 0;
}

void
bh_platform_destroy(void)
{
}

/* Everything the runtime allocates comes from the pool wasmrt.cpp gives it.
 * A request that reaches here is a request the pool was meant to serve. */
void *
os_malloc(unsigned size)
{
    (void)size;
    return NULL;
}

void *
os_realloc(void *ptr, unsigned size)
{
    (void)ptr;
    (void)size;
    return NULL;
}

void
os_free(void *ptr)
{
    (void)ptr;
}

int
os_printf(const char *format, ...)
{
    /* Only reached from WAMR's diagnostics, which are compiled out
     * (WASM_ENABLE_LOG=0); the format is WAMR's own. Printed as text, not
     * expanded: there is no vsnprintf in the package ABI. */
    if (format)
        fw_printf("%s", format);
    return 0;
}

int
os_vprintf(const char *format, va_list ap)
{
    (void)ap;
    return os_printf("%s", format);
}

uint64
os_time_get_boot_us(void)
{
    return (uint64)fw_micros();
}

uint64
os_time_thread_cputime_us(void)
{
    return (uint64)fw_micros();
}

korp_tid
os_self_thread(void)
{
    return (korp_tid)fw_task_self();
}

static uint8_t *g_stack_boundary;

void
rpcw_set_stack_boundary(uint8_t *boundary)
{
    g_stack_boundary = boundary;
}

uint8 *
os_thread_get_stack_boundary(void)
{
    return g_stack_boundary;
}

void
os_thread_jit_write_protect_np(bool enabled)
{
    (void)enabled;
}

int
os_mutex_init(korp_mutex *mutex)
{
    *mutex = 0;
    return BHT_OK;
}

int
os_mutex_destroy(korp_mutex *mutex)
{
    (void)mutex;
    return BHT_OK;
}

int
os_mutex_lock(korp_mutex *mutex)
{
    (void)mutex;
    return BHT_OK;
}

int
os_mutex_unlock(korp_mutex *mutex)
{
    (void)mutex;
    return BHT_OK;
}

/* No virtual memory. WAMR asks for an app's linear memory through these
 * (with WASM_DISABLE_HW_BOUND_CHECK it maps exactly the memory's size and
 * checks every access itself), so they are served from the runtime's own
 * allocator, which wasmrt.cpp gives a budget. mmap's memory is zeroed, and a
 * wasm memory must start zeroed, so these zero it too. */
void *
os_mmap(void *hint, size_t size, int prot, int flags, os_file_handle file)
{
    (void)hint;
    (void)prot;
    (void)flags;
    (void)file;
    if (size == 0 || size > 0x7fffffff)
        return NULL;
    void *p = wasm_runtime_malloc((unsigned)size);
    if (p)
        memset(p, 0, size);
    return p;
}

void
os_munmap(void *addr, size_t size)
{
    (void)size;
    if (addr)
        wasm_runtime_free(addr);
}

int
os_mprotect(void *addr, size_t size, int prot)
{
    (void)addr;
    (void)size;
    (void)prot;
    return 0;
}

void *
os_mremap(void *old_addr, size_t old_size, size_t new_size)
{
    if (new_size > 0x7fffffff)
        return NULL;
    void *p = wasm_runtime_realloc(old_addr, (unsigned)new_size);
    if (p && new_size > old_size)
        memset((uint8_t *)p + old_size, 0, new_size - old_size);
    return p;
}

void
os_dcache_flush(void)
{
}

void
os_icache_flush(void *start, size_t len)
{
    (void)start;
    (void)len;
}

/* Odds and ends WAMR's common code refers to. */
extern "C" {

uint64
bh_get_tick_ms(void)
{
    return fw_millis();
}

int
os_dumps_proc_mem_info(char *out, unsigned int size)
{
    if (out && size)
        out[0] = 0;
    return 0;
}

/* WAMR calls a native through this assembly trampoline unless the native is
 * registered "raw". Every import in imports.cpp is raw, so nothing reaches it;
 * it exists for the linker, and does nothing if reached. */
void
invokeNative(void (*fn)(void), uint32 *args, uint32 n)
{
    (void)fn;
    (void)args;
    (void)n;
}

/* Referred to by WAMR's common code for its C API, which is not built. */
void
wasm_trap_delete(void *trap)
{
    (void)trap;
}

}  /* extern "C" */
