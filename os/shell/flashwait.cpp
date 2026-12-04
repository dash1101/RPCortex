// The OS's side of the storage driver's flash hooks (loader-spike/firmware/
// storage.cpp, guarded()): yield between tries at parking the other core, where a
// task may, and say in the log when a flash write had to wait or was refused.
#include "task.h"
#include "logring.h"

extern "C" bool storage_hook_can_yield(void) {
    // Not while holding a lock that must not be slept on, and not before there is
    // a task to be (the boot mounts the filesystem from main).
    return task_self() > 0 && !task_crit_active();
}

extern "C" void storage_hook_yield(void) { task_sleep_ms(2); }

extern "C" void storage_hook_flash_note(int rc, int tries, bool done) {
    if (done)
        log_addf(LOG_K_WARN, "flash: the other core took %d tries to pause for a write (task %d)", tries, task_self());
    else
        log_addf(LOG_K_ERR, "flash: write refused, the other core did not pause (rc %d after %d tries, task %d)",
                 rc, tries, task_self());
}
