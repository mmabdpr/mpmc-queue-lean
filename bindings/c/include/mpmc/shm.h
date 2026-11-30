/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
 * The contents of this file are subject to the Common Public Attribution
 * License Version 1.0 (the "License"); you may not use this file except in
 * compliance with the License. You may obtain a copy of the License at
 * https://opensource.org/license/cpal-1-0.
 * The Original Code is mpmc-lean. The Initial Developer is Mohammad Mahdi
 * Abdollahpour. See LICENSE and NOTICE.
 */
#ifndef MPMC_SHM_H
#define MPMC_SHM_H

/*
 * Named same-machine multi-process channels.
 *
 * A channel is a bounded MPMC FIFO of fixed-size slots.  Producers and
 * consumers are ordinary processes; no broker, daemon, or helper thread is
 * required.  The fast operations (send, reserve, publish, cancel, receive,
 * release) do not allocate, take a lock, or make an explicit syscall.
 *
 * This is the C API.  The channel name selects a namespace scoped by the
 * calling user, the persistent per-user coordination anchor, and the shared
 * memory mount.  Channels are ephemeral across a gap with no live handles;
 * the last clean close attempts to unlink the object, and the next connect
 * reclaims a crashed object when its ownership prefix authenticates.
 *
 * Fail-closed recovery: a creator death before the ownership-prefix commit,
 * a replaced anchor or .live sidecar, or a foreign object at the same shm
 * key makes connect/remove fail with MPMC_SHM_CORRUPT or MPMC_SHM_MISMATCH.
 * The library does not unlink an unauthenticated object.  A creator that
 * wrote its object-bound witness may be recovered explicitly with
 * mpmc_shm_recover (or Channel::recover); a crash before the witness, a
 * replaced anchor/sidecar, or a lost witness requires stopping all
 * participants and manual cleanup.  Do not delete a sidecar while a channel
 * using it is live.  Do not cancel threads inside cold connect/close/remove/
 * recover paths; cancellation can leave an uncommitted object for explicit
 * or manual recovery.
 *
 * C usage:
 *
 *   mpmc_shm_config cfg = {
 *     .size = sizeof(cfg), .slots = 4096, .slot_size = 64,
 *     .peers = MPMC_SHM_PEERS_SAME_UID
 *   };
 *   mpmc_shm_status err;
 *   mpmc_shm *ch = mpmc_shm_connect("feed", &cfg, &err);
 *
 *   mpmc_shm_send(ch, "hello", 5);        // NULL/0 is a valid empty message
 *
 *   void *buf;
 *   uint64_t cap;
 *   mpmc_shm_ticket ticket;
 *   if (mpmc_shm_try_reserve(ch, &buf, &cap, &ticket) == MPMC_SHM_OK) {
 *     // write up to cap bytes, then publish, or cancel
 *     mpmc_shm_publish(ch, &ticket, 0);
 *   }
 *
 *   mpmc_shm_message msg;
 *   while (mpmc_shm_try_recv(ch, &msg) == MPMC_SHM_OK) {
 *     // read msg.data[0..msg.len) in place
 *     mpmc_shm_release(ch, &msg);
 *   }
 *   mpmc_shm_close(ch);
 *   mpmc_shm_remove("feed", NULL);
 *
 * A ticket or message is a single-use token.  publish/cancel/release consume
 * it; a wrong-owner or out-of-range token returns MPMC_SHM_INVALID without
 * consuming the legitimate token.  Exactly-once disposition of an in-range
 * token is a C precondition: an already-consumed ticket cannot be
 * authenticated or detected.  Closing a channel with an outstanding token
 * abandons the token: it must never be used again, and its slot is a capacity
 * leak for that generation.  Using an abandoned token after close is a
 * use-after-free in C/C++.
 *
 * `send` copies once into shared memory.  A zero-copy send uses
 * try_reserve/publish/cancel and may expose stale but initialized bytes in
 * the reserved slot.  A zero-length message is valid; `message.data` is
 * non-NULL even when `message.len == 0`.
 *
 * `mpmc_shm_try_recv` returns MPMC_SHM_EMPTY when no message is available.
 * After a pop returns empty and retirement is observed, it makes one more pop
 * and returns MPMC_SHM_REMOVED if that is also empty.  Removed is not a
 * joint snapshot and is nonterminal: a reservation admitted before removal
 * may still publish, and a later receive can still observe it.
 *
 * Fork: inherited handles and tokens are not usable in a child.  Their
 * operations return MPMC_SHM_FORKED and leak any inherited reservation.  A
 * multithreaded parent's child must exec or _exit; only async-signal-safe
 * functions are safe there, so do not connect or close.  A single-threaded
 * child may close the inherited handle (which only unmaps and closes inherited
 * descriptors) and connect again.
 *
 * `mpmc_shm_close` and `mpmc_shm_remove` are safe to call concurrently only
 * when no other call uses the same handle.  Removal with any live holder
 * marks retirement but does not unlink; the last close finishes cleanup.
 */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Public names are 1..MPMC_SHM_NAME_MAX bytes, without '/' or NUL, and are
 * not exactly '.' or '..'. */
#define MPMC_SHM_NAME_MAX 200u

/* Capacity is a power of two in [2, 2^24].  Slot size is in [1, 1 GiB]. */
#define MPMC_SHM_MAX_SLOTS (UINT64_C(1) << 24)
#define MPMC_SHM_MAX_SLOT_SIZE (UINT64_C(1) << 30)

/* Default cap on the complete mapping.  Override at compile time if needed. */
#ifndef MPMC_SHM_MAX_BYTES
#define MPMC_SHM_MAX_BYTES (UINT64_C(64) << 30)
#endif

/*
 * Channel ABI fingerprint.
 *
 * A channel header carries three compatibility values:
 *
 *   kernel_abi (32 bits): a versioned truncation of a 64-bit FNV-1a hash
 *     over the exact generated kernel text digest and the queue/descriptor
 *     layout constants.  The top four bits are MPMC_SHM_KERNEL_ABI_SCHEME;
 *     the low 28 bits are the hash.  This is a coarse version gate.
 *
 *   kernel_abi64 (64 bits): the untruncated hash above, stored and compared
 *     in full by attach, reclaim, and remove.  A collision in the 28-bit
 *     value cannot admit a different kernel/layout.
 *
 *   atomic_abi (64 bits): a bitset of single-copy-atomic, lock-free 16-byte
 *     backends.  A creator stores its backend bit(s); an attacher requires
 *     that its own bit is present.  Exactly one bit is set by this build.
 *
 * Together the pair is derived from the exact kernel, the queue layout, and
 * the compiled atomic backend.  The functions below expose the values the
 * library will write so C, C++, and Rust peers can assert agreement.
 */
#define MPMC_SHM_KERNEL_ABI_SCHEME 1u

#define MPMC_SHM_ATOMIC_ABI_NONE UINT64_C(0)
#define MPMC_SHM_ATOMIC_ABI_INPROCESS (UINT64_C(1) << 0)
#define MPMC_SHM_ATOMIC_ABI_X86_64_CMPXCHG16B (UINT64_C(1) << 1)
#define MPMC_SHM_ATOMIC_ABI_ARM64_LSE_CASPAL (UINT64_C(1) << 2)
#define MPMC_SHM_ATOMIC_ABI_ARM64_BASELINE_LLSC (UINT64_C(1) << 3)

typedef enum mpmc_shm_status {
  MPMC_SHM_OK = 0,
  MPMC_SHM_EMPTY = 1,
  MPMC_SHM_NO_BUFFER = 2,
  MPMC_SHM_TOO_LARGE = 3,
  MPMC_SHM_EXHAUSTED = 4,
  MPMC_SHM_REMOVED = 5,
  MPMC_SHM_CORRUPT = 6,
  MPMC_SHM_FORKED = 7,
  MPMC_SHM_INVALID = 8,
  MPMC_SHM_INVALID_NAME = 9,
  MPMC_SHM_INVALID_CONFIG = 10,
  MPMC_SHM_TRUST_NOT_DECLARED = 11,
  MPMC_SHM_TIMEOUT = 12,
  MPMC_SHM_BUSY = 13,
  MPMC_SHM_MISMATCH = 14,
  MPMC_SHM_VERSION_MISMATCH = 15,
  MPMC_SHM_PERMISSION = 16,
  MPMC_SHM_IO = 17,
  MPMC_SHM_UNSUPPORTED = 18,
  MPMC_SHM_NO_SPACE = 19,
  MPMC_SHM_NOT_FOUND = 20,
  MPMC_SHM_NAME_COLLISION = 21
} mpmc_shm_status;

typedef enum mpmc_shm_peers {
  MPMC_SHM_PEERS_NONE = 0,
  MPMC_SHM_PEERS_SAME_UID = 1
} mpmc_shm_peers;

/*
 * Versioned configuration.  `size` must be at least the size of the fields
 * this implementation reads (normally sizeof(mpmc_shm_config)); a larger
 * value is accepted so a future trailing extension does not break v1
 * callers.
 */
typedef struct mpmc_shm_config {
  uint32_t size;
  uint32_t peers;
  uint64_t slots;
  uint64_t slot_size;
} mpmc_shm_config;

typedef struct mpmc_shm mpmc_shm;

typedef struct mpmc_shm_nonce {
  uint64_t lo;
  uint64_t hi;
} mpmc_shm_nonce;

/* A single-use writable reservation.  owner is the originating handle. */
typedef struct mpmc_shm_ticket {
  mpmc_shm *owner;
  uint64_t slot;
} mpmc_shm_ticket;

/* A single-use received message.  data is non-NULL, including len == 0, and
 * points at immutable published bytes.  The slot remains initialized for the
 * channel lifetime; a producer must not leave indeterminate bytes in it. */
typedef struct mpmc_shm_message {
  mpmc_shm *owner;
  uint64_t slot;
  uint64_t len;
  const uint8_t *data;
} mpmc_shm_message;

/*
 * Connect or create a channel.  On failure returns NULL and, when error is
 * non-NULL, stores the failure status.  On success stores MPMC_SHM_OK.
 *
 * The caller must explicitly declare MPMC_SHM_PEERS_SAME_UID; otherwise the
 * result is MPMC_SHM_TRUST_NOT_DECLARED.  The same-UID contract is a
 * precondition: a malicious or protocol-breaking peer is outside the safety
 * guarantee.
 */
mpmc_shm *mpmc_shm_connect(const char *name, const mpmc_shm_config *config,
                           mpmc_shm_status *error);

/* Close a handle.  No token or other call may use the handle concurrently. */
void mpmc_shm_close(mpmc_shm *channel);

/*
 * Mark a channel for retirement.  When no process holds a live handle, this
 * also unlinks the object.  With any live holder it marks retirement and
 * returns MPMC_SHM_OK; the last close or a later connect finishes cleanup.
 * A name with no object returns MPMC_SHM_NOT_FOUND (idempotent removal).
 *
 * `error`, when non-NULL, receives the same status that is returned.
 */
mpmc_shm_status mpmc_shm_remove(const char *name, mpmc_shm_status *error);

/*
 * Explicit recovery for a creator that died after publishing the object-bound
 * recovery witness but before committing the ownership prefix.  It succeeds
 * only under the namespace and .live locks when the object is owned by the
 * effective user, the .live record is CREATING and names this channel, the
 * object's witness carries the matching live nonce, anchor nonce, and public
 * name hash, and no prefix magic is present; it then unlinks the pre-prefix
 * object.  A ready/authenticated generation is never touched by this call
 * (use mpmc_shm_remove).  Missing object: NOT_FOUND.  A live creator or
 * holder: BUSY.  A missing, foreign, or mismatched witness: MISMATCH and the
 * object is left in place.
 */
mpmc_shm_status mpmc_shm_recover(const char *name, mpmc_shm_status *error);

/* Copy `len` bytes into a reserved slot and publish it.  NULL/0 is valid. */
mpmc_shm_status mpmc_shm_send(mpmc_shm *channel, const void *data,
                              uint64_t len);

/*
 * Reserve a slot.  On success writes a non-NULL buffer, its writable capacity
 * (the configured slot size), and a ticket.  The slot may contain stale
 * initialized bytes.
 */
mpmc_shm_status mpmc_shm_try_reserve(mpmc_shm *channel, void **buffer,
                                     uint64_t *capacity,
                                     mpmc_shm_ticket *ticket);

/*
 * Publish a reservation.  A valid current-process ticket is consumed on
 * every outcome this call accepts, including TOO_LARGE, EXHAUSTED, FULL and
 * corrupt outcomes.  A wrong-owner, out-of-range, or fork-inherited ticket
 * returns INVALID/FORKED without consuming it.  A too-large length attempts
 * to recycle the slot; if recycling fails the slot leaks.
 */
mpmc_shm_status mpmc_shm_publish(mpmc_shm *channel, mpmc_shm_ticket *ticket,
                                 uint64_t len);

/* Return a reservation to the free queue.  A valid current-process ticket is
 * consumed before recycling; if recycling fails the slot leaks and the ticket
 * is still consumed. */
mpmc_shm_status mpmc_shm_cancel(mpmc_shm *channel, mpmc_shm_ticket *ticket);

/*
 * Receive the next published message in publication order.  On success writes
 * a non-NULL pointer to immutable bytes; release it exactly once.  On failure
 * the message is not modified.  Published bytes are read-only until release.
 */
mpmc_shm_status mpmc_shm_try_recv(mpmc_shm *channel, mpmc_shm_message *message);

/* Return a received message's slot to the free queue.  A valid current-process
 * token is consumed before recycling; failure may leak the slot. */
mpmc_shm_status mpmc_shm_release(mpmc_shm *channel, mpmc_shm_message *message);

/* Informational getters.  They return zero for a NULL handle. */
uint64_t mpmc_shm_capacity(const mpmc_shm *channel);
uint64_t mpmc_shm_slot_size(const mpmc_shm *channel);
mpmc_shm_nonce mpmc_shm_generation(const mpmc_shm *channel);

/*
 * ABI fingerprint values.  `mpmc_shm_kernel_abi()` is the exact 32-bit value
 * stored in a channel header's `kernel_abi` field; `mpmc_shm_kernel_abi64()`
 * is the untruncated hash; `mpmc_shm_atomic_abi()` is this build's backend
 * bitset.  These are deterministic for a given build and do not fail.
 */
uint32_t mpmc_shm_kernel_abi(void);
uint64_t mpmc_shm_kernel_abi64(void);
uint64_t mpmc_shm_atomic_abi(void);

/* Static text for every status; never returns NULL. */
const char *mpmc_shm_strerror(mpmc_shm_status status);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* MPMC_SHM_H */
