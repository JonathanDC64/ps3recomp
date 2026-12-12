/*
 * ps3recomp - PPU <-> SPU lock-line coherence
 *
 * An SPU that issues GETLLAR holds a reservation on a 128-byte line and then
 * spins, waiting for someone else to change it. On real hardware a store by
 * ANY other processor to that line kills the reservation and raises
 * SPU_EVENT_LR on the reserving SPU, which is how a parked SPURS idle service
 * learns that the PPU has posted work. Emulated, the two halves live on
 * different host threads with nothing between them, so the SPU half alone gets
 * PUTLLC right (it compares the line before committing) while the PPU half
 * never tells anyone it wrote. The service sleeps through the signal.
 *
 * This is the missing half. Every line an SPU reserves is marked in a bitmap;
 * the PPU store paths (runtime/ppu/ppu_memory.h and runtime/ppu/ppu_loader.cpp)
 * check the bitmap, and on a hit commit the store under the same lock-line lock
 * the SPU's GETLLAR/PUTLLC transaction takes, then notify. That does two things
 * at once: the store can no longer land inside a PUTLLC's compare/commit window
 * (where it would be silently reverted), and the reserving SPU gets its event.
 *
 * The bitmap check is a shift and a load against a global that stays zero until
 * an SPU actually reserves something, so a title that never runs SPU code pays
 * one predictable branch per store.
 */

#ifndef SPU_COHERENCY_H
#define SPU_COHERENCY_H

#include "spu_context.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* SPU external event: lock-line reservation lost. */
#define SPU_EVENT_LR  0x400u

/* The lock-line lock, striped by line: it serializes every lock-line
 * transaction on a line, SPU and PPU alike -- the SPU's GETLLAR snapshot and
 * PUTLLC compare-and-commit, and a PPU store or stwcx to a line some SPU has
 * reserved. The critical sections are two 128-byte memcpy and a memcmp.
 * spu_lockline_lock() takes every stripe (all lines), for the rare paths that
 * need the whole set or do not know their address. */
void spu_lockline_lock(void);
void spu_lockline_unlock(void);
/* The lock for the lines [ea, ea+len) alone (a span takes its stripes in
 * ascending order, as spu_lockline_lock does, so neither can deadlock). */
void spu_lockline_lock_ea(uint32_t ea, uint32_t len);
void spu_lockline_unlock_ea(uint32_t ea, uint32_t len);
/* Read one line without the lock: begin returns 0 when the stripe is held
 * (take the lock instead), and _ok after the copy says whether no writer took
 * the stripe since begin -- if not, the copy may be torn: redo it locked. Only
 * for a line marked reserved before the copy (every store to one takes the
 * stripe). _wait waits, reading only, until no writer holds the stripe: a
 * reader that found it held or moved can try again without the lock. */
int spu_lockline_read_begin(uint32_t ea, long* seq);
int spu_lockline_read_ok(uint32_t ea, long seq);
void spu_lockline_read_wait(uint32_t ea);
/* _ok for a reader that set no reservation between begin and the copy: the
 * same check without the StoreLoad fence _ok needs to publish one. */
int spu_lockline_read_same(uint32_t ea, long seq);

/* A guest polling a held lock (SYNC_POLL_PARK, in spu_coherency.c): the
 * try-lock reads the lock's stripe word with _seq before it reads the lock,
 * and reports a held lock with _poll_busy and a taken one with _poll_done.
 * A short usleep calls _poll_park: 1 when it slept until the line moved
 * (or 1 ms), 0 when the sleep is not a poll of a held lock. Per thread. */
long spu_lockline_seq(uint32_t ea);
void spu_lockline_poll_busy(uint32_t ea, long seq);
void spu_lockline_poll_done(void);
int  spu_lockline_poll_park(void);

/* Mark `ea`'s 128-byte line as SPU-reserved and remember `ctx` as a possible
 * reservation holder. Called from the SPU's GETLLAR with the lock held.
 *
 * Lines are marked and never unmarked. A line the SPURS kernel reserves is
 * reserved again microseconds later, so unmarking would buy nothing; a stale
 * mark costs one locked PPU store to a line the kernel owns anyway. */
void spu_coh_reserve(spu_context* ctx, uint32_t ea);

/* Is `addr`'s line marked? The PPU store fast path -- a range-free O(1) bitmap
 * lookup guarded by a global that is zero until the first GETLLAR. */
int spu_coh_is_reserved(uint32_t addr);

/* Set the lifted code's stack-store limit (vm_write*_stk): on when `allow`
 * (the store limit is on) and no SPU has reserved a stack line, else off. */
void spu_coh_stk_eval(int allow);

/* A store by the PPU landed on `ea`'s line. Raise SPU_EVENT_LR on every SPU
 * whose live reservation covers it, drop that reservation, and wake the host
 * thread in case it is parked in `rdch SPU_RdEventStat`.
 *
 * Expects the lock-line lock held, so that the store this is reporting and the
 * reservation state it clears are seen by an SPU's PUTLLC as one transaction. */
void spu_coh_notify_write(uint32_t ea);
/* Remove a context from the reserving set. MUST be called before a
 * transient (stack-allocated) spu_context goes out of scope. */
void spu_coh_unregister(spu_context* ctx);
void spu_coh_forget_range(uintptr_t lo, uintptr_t hi);  /* thread exit */
/* As above, but leaves `self`'s own reservation alone: an SPU's own MFC
 * write does not cost it its reservation on hardware. */
void spu_coh_notify_write_except(uint32_t ea, const void* self);

/* Host-side read-modify-write of one big-endian guest word -- (v | set) & ~clr
 * -- that cannot lose an SPU's lock-line commit, nor have its own lost to one.
 * Returns the old value. For runtime code that keeps SPURS bitsets in guest
 * memory the SPU also updates with GETLLAR/PUTLLC. */
uint32_t spu_coh_rmw32(uint32_t ea, uint32_t set, uint32_t clr);

/* Count of LR events delivered. A parked SPURS service that never wakes with
 * this at zero is a coherence miss; nonzero moves the question downstream. */
extern unsigned long g_spu_lr_raise;

#ifdef __cplusplus
}
#endif

#endif /* SPU_COHERENCY_H */
