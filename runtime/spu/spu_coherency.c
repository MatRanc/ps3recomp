/*
 * ps3recomp - PPU <-> SPU lock-line coherence
 *
 * See spu_coherency.h for what this is for. The state here is deliberately
 * plain: a bit per 128-byte line, a small table of the SPU contexts that have
 * ever reserved one, and the lock-line spinlock. Everything that WRITES it runs
 * with the lock-line lock held (the SPU's GETLLAR, the PPU's coherent store),
 * so the read-modify-write on a shared bitmap byte is serialized. Only
 * spu_coh_is_reserved reads without the lock, which is the entire point: it is
 * on every PPU store. The one other unlocked path is a GETLLAR that re-reserves
 * a marked line (spu_coh_reserve_fast); its ordering argument is there.
 */

#include <stdlib.h>
#include "spu_coherency.h"
#include "spu_coh_bitmap.h"

#include <stdint.h>
#include <stdio.h>
#include "ps3emu/log_first.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ===========================================================================
 * The lock-line lock
 *
 * Moved here from spu_channels.c, where it was a file-static and so could
 * serialize SPU against SPU but not SPU against PPU -- which left the PPU free
 * to write a line in the middle of a PUTLLC's compare-and-commit. Same
 * exclusion semantics, now shared. MSVC uses a bounded polite spin loop;
 * POSIX spins briefly and then parks on a mutex (see below).
 * ===========================================================================*/
#if defined(_MSC_VER)
#include <intrin.h>
#include <windows.h>   /* SwitchToThread */
static volatile long g_lockline = 0;
/* Test-and-test-and-set: spin on a plain read (no cache-line ping-pong) with a
 * pause, and yield after a long wait. The bare exchange loop let GH3's four
 * idle job-policy pollers saturate the line and delay every other SPU atomic
 * -- FMOD's mixer task among them, 25-40 ms at a time. */
void spu_lockline_lock(void)
{
    unsigned spins = 0;
    while (_InterlockedExchange(&g_lockline, 1)) {
        do {
            _mm_pause();
            if (++spins >= 4096) { spins = 0; SwitchToThread(); }
        } while (g_lockline);
    }
}
void spu_lockline_unlock(void) { _InterlockedExchange(&g_lockline, 0); }
#elif defined(_WIN32)
/* Non-MSVC Windows keeps the plain spin, without a pthread dependency. */
#include <stdatomic.h>
static atomic_flag g_lockline = ATOMIC_FLAG_INIT;
void spu_lockline_lock(void)   { while (atomic_flag_test_and_set_explicit(&g_lockline, memory_order_acquire)) { } }
void spu_lockline_unlock(void) { atomic_flag_clear_explicit(&g_lockline, memory_order_release); }
#else
#include <pthread.h>
#include <time.h>
/* Every SPU reservation and every PPU coherent store takes this one lock, so
 * it is acquired very often and held very briefly (a line copy and a short
 * list walk). But its owner is an ordinary host thread: with more guest
 * threads than cores it can be preempted while holding the lock, and a bare
 * test-and-set loop then keeps every waiter spinning on a full core -- the
 * cores the owner needs to run again -- for the rest of its time slice.
 *
 * So: retry for up to 20 us, with exponentially spaced attempts so the
 * waiters do not keep pulling the lock's cache line away from its owner, and
 * then park on the mutex. A running owner releases well inside the spin; a
 * preempted one no longer costs the waiters their cores. The mutex keeps the
 * same non-recursive exclusion and acquire/release publication. */
static pthread_mutex_t g_lockline = PTHREAD_MUTEX_INITIALIZER;
static inline uint64_t spu_lockline_now_ns(void)
{
#if defined(__APPLE__)
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
#endif
}
static inline void spu_lockline_relax(void)
{
#if defined(__aarch64__)
    __asm__ __volatile__("yield");
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#endif
}
void spu_lockline_lock(void)
{
    if (__builtin_expect(!pthread_mutex_trylock(&g_lockline), 1)) return;
    /* Brief polite spin before touching clock_gettime (most holds are <200 ns). */
    for (unsigned backoff = 16; backoff <= 128u; backoff *= 2u) {
        for (unsigned i = 0; i < backoff; ++i) spu_lockline_relax();
        if (!pthread_mutex_trylock(&g_lockline)) return;
    }
    const uint64_t give_up = spu_lockline_now_ns() + 20000u;
    for (unsigned backoff = 256;; backoff = backoff < 1024u ? backoff * 2u : backoff) {
        for (unsigned i = 0; i < backoff; ++i) spu_lockline_relax();
        if (!pthread_mutex_trylock(&g_lockline)) return;
        if (spu_lockline_now_ns() >= give_up) break;
    }
    if (pthread_mutex_lock(&g_lockline)) abort();
}
void spu_lockline_unlock(void) { if (pthread_mutex_unlock(&g_lockline)) abort(); }
#endif

/* ===========================================================================
 * The reserved-line bitmap
 *
 * One bit per 128-byte line over the whole 32-bit guest address space: 4 MiB of
 * zero-initialized BSS, of which only the pages around addresses an SPU has
 * actually reserved are ever touched. The reference implementation scopes its
 * bitmap to the one window a single title's SPURS structures live in; this
 * runtime hands out guest memory from several disjoint regions (the ELF image,
 * the sys_memory window at 0x40000000, the raw-SPU local-store windows), and a
 * line outside a hardcoded window would be silently non-coherent, which is the
 * failure this whole file exists to remove.
 * ===========================================================================*/
#define SPU_COH_LINES       (1u << (32 - SPU_COH_LINE_SHIFT))   /* 2^25 lines */
#define SPU_COH_BITMAP_SZ   (SPU_COH_LINES / 8)                 /* 4 MiB */

static unsigned char s_coh_bitmap[SPU_COH_BITMAP_SZ];

/* g_spu_coh_bits (spu_coh_bitmap.h) stays NULL until the first GETLLAR
 * anywhere. That keeps the PPU fast path off the bitmap entirely for a title
 * that runs no SPU code, and keeps every existing test that stores through
 * vm_write* paying one compare against a hot global. Written under the lock;
 * read unlocked, where a stale NULL costs at most one missed event on the very
 * first reservation of the run. */

/* Every live virtual context may retain a reservation between scheduling
 * quanta; physical SPU count is not a bound on this set. All writes are under
 * the lock-line lock. The first SPU_COH_FAST_SLOTS contexts sit in a flat
 * contiguous array (no heap pointer-chasing in spu_coh_notify_write and O(1)
 * lookup via ctx->coh_listed = slot + 1); any excess spills to s_coh_ctxs. */
#define SPU_COH_FAST_SLOTS 256
typedef struct spu_coh_slot {
    spu_context* ctx;
    uint32_t held_line;
    int has_held;
} spu_coh_slot;
static spu_coh_slot s_coh_slots[SPU_COH_FAST_SLOTS];
static int s_coh_slot_hi = 0;

typedef struct spu_coh_entry {
    spu_context* ctx;
    uint32_t held_line;
    int has_held;
    struct spu_coh_entry* next;
} spu_coh_entry;
static spu_coh_entry* s_coh_ctxs;
static spu_coh_watch* s_coh_watches;

/* Per-line holder refcounts (all access under g_lockline). When the last
 * holder of a 128-byte line drops it, its bit in s_coh_bitmap is cleared so
 * subsequent PPU stores to that line skip spu_lockline_lock and the fence. */
typedef struct {
    uint32_t line;
    uint32_t count;
    uint8_t state;   /* 0 empty, 1 occupied, 2 tombstone */
} spu_coh_hold_slot;

static spu_coh_hold_slot* s_hold_tab = NULL;
static size_t s_hold_cap = 0;
static size_t s_hold_live = 0;
static size_t s_hold_fill = 0;   /* occupied + tombstones */

static void coh_hold_rehash(size_t new_cap)
{
    spu_coh_hold_slot* nt = (spu_coh_hold_slot*)calloc(new_cap, sizeof(*nt));
    if (!nt) abort();
    const size_t mask = new_cap - 1;
    for (size_t i = 0; i < s_hold_cap; i++) {
        if (s_hold_tab[i].state != 1) continue;
        size_t j = (s_hold_tab[i].line * 0x9E3779B1u) & mask;
        while (nt[j].state == 1) j = (j + 1) & mask;
        nt[j] = s_hold_tab[i];
    }
    free(s_hold_tab);
    s_hold_tab = nt;
    s_hold_cap = new_cap;
    s_hold_fill = s_hold_live;
}

static void coh_hold_inc(uint32_t line)
{
    if (!s_hold_tab || (s_hold_fill + 1) * 10 >= s_hold_cap * 7)
        coh_hold_rehash(s_hold_cap ? (s_hold_live * 2 >= s_hold_cap ? s_hold_cap * 2 : s_hold_cap) : 1024u);
    const size_t mask = s_hold_cap - 1;
    size_t j = (line * 0x9E3779B1u) & mask;
    size_t tomb = (size_t)-1;
    for (;;) {
        spu_coh_hold_slot* s = &s_hold_tab[j];
        if (s->state == 0) {
            const size_t dst = (tomb != (size_t)-1) ? tomb : j;
            if (tomb == (size_t)-1) s_hold_fill++;
            s_hold_live++;
            s_hold_tab[dst].line = line;
            s_hold_tab[dst].count = 1;
            s_hold_tab[dst].state = 1;
            s_coh_bitmap[line >> 3] |= (unsigned char)(1u << (line & 7));
            return;
        }
        if (s->state == 1 && s->line == line) {
            s->count++;
            return;
        }
        if (s->state == 2 && tomb == (size_t)-1) tomb = j;
        j = (j + 1) & mask;
    }
}

static void coh_hold_dec(uint32_t line)
{
    if (!s_hold_tab) return;
    const size_t mask = s_hold_cap - 1;
    size_t j = (line * 0x9E3779B1u) & mask;
    for (size_t n = 0; n < s_hold_cap; n++, j = (j + 1) & mask) {
        spu_coh_hold_slot* s = &s_hold_tab[j];
        if (s->state == 0) return;
        if (s->state == 1 && s->line == line) {
            if (--s->count == 0) {
                s->state = 2;
                s_hold_live--;
                s_coh_bitmap[line >> 3] &= (unsigned char)~(1u << (line & 7));
            }
            return;
        }
    }
}

unsigned long g_spu_lr_raise = 0;

void spu_coh_reserve(spu_context* ctx, uint32_t ea)
{
    uint32_t line = ea >> SPU_COH_LINE_SHIFT;
    if (!g_spu_coh_bits)
        g_spu_coh_bits = s_coh_bitmap;

    if (!ctx) {
        coh_hold_inc(line);
        return;
    }

    int listed = __atomic_load_n(&ctx->coh_listed, __ATOMIC_RELAXED);
    if (listed > 0 && listed <= SPU_COH_FAST_SLOTS && s_coh_slots[listed - 1].ctx == ctx) {
        spu_coh_slot* s = &s_coh_slots[listed - 1];
        if (!s->has_held || s->held_line != line) {
            if (s->has_held) coh_hold_dec(s->held_line);
            coh_hold_inc(line);
            __atomic_store_n(&s->held_line, line, __ATOMIC_RELAXED);
            __atomic_store_n(&s->has_held, 1, __ATOMIC_RELEASE);
        }
        return;
    }

    int free_idx = -1;
    for (int i = 0; i < s_coh_slot_hi; i++) {
        if (s_coh_slots[i].ctx == ctx) {
            spu_coh_slot* s = &s_coh_slots[i];
            if (!s->has_held || s->held_line != line) {
                if (s->has_held) coh_hold_dec(s->held_line);
                coh_hold_inc(line);
                __atomic_store_n(&s->held_line, line, __ATOMIC_RELAXED);
                __atomic_store_n(&s->has_held, 1, __ATOMIC_RELEASE);
            }
            __atomic_store_n(&ctx->coh_listed, i + 1, __ATOMIC_RELEASE);
            return;
        }
        if (free_idx < 0 && !s_coh_slots[i].ctx) free_idx = i;
    }
    if (free_idx < 0 && s_coh_slot_hi < SPU_COH_FAST_SLOTS)
        free_idx = s_coh_slot_hi++;
    if (free_idx >= 0) {
        spu_coh_slot* s = &s_coh_slots[free_idx];
        s->ctx = ctx;
        coh_hold_inc(line);
        __atomic_store_n(&s->held_line, line, __ATOMIC_RELAXED);
        __atomic_store_n(&s->has_held, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&ctx->coh_listed, free_idx + 1, __ATOMIC_RELEASE);
        return;
    }

    spu_coh_entry* entry = NULL;
    for (spu_coh_entry* e = s_coh_ctxs; e; e = e->next)
        if (e->ctx == ctx) { entry = e; break; }
    if (!entry) {
        entry = (spu_coh_entry*)malloc(sizeof(*entry));
        if (!entry) {
            fprintf(stderr, "[spu-coh] cannot register reservation holder %p\n", (void*)ctx);
            fflush(stderr);
            abort(); /* A missed holder loses invalidation events, including ABA. */
        }
        entry->ctx = ctx;
        entry->held_line = 0;
        entry->has_held = 0;
        entry->next = s_coh_ctxs;
        s_coh_ctxs = entry;
    }
    if (!entry->has_held || entry->held_line != line) {
        if (entry->has_held) coh_hold_dec(entry->held_line);
        coh_hold_inc(line);
        entry->held_line = line;
        entry->has_held = 1;
    }
    __atomic_store_n(&ctx->coh_listed, SPU_COH_FAST_SLOTS + 1, __ATOMIC_RELAXED);
}

void spu_coh_watch_add(spu_coh_watch* watch, uint32_t ea,
                       void (*wake)(void*), void* opaque)
{
    /* Arming the existing bitmap makes PPU stores/CAS and MFC writes use
     * the same serialized commit/notify path as SPU reservations. */
    spu_coh_reserve(NULL, ea);
    watch->line = ea & ~127u;
    watch->wake = wake;
    watch->opaque = opaque;
    watch->next = s_coh_watches;
    s_coh_watches = watch;
}

void spu_coh_watch_remove(spu_coh_watch* watch)
{
    for (spu_coh_watch** link = &s_coh_watches; *link; link = &(*link)->next) {
        if (*link != watch) continue;
        *link = watch->next;
        coh_hold_dec(watch->line >> SPU_COH_LINE_SHIFT);
        watch->next = NULL;
        return;
    }
}

static void spu_coh_wake_watches(uint32_t line)
{
    for (spu_coh_watch* w = s_coh_watches; w; w = w->next)
        if (w->line == line) w->wake(w->opaque);
}

/* Drop a context from the reserving set.
 *
 * There was no way to do this, and the contexts that most need it are
 * TRANSIENT: spu_run_lifted_job_abi runs each job on a STACK-LOCAL
 * spu_context, which registered itself here on its first reservation and then
 * returned. The entry outlived the object, so spu_coh_notify_write walked a
 * dangling pointer -- reading resv_valid, writing event_status and calling
 * spu_ch_wake on reclaimed stack. Undefined behaviour, and observable: Guitar
 * Hero III showed THREE live-looking contexts for one dispatch, stealing each
 * other`s reservations, with every PUTLLC failing "no reservation". */
void spu_coh_unregister(spu_context* ctx)
{
    if (!ctx) return;
    /* Under the lock-line lock, which every walker of s_coh_slots/s_coh_ctxs holds: a
     * notifier that loaded this pointer just before removal would
     * otherwise go on dereferencing it after the job returned and its stack
     * (or its whole async thread) was gone. GH3 at -O2 crashed that way in
     * spu_coh_notify_write, reading a freed thread stack. */
    spu_lockline_lock();
    int listed = __atomic_load_n(&ctx->coh_listed, __ATOMIC_RELAXED);
    int removed = 0;
    if (listed > 0 && listed <= SPU_COH_FAST_SLOTS && s_coh_slots[listed - 1].ctx == ctx) {
        spu_coh_slot* s = &s_coh_slots[listed - 1];
        if (s->has_held) coh_hold_dec(s->held_line);
        __atomic_store_n(&s->has_held, 0, __ATOMIC_RELAXED);
        s->ctx = NULL;
        while (s_coh_slot_hi > 0 && !s_coh_slots[s_coh_slot_hi - 1].ctx) s_coh_slot_hi--;
        removed = 1;
    }
    if (!removed) {
        for (int i = 0; i < s_coh_slot_hi; i++) {
            if (s_coh_slots[i].ctx != ctx) continue;
            if (s_coh_slots[i].has_held) coh_hold_dec(s_coh_slots[i].held_line);
            __atomic_store_n(&s_coh_slots[i].has_held, 0, __ATOMIC_RELAXED);
            s_coh_slots[i].ctx = NULL;
            while (s_coh_slot_hi > 0 && !s_coh_slots[s_coh_slot_hi - 1].ctx) s_coh_slot_hi--;
            removed = 1;
            break;
        }
    }
    if (!removed) {
        for (spu_coh_entry** link = &s_coh_ctxs; *link; link = &(*link)->next) {
            if ((*link)->ctx != ctx) continue;
            spu_coh_entry* entry = *link;
            *link = entry->next;
            if (entry->has_held) coh_hold_dec(entry->held_line);
            free(entry);
            break;
        }
    }
    __atomic_store_n(&ctx->coh_listed, 0, __ATOMIC_RELAXED);
    spu_lockline_unlock();
}

void spu_coh_forget_range(uintptr_t lo, uintptr_t hi)
{
    spu_lockline_lock();
    for (int i = 0; i < s_coh_slot_hi; i++) {
        spu_context* ctx = s_coh_slots[i].ctx;
        if (!ctx) continue;
        uintptr_t c = (uintptr_t)ctx;
        if (c >= lo && c < hi) {
            static int _n = 0;
            if (PS3_LOG_FIRST(_n, 16))
                fprintf(stderr, "[spu-coh] leaked ctx %p (img=%d) dropped at thread exit\n",
                        (void*)c, ctx->image_id);
            if (s_coh_slots[i].has_held) coh_hold_dec(s_coh_slots[i].held_line);
            __atomic_store_n(&s_coh_slots[i].has_held, 0, __ATOMIC_RELAXED);
            s_coh_slots[i].ctx = NULL;
        }
    }
    while (s_coh_slot_hi > 0 && !s_coh_slots[s_coh_slot_hi - 1].ctx) s_coh_slot_hi--;
    for (spu_coh_entry** link = &s_coh_ctxs; *link;) {
        spu_coh_entry* entry = *link;
        uintptr_t c = (uintptr_t)entry->ctx;
        if (c >= lo && c < hi) {
            static int _n = 0;
            if (PS3_LOG_FIRST(_n, 16))
                fprintf(stderr, "[spu-coh] leaked ctx %p (img=%d) dropped at thread exit\n",
                        (void*)c, entry->ctx->image_id);
            *link = entry->next;
            if (entry->has_held) coh_hold_dec(entry->held_line);
            free(entry);
        } else {
            link = &entry->next;
        }
    }
    spu_lockline_unlock();
}

int spu_coh_is_reserved(uint32_t addr)
{
    return spu_coh_line_reserved(addr);
}

/* A DMA PUT is issued BY an SPU, and hardware does not take that SPU's own
 * reservation away for its own MFC write -- the MFC is part of the same SPE.
 * Our notify had no way to say "everyone but me", so an SPU that reserved a
 * line and then DMA'd a buffer overlapping it killed its own reservation and
 * its next PUTLLC could never succeed. Guitar Hero III's job policy module
 * livelocks exactly there: 16 million atomic ops on one line, every PUTLLC
 * failing for "no reservation", 600k of them self-inflicted.
 *
 * The PUTLLC path already guards this case by dropping its own reservation
 * before notifying; this gives the DMA path the same ability. */
/* ppu_loader.cpp, when linked. The loader is compiled per game, so the host,
 * the fixtures and any build without it have no PPU reservations to break.
 * POSIX: a weak no-op definition the loader's overrides (a weak undefined
 * reference is not enough: ld64 only lets those stay unresolved for dylib
 * symbols). link.exe/lld-link: the linker's own default (see ppu_gcm_pump in
 * ppu_loader.cpp). */
#if defined(_MSC_VER)
void ppu_resv_break_line(uint32_t ea);
void ppu_resv_break_line_absent(uint32_t ea) { (void)ea; }
#pragma comment(linker, "/alternatename:ppu_resv_break_line=ppu_resv_break_line_absent")
#else
__attribute__((weak)) void ppu_resv_break_line(uint32_t ea) { (void)ea; }
#endif

/* ===========================================================================
 * GETLLAR without the lock-line lock
 *
 * Every SPURS policy module polls its workload lines with GETLLAR, so taking
 * the one global lock for each poll serialized every SPU on a 128-byte copy.
 * A poll is almost always a context that already holds a node in s_coh_ctxs
 * re-reading a line that is already marked, and for that case the lock buys
 * nothing the reservation itself does not:
 *
 *   reader (spu_coh_reserve_fast + caller)    writer (any notifier caller)
 *     resv_valid = 0, resv_ea = ea,             store the new line data
 *     resv_valid = 1                            spu_coh_writer_fence()
 *     seq_cst fence                             load resv_valid / resv_ea
 *     copy the line                             if they cover the line:
 *                                                 LR, resv_valid = 0
 *
 * This is the store-buffering (Dekker) shape: with a seq_cst fence between the
 * store and the load on both sides, the two fences are ordered, so at least
 * one side sees the other. Either the reader's copy already holds the write
 * (an ordinary GETLLAR after the store), or the writer sees the reservation
 * and ends it -- the reader may then hold a stale or torn copy, but its
 * PUTLLC fails and it has SPU_EVENT_LR, exactly as for a write landing just
 * after a locked GETLLAR. A writer that loads stale resv_valid/resv_ea is one
 * whose fence came first, so the copy already holds its data; at worst it
 * ends the new reservation spuriously. What the reader gives up is a copy
 * atomic against a writer's multi-store critical section, but such a copy is
 * always followed by that writer's notify, so the reservation is ended.
 *
 * Two preconditions keep every writer of the line on that right-hand side:
 *  - the line is already marked. Marks are never cleared, so every store path
 *    that checks spu_coh_is_reserved takes the notifier for this line.
 *  - ctx is already in s_coh_ctxs (coh_listed). The node was linked under the
 *    lock by an earlier GETLLAR of this same thread, so any writer whose
 *    critical section could overlap this read walks past it.
 * Anything else takes the lock and spu_coh_reserve as before.
 *
 * Writers still hold the lock-line lock, so they stay serialized with each
 * other and with PUTLLC's compare-and-commit; only the reader stopped
 * waiting. resv_valid and resv_ea are accessed atomically on both sides of
 * the race; everything else about a reservation is still only touched by the
 * owning thread or under the lock.
 * ===========================================================================*/
static inline void spu_coh_writer_fence(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }

static inline int spu_coh_holds(const spu_context* c, uint32_t line)
{
    return __atomic_load_n(&c->resv_valid, __ATOMIC_RELAXED) &&
           (__atomic_load_n(&c->resv_ea, __ATOMIC_RELAXED) & ~127u) == line;
}

int spu_coh_reserve_fast(spu_context* ctx, uint32_t ea)
{
    if (!ctx) return 0;
    const int listed = __atomic_load_n(&ctx->coh_listed, __ATOMIC_RELAXED);
    if (!listed || !spu_coh_is_reserved(ea)) return 0;
    const uint32_t line = ea & ~127u;
    const int v = __atomic_load_n(&ctx->resv_valid, __ATOMIC_ACQUIRE);
    int ok = v && (__atomic_load_n(&ctx->resv_ea, __ATOMIC_RELAXED) & ~127u) == line;
    if (!ok && !v && listed > 0 && listed <= SPU_COH_FAST_SLOTS) {
        /* Reservation was consumed by our own PUTLLC (resv_valid == 0), so no
         * peer notify can clear has_held while resv_valid == 0. Because any
         * prior peer notify cleared has_held BEFORE release-storing
         * resv_valid = 0, seeing has_held == 1 after acquire-loading v == 0
         * guarantees our line refcount is still >= 1 and the bitmap bit stays set. */
        const spu_coh_slot* s = &s_coh_slots[listed - 1];
        if (__atomic_load_n(&s->has_held, __ATOMIC_RELAXED) &&
            __atomic_load_n(&s->held_line, __ATOMIC_RELAXED) == (ea >> SPU_COH_LINE_SHIFT))
            ok = 1;
    }
    if (!ok) return 0;
    /* Retire any older reservation before retargeting it. The fence is what
     * the argument above rests on. */
    __atomic_store_n(&ctx->resv_valid, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&ctx->resv_ea, ea, __ATOMIC_RELAXED);
    __atomic_store_n(&ctx->resv_valid, 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return 1;
}

void spu_coh_notify_write_except(uint32_t ea, const void* self)
{
    uint32_t line = ea & ~127u;
    uint32_t line_idx = ea >> SPU_COH_LINE_SHIFT;
    ppu_resv_break_line(ea);
    spu_coh_writer_fence();
    if (s_coh_watches) spu_coh_wake_watches(line);
    for (int i = 0; i < s_coh_slot_hi; i++) {
        spu_context* c = s_coh_slots[i].ctx;
        if (!c || (const void*)c == self) continue;
        if (spu_coh_holds(c, line)) {
            SPU_EVENT_SET(c, SPU_EVENT_LR);
            if (s_coh_slots[i].has_held && s_coh_slots[i].held_line == line_idx) {
                __atomic_store_n(&s_coh_slots[i].has_held, 0, __ATOMIC_RELAXED);
                coh_hold_dec(line_idx);
            }
            __atomic_store_n(&c->resv_valid, 0, __ATOMIC_RELEASE);
            g_spu_lr_raise++;
            spu_ch_wake(c);
        }
    }
    for (spu_coh_entry* entry = s_coh_ctxs; entry; entry = entry->next) {
        spu_context* c = entry->ctx;
        if (!c || (const void*)c == self) continue;
        if (spu_coh_holds(c, line)) {
            SPU_EVENT_SET(c, SPU_EVENT_LR);
            if (entry->has_held && entry->held_line == line_idx) {
                coh_hold_dec(line_idx);
                entry->has_held = 0;
            }
            __atomic_store_n(&c->resv_valid, 0, __ATOMIC_RELEASE);
            g_spu_lr_raise++;
            spu_ch_wake(c);
        }
    }
}

void spu_coh_notify_write(uint32_t ea)
{
    uint32_t line = ea & ~127u;
    uint32_t line_idx = ea >> SPU_COH_LINE_SHIFT;
    ppu_resv_break_line(ea);
    spu_coh_writer_fence();
    if (s_coh_watches) spu_coh_wake_watches(line);
    for (int i = 0; i < s_coh_slot_hi; i++) {
        spu_context* c = s_coh_slots[i].ctx;
        if (!c) continue;
        if (spu_coh_holds(c, line)) {
            SPU_EVENT_SET(c, SPU_EVENT_LR);
            if (s_coh_slots[i].has_held && s_coh_slots[i].held_line == line_idx) {
                __atomic_store_n(&s_coh_slots[i].has_held, 0, __ATOMIC_RELAXED);
                coh_hold_dec(line_idx);
            }
            __atomic_store_n(&c->resv_valid, 0, __ATOMIC_RELEASE);   /* reservation lost, PUTLLC must fail */
            { static int s_w = -1;
              if (s_w < 0) s_w = getenv("SPU_PUTLLC_WHY") ? 1 : 0;
              if (s_w) { static unsigned long long n;
                  if ((++n % 200000) == 1)
                      fprintf(stderr, "[resv-lost] %llu: line 0x%08X taken from img=%d ctx=%p\n",
                              n, line, c->image_id, (void*)c); } }
            g_spu_lr_raise++;
            spu_ch_wake(c);
        }
    }
    for (spu_coh_entry* entry = s_coh_ctxs; entry; entry = entry->next) {
        spu_context* c = entry->ctx;
        if (!c) continue;
        if (spu_coh_holds(c, line)) {
            SPU_EVENT_SET(c, SPU_EVENT_LR);
            if (entry->has_held && entry->held_line == line_idx) {
                coh_hold_dec(line_idx);
                entry->has_held = 0;
            }
            __atomic_store_n(&c->resv_valid, 0, __ATOMIC_RELEASE);
            g_spu_lr_raise++;
            spu_ch_wake(c);
        }
    }
}

#ifdef __cplusplus
}
#endif
