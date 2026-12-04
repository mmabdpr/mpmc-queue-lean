/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
 * SPDX-License-Identifier: CPAL-1.0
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
 * Named same-machine channels.
 *
 * A channel is a bounded MPMC FIFO of fixed-size slots shared by ordinary
 * processes. There is no broker, daemon, or helper thread. send, reserve,
 * publish, cancel, receive, and release do not allocate, lock, or make an
 * explicit syscall.
 *
 *   mpmc_shm_config cfg = {.size = sizeof(cfg),
 *                          .peers = MPMC_SHM_PEERS_SAME_UID,
 *                          .slots = 4096, .slot_size = 64};
 *   mpmc_shm_status err;
 *   mpmc_shm *ch = mpmc_shm_connect("feed", &cfg, &err);
 *   mpmc_shm_send(ch, "hello", 5);
 *
 *   mpmc_shm_message msg;
 *   if (mpmc_shm_try_recv(ch, &msg) == MPMC_SHM_OK) {
 *     fwrite(msg.data, 1, msg.len, stdout);
 *     mpmc_shm_release(ch, &msg);
 *   }
 *   mpmc_shm_close(ch);
 *   mpmc_shm_remove("feed", NULL);
 *
 * A ticket or message is a single-use token. publish, cancel, release, and
 * requeue consume it. A wrong-owner or out-of-range token returns INVALID
 * without consuming the legitimate token. Exactly-once disposition of an
 * in-range token is a precondition. Closing with an outstanding token abandons
 * it:
 * never use it again; its slot leaks for that generation.
 *
 * A reserved buffer is invalid after publish or cancel is accepted for its
 * ticket, or after close. A received data pointer is invalid after release or
 * requeue is accepted for its message, or after close; an accepted requeue
 * ends the old pointer lifetime even though the payload bytes are reused. A
 * rejected disposition (for example INVALID) does not consume the token or end
 * the pointer lifetime. The token is consumed
 * even if recycling fails; a failed recycle leaks the slot for that
 * generation. Do not pass an output token that still owns a slot back to
 * reserve or receive; release it first. Closing unmaps the channel, so all
 * retained buffer and payload pointers become invalid. A view inherited
 * across fork is not usable in the child.
 *
 * A channel is ephemeral across a gap with no live handles. The last clean
 * close tries to unlink; the next connect reclaims a crashed object only when
 * its ownership prefix authenticates. A creator that wrote its witness may be
 * recovered with mpmc_shm_recover. Other recovery failures are fail-closed.
 *
 * Fork: inherited handles, tokens, and views are unusable; operations return
 * FORKED and leak any inherited reservation. A multithreaded child must exec or
 * _exit. A single-threaded child may close the inherited handle and reconnect.
 * Raw clone/fork calls that bypass pthread_atfork are unsupported. Do not
 * unload the library after channel use; the registered atfork callback would
 * become invalid.
 *
 * Do not close or remove concurrently with another use of the same handle.
 * Do not cancel threads inside connect/close/remove/recover, and do not delete
 * a sidecar while its channel is live. See docs/concepts/shared-memory.md.
 */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* This is the C11 public API header.  It is parsed as C by installed
 * consumers and as C++ only by the header profile, so the modernize fixes for
 * `using` and trailing return types would break the C parse.  The public
 * constants stay macros because downstream C code may use them in `#if`.
 * Each site carries a line-local NOLINT naming the rewrite it must not take. */

/* Public names are 1..MPMC_SHM_NAME_MAX bytes, without '/' or NUL, and are
 * not exactly '.' or '..'. */
// NOLINTNEXTLINE(modernize-macro-to-enum, cppcoreguidelines-macro-to-enum, cppcoreguidelines-macro-usage): public C ABI/preprocessor constant
#define MPMC_SHM_NAME_MAX 200U

/* Capacity is a power of two in [2, 2^24].  Slot size is in [1, 1 GiB]. */
#define MPMC_SHM_MAX_SLOTS (UINT64_C(1) << 24U)
#define MPMC_SHM_MAX_SLOT_SIZE (UINT64_C(1) << 30U)

/* Default cap on the complete mapping.  Override at compile time if needed. */
#ifndef MPMC_SHM_MAX_BYTES
#define MPMC_SHM_MAX_BYTES (UINT64_C(64) << 30U)
#endif

/*
 * ABI fingerprints.
 *
 * kernel_abi is a 32-bit versioned hash; the top four bits are
 * MPMC_SHM_KERNEL_ABI_SCHEME. kernel_abi64 is the full hash compared for live
 * attach and compatible removal. Holder-free reclaim authenticates the frozen
 * ownership prefix instead. atomic_abi is a bitset of compatible
 * single-copy-atomic 16-byte backends; attach requires its own bit in the
 * creator's header. Baseline arm64 LL/SC is experimental and makes no
 * lock-freedom claim.
 */
// NOLINTNEXTLINE(modernize-macro-to-enum, cppcoreguidelines-macro-to-enum, cppcoreguidelines-macro-usage): public ABI/preprocessor constant
#define MPMC_SHM_KERNEL_ABI_SCHEME 1U

#define MPMC_SHM_ATOMIC_ABI_NONE UINT64_C(0)
#define MPMC_SHM_ATOMIC_ABI_INPROCESS (UINT64_C(1) << 0U)
#define MPMC_SHM_ATOMIC_ABI_X86_64_CMPXCHG16B (UINT64_C(1) << 1U)
#define MPMC_SHM_ATOMIC_ABI_ARM64_LSE_CASPAL (UINT64_C(1) << 2U)
#define MPMC_SHM_ATOMIC_ABI_ARM64_BASELINE_LLSC (UINT64_C(1) << 3U)

// Public C ABI status width; `using` cannot parse as C11.
// NOLINTNEXTLINE(performance-enum-size, modernize-use-using)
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

// Public C ABI peers width; `using` cannot parse as C11.
// NOLINTNEXTLINE(performance-enum-size, modernize-use-using)
typedef enum mpmc_shm_peers {
  MPMC_SHM_PEERS_NONE = 0,
  MPMC_SHM_PEERS_SAME_UID = 1
} mpmc_shm_peers;

/*
 * The compiled 16-byte atomic backend after the runtime CPU capability gate.
 * This is an observation of the instruction sequence in use, not a proof of
 * lock-freedom, wait-freedom, or liveness. The baseline arm64 LL/SC path is
 * functional and experimental; concurrent producers can invalidate one
 * another's pending store-exclusive pair.
 */
// Public C ABI backend width; `using` cannot parse as C11.
// NOLINTNEXTLINE(performance-enum-size, modernize-use-using)
typedef enum mpmc_shm_atomic_backend {
  MPMC_SHM_ATOMIC_BACKEND_UNAVAILABLE = 0,
  MPMC_SHM_ATOMIC_BACKEND_X86_64_CMPXCHG16B = 1,
  MPMC_SHM_ATOMIC_BACKEND_ARM64_LSE = 2,
  MPMC_SHM_ATOMIC_BACKEND_ARM64_LLSC_EXPERIMENTAL = 3
} mpmc_shm_atomic_backend;

/*
 * Versioned configuration.  `size` must be at least the size of the fields
 * this implementation reads (normally sizeof(mpmc_shm_config)); a larger
 * value is accepted so a future trailing extension does not break v1
 * callers.
 */
// NOLINTNEXTLINE(modernize-use-using): `using` cannot parse as C11
typedef struct mpmc_shm_config {
  uint32_t size;
  uint32_t peers;
  uint64_t slots;
  uint64_t slot_size;
} mpmc_shm_config;

// NOLINTNEXTLINE(modernize-use-using): `using` cannot parse as C11
typedef struct mpmc_shm mpmc_shm;

// NOLINTNEXTLINE(modernize-use-using): `using` cannot parse as C11
typedef struct mpmc_shm_nonce {
  uint64_t lo;
  uint64_t hi;
} mpmc_shm_nonce;

/* A single-use writable reservation.  owner is the originating handle. */
// NOLINTNEXTLINE(modernize-use-using): `using` cannot parse as C11
typedef struct mpmc_shm_ticket {
  mpmc_shm *owner;
  uint64_t slot;
} mpmc_shm_ticket;

/* A single-use received message.  data is non-NULL, including len == 0, and
 * points at immutable published bytes.  The slot remains initialized for the
 * channel lifetime; a producer must not leave indeterminate bytes in it. */
// NOLINTNEXTLINE(modernize-use-using): `using` cannot parse as C11
typedef struct mpmc_shm_message {
  mpmc_shm *owner;
  uint64_t slot;
  uint64_t len;
  const uint8_t *data;
} mpmc_shm_message;

/*
 * Connect or create a channel. Returns NULL on failure and stores the status
 * through error when non-NULL; stores MPMC_SHM_OK on success.
 *
 * The caller must declare MPMC_SHM_PEERS_SAME_UID. The same-UID contract is a
 * precondition: a malicious or protocol-breaking peer is outside the safety
 * guarantee.
 */
// NOLINTNEXTLINE(modernize-use-trailing-return-type): C11 declaration
mpmc_shm *mpmc_shm_connect(const char *name, const mpmc_shm_config *config,
                           mpmc_shm_status *error);

/* Close a handle. No token or other call may use it concurrently. */
void mpmc_shm_close(mpmc_shm *channel);

/*
 * Mark a channel for retirement. If no process holds a live handle, also
 * unlink the object. With a live holder, return OK and finish cleanup at the
 * last close or a later connect. A missing name is NOT_FOUND.
 *
 * error, when non-NULL, receives the returned status.
 */
// NOLINTNEXTLINE(modernize-use-trailing-return-type): C11 declaration
mpmc_shm_status mpmc_shm_remove(const char *name, mpmc_shm_status *error);

/*
 * Mark or unlink only the generation named by `expected`. The check and the
 * mutation are serialized by the existing namespace lock and authenticated
 * prefix checks. A different generation returns MISMATCH and is left
 * untouched. An unready or incompatible matching object is rejected instead of
 * inheriting remove's orphan-cleanup behavior. A missing name is NOT_FOUND.
 *
 * This fences cooperating supervisors; it is not a defense against an
 * external process that unlinks and replaces the name while the namespace lock
 * is held.
 */
// NOLINTNEXTLINE(modernize-use-trailing-return-type): C11 declaration
mpmc_shm_status mpmc_shm_remove_if_generation(const char *name,
                                              mpmc_shm_nonce expected,
                                              mpmc_shm_status *error);

/*
 * Recover a creator that died after writing its recovery witness but before
 * committing the ownership prefix. It requires the effective user's object, a
 * CREATING .live record for this channel, matching live/anchor nonces and name
 * hash, and no prefix magic. A ready or authenticated channel is untouched.
 * Missing: NOT_FOUND. Live creator or holder: BUSY. Bad witness: MISMATCH,
 * and the object is left in place.
 */
// NOLINTNEXTLINE(modernize-use-trailing-return-type): C11 declaration
mpmc_shm_status mpmc_shm_recover(const char *name, mpmc_shm_status *error);

/* Copy `len` bytes into a reserved slot and publish it.  NULL/0 is valid.
 * Returns NO_BUFFER when full and TOO_LARGE when len exceeds the slot. */
// NOLINTNEXTLINE(modernize-use-trailing-return-type): C11 declaration
mpmc_shm_status mpmc_shm_send(mpmc_shm *channel, const void *data,
                              uint64_t len);

/*
 * Reserve a slot.  On success writes a non-NULL buffer, its writable capacity
 * (the configured slot size), and a ticket.  The slot may contain stale
 * initialized bytes.  Returns NO_BUFFER when no slot is free.
 */
// NOLINTNEXTLINE(modernize-use-trailing-return-type): C11 declaration
mpmc_shm_status mpmc_shm_try_reserve(mpmc_shm *channel, void **buffer,
                                     uint64_t *capacity,
                                     mpmc_shm_ticket *ticket);

/*
 * Publish a reservation. A valid current-process ticket is consumed on every
 * accepted outcome, including TOO_LARGE, EXHAUSTED, and corrupt outcomes. A
 * wrong-owner, out-of-range, or fork-inherited ticket returns INVALID/FORKED
 * without consuming it. A too-large length attempts to recycle the slot; if
 * recycling fails the slot leaks.
 */
// NOLINTNEXTLINE(modernize-use-trailing-return-type): C11 declaration
mpmc_shm_status mpmc_shm_publish(mpmc_shm *channel, mpmc_shm_ticket *ticket,
                                 uint64_t len);

/* Return a reservation to the free queue. A valid current-process ticket is
 * consumed before recycling; failure may leak the slot. */
// NOLINTNEXTLINE(modernize-use-trailing-return-type): C11 declaration
mpmc_shm_status mpmc_shm_cancel(mpmc_shm *channel, mpmc_shm_ticket *ticket);

/*
 * Receive the next published message in publication order. On success, data
 * points at immutable bytes and len is the length; release or requeue the
 * message exactly once. On failure the message is not modified. After
 * retirement, REMOVED is not terminal; a final drain needs publishers and
 * requeuers to be quiescent.
 */
// NOLINTNEXTLINE(modernize-use-trailing-return-type): C11 declaration
mpmc_shm_status mpmc_shm_try_recv(mpmc_shm *channel, mpmc_shm_message *message);

/* Return a received message's slot to the free queue.  A valid current-process
 * token is consumed before recycling; failure may leak the slot. */
// NOLINTNEXTLINE(modernize-use-trailing-return-type): C11 declaration
mpmc_shm_status mpmc_shm_release(mpmc_shm *channel, mpmc_shm_message *message);

/*
 * Requeue a received message without copying its payload. A valid current
 * token is consumed and its same (len, slot) descriptor is appended to the
 * data queue as a new publication event; the payload bytes and length are not
 * changed. The token leaves room for its own descriptor, so a full venue is an
 * unexpected corruption. EXHAUSTED or CORRUPT consumes the token and abandons
 * the slot; failure is never retried as a release. A wrong-owner or
 * out-of-range token returns INVALID without consuming it; an inherited token
 * returns FORKED. Requeue is allowed after retirement, like release. A final
 * drain therefore requires both publishers and requeuers to be quiescent.
 *
 * This is a cooperative retry, not crash recovery or exactly-once delivery.
 * A consumer that dies before this call loses its message. A message that is
 * requeued may be processed again, so external side effects must be
 * idempotent or deduplicated by the application.
 */
// NOLINTNEXTLINE(modernize-use-trailing-return-type): C11 declaration
mpmc_shm_status mpmc_shm_requeue(mpmc_shm *channel, mpmc_shm_message *message);

/* Informational getters.  They return zero for a NULL handle. */
// NOLINTNEXTLINE(modernize-use-trailing-return-type): C11 declaration
uint64_t mpmc_shm_capacity(const mpmc_shm *channel);
// NOLINTNEXTLINE(modernize-use-trailing-return-type): C11 declaration
uint64_t mpmc_shm_slot_size(const mpmc_shm *channel);
// NOLINTNEXTLINE(modernize-use-trailing-return-type): C11 declaration
mpmc_shm_nonce mpmc_shm_generation(const mpmc_shm *channel);

/*
 * Read-only process fork epoch for fast wrapper checks.  The pointer is valid
 * for the lifetime of the loaded library and must never be written.  Returns
 * NULL if pthread_atfork registration failed; callers must then fail closed.
 */
// NOLINTNEXTLINE(modernize-use-trailing-return-type): C11 declaration
const volatile uint64_t *mpmc_shm_fork_epoch(void);

/*
 * ABI fingerprint values: the 32-bit versioned kernel hash, the full 64-bit
 * hash, and this build's atomic-backend bitset. Deterministic; no failure.
 */
// NOLINTNEXTLINE(modernize-use-trailing-return-type): C11 declaration
uint32_t mpmc_shm_kernel_abi(void);
// NOLINTNEXTLINE(modernize-use-trailing-return-type): C11 declaration
uint64_t mpmc_shm_kernel_abi64(void);
// NOLINTNEXTLINE(modernize-use-trailing-return-type): C11 declaration
uint64_t mpmc_shm_atomic_abi(void);

/* Reports the compiled backend after the runtime CPU gate. This is an
 * observation, not a progress theorem. */
// NOLINTNEXTLINE(modernize-use-trailing-return-type): C11 declaration
mpmc_shm_atomic_backend mpmc_shm_atomic_backend_class(void);

/* Static text for every status; never returns NULL. */
// NOLINTNEXTLINE(modernize-use-trailing-return-type): C11 declaration
const char *mpmc_shm_strerror(mpmc_shm_status status);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* MPMC_SHM_H */
