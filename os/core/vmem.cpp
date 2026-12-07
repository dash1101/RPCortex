#include "vmem.h"

#include <string.h>

static bool bit(const Vm *vm, uint32_t p) { return vm->map[p >> 3] & (1u << (p & 7)); }
static void set(Vm *vm, uint32_t p, bool on) {
    if (on) vm->map[p >> 3] |= (uint8_t)(1u << (p & 7));
    else    vm->map[p >> 3] &= (uint8_t)~(1u << (p & 7));
}

bool vm_init(Vm *vm, const VmBackend *be, uint32_t bytes, uint8_t *map, VmFrame *frames) {
    memset(vm, 0, sizeof(*vm));
    if (!be || !be->read || !be->write || !map) return false;
    vm->be = *be;
    vm->pages = bytes / VM_PAGE;
    if (!vm->pages) return false;
    vm->map = map;
    memset(map, 0, (vm->pages + 7) / 8);
    vm_attach_frames(vm, frames);
    vm->st.pages_total = vm->pages;
    vm->ok = true;
    return true;
}

void vm_attach_frames(Vm *vm, VmFrame *frames) {
    vm->frames = frames;
    for (uint32_t i = 0; frames && i < VM_FRAMES; i++) {
        frames[i].page = -1; frames[i].dirty = false; frames[i].used = 0;
    }
}

VmFrame *vm_detach_frames(Vm *vm) {
    // Only with no block in use: then every frame is empty (a freed block's
    // pages are dropped from the cache), and nothing can be lost.
    if (vm->st.blocks) return nullptr;
    VmFrame *f = vm->frames;
    vm->frames = nullptr;
    return f;
}

static VmBlock *block(Vm *vm, int h) {
    if (!vm->ok || h < 0 || h >= (int)VM_MAX_BLOCKS || !vm->blocks[h].used) return nullptr;
    return &vm->blocks[h];
}

int vm_alloc(Vm *vm, uint32_t bytes, int owner) {
    if (!vm->ok) return -3;
    if (!bytes) bytes = 1;
    int h = -1;
    for (uint32_t i = 0; i < VM_MAX_BLOCKS; i++) if (!vm->blocks[i].used) { h = (int)i; break; }
    if (h < 0) return -2;
    uint32_t need = (bytes + VM_PAGE - 1) / VM_PAGE;
    // First fit: the lowest run of `need` free pages.
    uint32_t run = 0;
    for (uint32_t p = 0; p < vm->pages; p++) {
        run = bit(vm, p) ? 0 : run + 1;
        if (run == need) {
            uint32_t first = p + 1 - need;
            for (uint32_t q = first; q <= p; q++) set(vm, q, true);
            VmBlock &b = vm->blocks[h];
            b.used = true; b.owner = owner; b.first = first; b.pages = need; b.bytes = bytes;
            vm->st.pages_used += need;
            vm->st.blocks++;
            return h;
        }
    }
    return -1;
}

static void drop_frames(Vm *vm, const VmBlock &b) {
    // A freed block's cached pages are not written back: nobody can read them again.
    for (uint32_t i = 0; vm->frames && i < VM_FRAMES; i++) {
        VmFrame &f = vm->frames[i];
        if (f.page >= (int32_t)b.first && f.page < (int32_t)(b.first + b.pages)) {
            f.page = -1; f.dirty = false;
        }
    }
}

bool vm_free(Vm *vm, int h) {
    VmBlock *b = block(vm, h);
    if (!b) return false;
    drop_frames(vm, *b);
    for (uint32_t q = b->first; q < b->first + b->pages; q++) set(vm, q, false);
    vm->st.pages_used -= b->pages;
    vm->st.blocks--;
    b->used = false;
    return true;
}

uint32_t vm_free_owner(Vm *vm, int owner) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < VM_MAX_BLOCKS; i++)
        if (vm->blocks[i].used && vm->blocks[i].owner == owner && vm_free(vm, (int)i)) n++;
    return n;
}

static bool writeback(Vm *vm, VmFrame &f) {
    if (f.page < 0 || !f.dirty) return true;
    if (!vm->be.write(vm->be.ctx, (uint32_t)f.page * VM_PAGE, f.data, VM_PAGE)) return false;
    f.dirty = false;
    vm->st.writebacks++;
    return true;
}

// The frame holding `page`, reading it in (and writing out whatever it replaces)
// when it is not cached. Null when the backend failed.
static VmFrame *frame_for(Vm *vm, uint32_t page, bool whole_write) {
    vm->tick++;
    for (uint32_t i = 0; i < VM_FRAMES; i++) {
        VmFrame &f = vm->frames[i];
        if (f.page == (int32_t)page) { f.used = vm->tick; vm->st.hits++; return &f; }
    }
    // An empty frame if there is one, else the one used longest ago.
    VmFrame *victim = nullptr;
    for (uint32_t i = 0; i < VM_FRAMES; i++) {
        VmFrame &f = vm->frames[i];
        if (f.page < 0) { victim = &f; break; }
        if (!victim || f.used < victim->used) victim = &f;
    }
    vm->st.misses++;
    if (!writeback(vm, *victim)) return nullptr;
    // A page about to be overwritten whole need not be read first.
    if (!whole_write && !vm->be.read(vm->be.ctx, page * VM_PAGE, victim->data, VM_PAGE)) {
        victim->page = -1;
        return nullptr;
    }
    victim->page = (int32_t)page;
    victim->dirty = false;
    victim->used = vm->tick;
    return victim;
}

static int32_t move(Vm *vm, int h, uint32_t off, uint8_t *in, const uint8_t *out, uint32_t n) {
    VmBlock *b = block(vm, h);
    if (!b || !vm->frames) return -1;
    if (off > b->bytes || n > b->bytes - off) return -1;
    uint32_t done = 0;
    while (done < n) {
        uint32_t at = off + done;
        uint32_t page = b->first + at / VM_PAGE;
        uint32_t po = at % VM_PAGE;
        uint32_t k = VM_PAGE - po;
        if (k > n - done) k = n - done;
        VmFrame *f = frame_for(vm, page, out && po == 0 && k == VM_PAGE);
        if (!f) return -1;
        if (in) memcpy(in + done, f->data + po, k);
        else  { memcpy(f->data + po, out + done, k); f->dirty = true; }
        done += k;
    }
    return (int32_t)n;
}

int32_t vm_read(Vm *vm, int h, uint32_t off, void *buf, uint32_t n) {
    return move(vm, h, off, (uint8_t *)buf, nullptr, n);
}

int32_t vm_write(Vm *vm, int h, uint32_t off, const void *buf, uint32_t n) {
    return move(vm, h, off, nullptr, (const uint8_t *)buf, n);
}

bool vm_flush(Vm *vm) {
    if (!vm->ok) return false;
    bool ok = true;
    for (uint32_t i = 0; vm->frames && i < VM_FRAMES; i++) ok &= writeback(vm, vm->frames[i]);
    return ok;
}

uint32_t vm_block_size(const Vm *vm, int h) {
    if (!vm->ok || h < 0 || h >= (int)VM_MAX_BLOCKS || !vm->blocks[h].used) return 0;
    return vm->blocks[h].bytes;
}

VmStats vm_stats(const Vm *vm) { return vm->st; }
