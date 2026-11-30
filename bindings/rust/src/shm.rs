// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0
// The contents of this file are subject to the Common Public Attribution
// License Version 1.0 (the "License"); you may not use this file except in
// compliance with the License. You may obtain a copy of the License at
// https://opensource.org/license/cpal-1-0.
// The Original Code is mpmc-lean. The Initial Developer is Mohammad Mahdi
// Abdollahpour. See LICENSE and NOTICE.

//! Named, same-machine, multi-process channels.
//!
//! A channel is a bounded MPMC FIFO of fixed-size message slots shared by
//! ordinary processes.  There is no broker, daemon, socket, or helper thread.
//! The hot path ([`Channel::try_send`], [`Channel::send_with`],
//! [`Channel::try_recv`]) does not allocate or take a lock.
//!
//! # Trust contract
//!
//! [`Channel::connect`] is safe Rust, but only under a contract that the
//! caller must state at the call site with [`Config::trust_peers`]:
//!
//! > Every process that can attach to the channel is protocol-conforming.
//! > It uses this library's API, never writes a published payload or a live
//! > reservation, never forges a token, and never mutates channel metadata.
//! > In practice this means peers running as the same user.
//! >
//! > All slot bytes stay initialized for the channel's lifetime.  A C or C++
//! > peer must not copy indeterminate bytes into a slot or leave an
//! > uninitialized tail after reserve/cancel; Rust [`Channel::send_with`]
//! > relies on this when it exposes a slot as `&mut [u8]`.
//!
//! The shared object is created mode `0600`, and attach verifies ownership,
//! so other users cannot join.  The same-user boundary is not a sandbox: a
//! malicious or buggy same-UID process is **outside** the safety guarantee.
//! If one exists, the channel may return wrong data, corrupt the queue, or
//! fault (`SIGBUS`).  Safe Rust cannot detect that case.
//!
//! # Lifetime
//!
//! A channel is ephemeral across a gap with no live handles.  While at least
//! one handle is open, queued messages survive.  The last clean close tries
//! to unlink the object, and the next [`Channel::connect`] reclaims a crashed
//! object when its ownership prefix authenticates.  See the shared-memory
//! design document for the fail-closed recovery rules.
//!
//! # Example
//!
//! ```no_run
//! use mpmc_lean::shm::{Channel, Config, Peers};
//!
//! # fn main() -> Result<(), Box<dyn std::error::Error>> {
//! let config = Config::new(4096, 64)?.trust_peers(Peers::SameUid);
//! let channel = Channel::connect("feed", config)?;
//!
//! channel.try_send(b"hello")?;
//!
//! if let Some(message) = channel.try_recv()? {
//!     assert_eq!(&*message, b"hello");
//! }
//! # Ok(())
//! # }
//! ```

use std::ffi::CString;
use std::fmt;
use std::os::raw::{c_int, c_void};
use std::ptr::{self, NonNull};
use std::slice;

use crate::shm_ffi as ffi;

/// Smallest slot count accepted by [`Config::new`].
const MIN_SLOTS: u64 = 2;

/// Largest slot count accepted by [`Config::new`] (2^24).
const MAX_SLOTS: u64 = 1 << 24;

/// Largest slot size accepted by [`Config::new`] (1 GiB).
const MAX_SLOT_SIZE: u64 = 1 << 30;

/// Default cap on the complete shared mapping, mirroring the C default.
const MAX_MAPPING_BYTES: u64 = 64 << 30;

/// Largest public channel name in bytes.
const MAX_NAME_BYTES: usize = 200;

// Layout constants mirrored from `bindings/c/src/mpmc_shm.c`.  The C layer revalidates
// the complete geometry; these values only let `Config::new` reject obvious
// errors before touching the filesystem.
const DATA_OFFSET: u64 = 64 * 1024;
const SLOT_ALIGN: u64 = 128;
const GUARD_BYTES: u64 = 2048;
const QUEUE_HEADER_BYTES: u64 = 384;
const QUEUE_SLOT_BYTES: u64 = 128;

/// The trust modes accepted by [`Config::trust_peers`].
#[non_exhaustive]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Peers {
    /// Attach only peers running as the same user and promised to be
    /// protocol-conforming.
    ///
    /// This is the only mode in v1.  See the [module documentation](self)
    /// for the exact contract and its limits.
    SameUid,
}

/// A validated channel geometry plus the required trust declaration.
///
/// Build it with [`Config::new`] and state the trust contract with
/// [`Config::trust_peers`].  A configuration without that declaration is
/// rejected by [`Channel::connect`] with
/// [`ConnectError::TrustNotDeclared`].
#[derive(Debug, Clone)]
pub struct Config {
    slots: u64,
    slot_size: u64,
    trusted: bool,
}

impl Config {
    /// Validates a channel geometry.
    ///
    /// `slots` must be a power of two in `[2, 2^24]` and `slot_size` must be
    /// in `[1, 1 GiB]`.  The resulting total mapping must fit the compile-time
    /// cap (64 GiB by default).  The C layer validates the complete geometry
    /// again; this early check mirrors the obvious cases.
    ///
    /// # Errors
    ///
    /// Returns [`ConfigError::InvalidSlots`] or
    /// [`ConfigError::InvalidSlotSize`] for an out-of-range field, and
    /// [`ConfigError::MappingTooLarge`] when the total mapping exceeds the
    /// cap or its arithmetic overflows.
    pub fn new(slots: u64, slot_size: u64) -> Result<Self, ConfigError> {
        if !(MIN_SLOTS..=MAX_SLOTS).contains(&slots) || !slots.is_power_of_two() {
            return Err(ConfigError::InvalidSlots(slots));
        }
        if !(1..=MAX_SLOT_SIZE).contains(&slot_size) {
            return Err(ConfigError::InvalidSlotSize(slot_size));
        }
        let total = mapping_bytes(slots, slot_size).ok_or(ConfigError::MappingTooLarge)?;
        if total > MAX_MAPPING_BYTES || total > i64::MAX as u64 {
            return Err(ConfigError::MappingTooLarge);
        }
        Ok(Self {
            slots,
            slot_size,
            trusted: false,
        })
    }

    /// Declares the trust contract required by [`Channel::connect`].
    ///
    /// [`Peers::SameUid`] is a promise that every process that can attach to
    /// the channel is protocol-conforming: it uses this library's API, never
    /// writes a published payload or a live reservation, never forges a
    /// token, and never mutates channel metadata.  Mode `0600` plus the
    /// attach ownership check keep other users out, but a malicious or
    /// protocol-breaking process running as the same user is outside the
    /// safety guarantee; it can make the channel return wrong bytes, corrupt
    /// the queue, or cause `SIGBUS`.
    ///
    /// Without this declaration, [`Channel::connect`] returns
    /// [`ConnectError::TrustNotDeclared`].  The declaration is intentionally
    /// visible at the call site.
    #[must_use]
    pub fn trust_peers(mut self, peers: Peers) -> Self {
        match peers {
            Peers::SameUid => self.trusted = true,
        }
        self
    }
}

/// Error returned by [`Config::new`].
#[non_exhaustive]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ConfigError {
    /// The slot count is not a power of two in `[2, 2^24]`.
    InvalidSlots(u64),
    /// The slot size is not in `[1, 1 GiB]`.
    InvalidSlotSize(u64),
    /// The complete mapping would exceed the configured cap or its size
    /// arithmetic overflows.
    MappingTooLarge,
}

impl fmt::Display for ConfigError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::InvalidSlots(slots) => write!(
                f,
                "slot count {slots} is not a power of two in [{MIN_SLOTS}, {MAX_SLOTS}]"
            ),
            Self::InvalidSlotSize(size) => {
                write!(f, "slot size {size} is not in [1, {MAX_SLOT_SIZE}]")
            }
            Self::MappingTooLarge => f.write_str(
                "requested geometry exceeds the maximum shared-memory mapping \
                 or its size arithmetic overflows",
            ),
        }
    }
}

impl std::error::Error for ConfigError {}

/// Error returned by [`Channel::connect`].
#[non_exhaustive]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ConnectError {
    /// The name is empty, longer than 200 bytes, contains `/` or NUL, or is
    /// `.` or `..`.
    InvalidName,
    /// The geometry or the configuration layout is invalid.
    InvalidConfig,
    /// [`Config::trust_peers`] was not called.
    TrustNotDeclared,
    /// The namespace or `.live` lock wait timed out.
    Timeout,
    /// A holder or initializer is busy; retrying may succeed.
    Busy,
    /// An existing compatible channel has a different geometry or identity.
    Mismatch,
    /// A channel with this name uses an incompatible version or ABI.
    VersionMismatch,
    /// The shared object or sidecar has the wrong owner or mode.
    Permission,
    /// An unrelated I/O or mapping error occurred.
    Io,
    /// The platform does not provide the required lock-free 16-byte atomics.
    Unsupported,
    /// The backing store is full.
    NoSpace,
    /// The object, ownership prefix, or header is corrupt or unauthenticated;
    /// this may require manual recovery.
    Corrupt,
    /// The hashed shm name is held by a different channel scope.
    NameCollision,
}

impl fmt::Display for ConnectError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        let text = match self {
            Self::InvalidName => "invalid channel name",
            Self::InvalidConfig => "invalid channel configuration",
            Self::TrustNotDeclared => {
                "the same-UID peer trust contract was not declared with Config::trust_peers"
            }
            Self::Timeout => "timed out waiting for the channel namespace lock",
            Self::Busy => "channel is busy or being initialized; retry",
            Self::Mismatch => "existing channel geometry or identity does not match",
            Self::VersionMismatch => "existing channel version or ABI is incompatible",
            Self::Permission => "channel object or sidecar has the wrong owner or mode",
            Self::Io => "I/O or mapping error",
            Self::Unsupported => {
                "required lock-free 16-byte atomics are unavailable on this platform"
            }
            Self::NoSpace => "shared-memory backing store is full",
            Self::Corrupt => "channel object is corrupt or failed ownership authentication",
            Self::NameCollision => "hashed shared-memory name belongs to a different channel scope",
        };
        f.write_str(text)
    }
}

impl std::error::Error for ConnectError {}

/// Error returned by [`Channel::try_send`] and [`Channel::send_with`].
#[non_exhaustive]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum TrySendError {
    /// No free slot is currently available.  This may be transient; retry.
    NoBuffer,
    /// The message is larger than the channel's slot size.
    TooLarge,
    /// The queue's publication horizon is exhausted.
    Exhausted,
    /// The channel has been removed.  A reservation admitted before removal
    /// may still publish.
    Removed,
    /// The channel state or a descriptor is inconsistent.
    Corrupt,
    /// The handle was inherited across `fork` and is not usable in the child.
    Forked,
}

impl fmt::Display for TrySendError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        let text = match self {
            Self::NoBuffer => "no free slot is currently available (retryable)",
            Self::TooLarge => "message is larger than the channel's slot size",
            Self::Exhausted => "queue publication horizon is exhausted",
            Self::Removed => "channel has been removed",
            Self::Corrupt => "channel state or descriptor is inconsistent",
            Self::Forked => "handle was inherited across fork and is not usable",
        };
        f.write_str(text)
    }
}

impl std::error::Error for TrySendError {}

/// Error returned by [`Channel::try_recv`].
#[non_exhaustive]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum TryRecvError {
    /// The queue's consumption horizon is exhausted.
    Exhausted,
    /// The channel has been removed.  This is **not** final: a reservation
    /// admitted before removal may publish later, and a subsequent receive
    /// may still observe that message.
    Removed,
    /// A descriptor or the channel state is inconsistent.
    Corrupt,
    /// The handle was inherited across `fork` and is not usable in the child.
    Forked,
}

impl fmt::Display for TryRecvError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        let text = match self {
            Self::Exhausted => "queue consumption horizon is exhausted",
            Self::Removed => {
                "channel has been removed (nonterminal; a late publication may still appear)"
            }
            Self::Corrupt => "channel state or descriptor is inconsistent",
            Self::Forked => "handle was inherited across fork and is not usable",
        };
        f.write_str(text)
    }
}

impl std::error::Error for TryRecvError {}

/// Error returned by [`Channel::remove`].
#[non_exhaustive]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum RemoveError {
    /// The name is empty, longer than 200 bytes, contains `/` or NUL, or is
    /// `.` or `..`.
    InvalidName,
    /// The namespace or `.live` lock wait timed out.
    Timeout,
    /// A holder is busy; the removal was not attempted.
    Busy,
    /// An existing object has a different channel identity.
    Mismatch,
    /// An existing object uses an incompatible version or ABI.
    VersionMismatch,
    /// The shared object or sidecar has the wrong owner or mode.
    Permission,
    /// An unrelated I/O or mapping error occurred.
    Io,
    /// The platform does not provide the required lock-free 16-byte atomics.
    Unsupported,
    /// The shared-memory backing store is full.
    NoSpace,
    /// The object, ownership prefix, or header is corrupt or unauthenticated;
    /// this may require manual recovery.
    Corrupt,
    /// The hashed shm name is held by a different channel scope.
    NameCollision,
}

impl fmt::Display for RemoveError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        let text = match self {
            Self::InvalidName => "invalid channel name",
            Self::Timeout => "timed out waiting for the channel namespace lock",
            Self::Busy => "channel is busy; removal was not attempted",
            Self::Mismatch => "existing channel identity does not match",
            Self::VersionMismatch => "existing channel version or ABI is incompatible",
            Self::Permission => "channel object or sidecar has the wrong owner or mode",
            Self::Io => "I/O or mapping error",
            Self::Unsupported => {
                "required lock-free 16-byte atomics are unavailable on this platform"
            }
            Self::NoSpace => "shared-memory backing store is full",
            Self::Corrupt => "channel object is corrupt or failed ownership authentication",
            Self::NameCollision => "hashed shared-memory name belongs to a different channel scope",
        };
        f.write_str(text)
    }
}

impl std::error::Error for RemoveError {}

fn connect_impl(name: &str, config: Config) -> Result<Channel, ConnectError> {
    if !valid_name(name) {
        return Err(ConnectError::InvalidName);
    }
    if !config.trusted {
        return Err(ConnectError::TrustNotDeclared);
    }
    let c_name = CString::new(name).map_err(|_| ConnectError::InvalidName)?;
    let raw_config = ffi::mpmc_shm_config {
        size: std::mem::size_of::<ffi::mpmc_shm_config>() as u32,
        peers: ffi::PEERS_SAME_UID,
        slots: config.slots,
        slot_size: config.slot_size,
    };
    let mut status: c_int = ffi::status::OK;
    // SAFETY: `c_name` is a NUL-terminated owned string and `raw_config`
    // matches the C layout.  The returned pointer is either null or an owned
    // live handle; `status` is a valid out-parameter.
    let pointer = unsafe { ffi::mpmc_shm_connect(c_name.as_ptr(), &raw_config, &mut status) };
    let Some(inner) = NonNull::new(pointer) else {
        return Err(connect_error(status));
    };
    // The C getters are informational and return the validated geometry.
    // SAFETY: `inner` is a live handle owned by the new `Channel`.
    let capacity = unsafe { ffi::mpmc_shm_capacity(inner.as_ptr()) };
    // SAFETY: same live handle.
    let slot_size = unsafe { ffi::mpmc_shm_slot_size(inner.as_ptr()) };
    Ok(Channel {
        inner,
        capacity,
        slot_size,
    })
}

/// A handle to a named shared-memory channel.
///
/// `Channel` is `Send + Sync`; all operations take `&self`, and the C layer
/// is thread-safe under the protocol-conforming-peers contract.  It is not
/// `Clone`: create another handle with [`Channel::connect`] when a separate
/// lifetime is needed.  Dropping the handle closes it; messages borrow the
/// channel, so the mapping cannot be released while a [`Message`] is alive.
///
/// The handle records no thread affinity.  After a `fork`, inherited handles
/// are unusable in the child (operations report [`TrySendError::Forked`] or
/// [`TryRecvError::Forked`]); the child should `exec`/`_exit` or connect
/// again.  Forking a multithreaded process duplicates the internal
/// descriptors into the child until it execs, so the v1 contract requires the
/// child to `exec` or `_exit` promptly instead of pinning a `.live` lock.
pub struct Channel {
    inner: NonNull<ffi::mpmc_shm>,
    capacity: u64,
    slot_size: u64,
}

// SAFETY: the C handle supports concurrent send/receive from any thread, and
// all public operations take `&self`.  `Drop` is the only operation that
// needs exclusive access, which Rust enforces.
unsafe impl Send for Channel {}
// SAFETY: see the `Send` comment; the C API is multi-producer/multi-consumer
// and never mutates handle-local geometry after connect.
unsafe impl Sync for Channel {}

impl Channel {
    /// Connects to or creates the channel `name`.
    ///
    /// The name is 1..200 bytes, contains no `/` or NUL, and is neither `.`
    /// nor `..`.  Connect creates a new channel when none exists and attaches
    /// to a compatible live channel otherwise.  A stale crashed channel is
    /// reclaimed only when its ownership prefix authenticates; otherwise this
    /// fails closed with [`ConnectError::Corrupt`] and may require manual
    /// recovery.
    ///
    /// A handle supports both directions: it can send and receive.  It is
    /// `Send + Sync`, not `Clone`; share it with [`std::sync::Arc`].  Dropping
    /// the handle closes it.  The last clean close attempts to unlink the
    /// object.
    ///
    /// # Errors
    ///
    /// Returns [`ConnectError::InvalidName`] for a malformed name,
    /// [`ConnectError::TrustNotDeclared`] if the configuration was not marked
    /// with [`Config::trust_peers`], and maps the remaining C failures to the
    /// variants of [`ConnectError`].
    pub fn connect(name: &str, config: Config) -> Result<Self, ConnectError> {
        connect_impl(name, config)
    }

    /// Marks a channel for retirement.
    ///
    /// If no process holds a live handle, this also unlinks the object.
    /// Otherwise it only sets the retirement flag: sends and reservations
    /// return [`TrySendError::Removed`] at entry, existing reservations may
    /// still publish, and [`Channel::try_recv`] drains queued messages before
    /// reporting [`TryRecvError::Removed`].  A final drain requires producer
    /// quiescence.
    ///
    /// This is a safe function with shared-namespace side effects.  Removing
    /// a name with no object is treated as success (idempotent).
    ///
    /// # Errors
    ///
    /// Returns [`RemoveError::InvalidName`] for a malformed name and maps
    /// other C failures, such as an unauthenticated object or a lock
    /// timeout, to [`RemoveError`].  A missing object is not an error.
    pub fn remove(name: &str) -> Result<(), RemoveError> {
        if !valid_name(name) {
            return Err(RemoveError::InvalidName);
        }
        let c_name = CString::new(name).map_err(|_| RemoveError::InvalidName)?;
        let mut status: c_int = ffi::status::OK;
        // SAFETY: `c_name` is a NUL-terminated owned string and `status` is a
        // valid out-parameter.  The call does not retain either pointer.
        let returned = unsafe { ffi::mpmc_shm_remove(c_name.as_ptr(), &mut status) };
        let status = if returned == ffi::status::OK {
            status
        } else {
            returned
        };
        match status {
            ffi::status::OK | ffi::status::NOT_FOUND => Ok(()),
            other => Err(remove_error(other)),
        }
    }

    /// Explicitly recovers a creator that died after creating the shared
    /// object but before committing its ownership prefix.
    ///
    /// This is the operator escape hatch for the documented post-witness,
    /// pre-prefix window.  It succeeds only when the object is owned by the
    /// effective user, the `.live` record is `CREATING` and names this
    /// channel, the object carries the matching live/anchor nonces and public
    /// name hash, and no ownership prefix is present; a missing, foreign, or
    /// mismatched witness fails closed.  A ready or authenticated channel is
    /// never touched by this call; use [`Channel::remove`] for it.  A missing
    /// object is treated as success.
    ///
    /// # Errors
    ///
    /// Returns [`RemoveError`] for an invalid name, a live creator/holder, a
    /// replaced sidecar, or a corrupt object.
    pub fn recover(name: &str) -> Result<(), RemoveError> {
        if !valid_name(name) {
            return Err(RemoveError::InvalidName);
        }
        let c_name = CString::new(name).map_err(|_| RemoveError::InvalidName)?;
        let mut status: c_int = ffi::status::OK;
        // SAFETY: `c_name` is a NUL-terminated owned string and `status` is a
        // valid out-parameter.  The call does not retain either pointer.
        let returned = unsafe { ffi::mpmc_shm_recover(c_name.as_ptr(), &mut status) };
        let status = if returned == ffi::status::OK {
            status
        } else {
            returned
        };
        match status {
            ffi::status::OK | ffi::status::NOT_FOUND => Ok(()),
            other => Err(remove_error(other)),
        }
    }

    /// Returns the fixed number of slots.
    ///
    /// This is informational; it is fixed at connect time.
    #[must_use]
    pub fn capacity(&self) -> u64 {
        self.capacity
    }

    /// Returns the maximum payload size in bytes.
    ///
    /// This is informational; it is fixed at connect time.
    #[must_use]
    pub fn slot_size(&self) -> u64 {
        self.slot_size
    }

    /// Returns the channel's 128-bit generation nonce.
    ///
    /// The nonce changes when a channel is recreated.  It is informational:
    /// an application-level `is_current` check is a snapshot and cannot
    /// prevent a concurrent reclaim.
    #[must_use]
    pub fn generation(&self) -> u128 {
        // SAFETY: `inner` is a live handle owned by `self`.
        let nonce = unsafe { ffi::mpmc_shm_generation(self.inner.as_ptr()) };
        u128::from(nonce.lo) | (u128::from(nonce.hi) << 64)
    }

    /// Copies `data` into a free slot and publishes it.
    ///
    /// This performs exactly one copy and is non-blocking.  `data.len()` may
    /// be zero; an empty message is valid and is delivered as an empty slice.
    ///
    /// # Errors
    ///
    /// Returns [`TrySendError::TooLarge`] when `data` exceeds
    /// [`Channel::slot_size`], [`TrySendError::NoBuffer`] when no slot is
    /// free, and the other variants of [`TrySendError`] for a removed,
    /// corrupt, or forked channel.
    pub fn try_send(&self, data: &[u8]) -> Result<(), TrySendError> {
        let len = data.len() as u64;
        if len > self.slot_size {
            return Err(TrySendError::TooLarge);
        }
        let pointer = if data.is_empty() {
            ptr::null()
        } else {
            data.as_ptr().cast::<c_void>()
        };
        // SAFETY: `inner` is live; `pointer`/`len` describe `data` (or are
        // null/0 for an empty message) and the C function copies before
        // returning.  It does not retain the pointer.
        let status = unsafe { ffi::mpmc_shm_send(self.inner.as_ptr(), pointer, len) };
        if status == ffi::status::OK {
            Ok(())
        } else {
            Err(send_error(status))
        }
    }

    /// Reserves a slot, exposes it as a writable slice, and publishes the
    /// first `(len, value)` bytes the closure returns.
    ///
    /// The closure receives the whole slot as `&mut [u8]` with length
    /// [`Channel::slot_size`].  It may read stale but **initialized** bytes:
    /// all slot bytes are initialized for the channel lifetime by the
    /// `send_with`/reserve contract.  The returned length must be at most
    /// `slot_size`; a larger value returns [`TrySendError::TooLarge`] and
    /// recycles the slot (if recycling fails, the slot leaks).  A length of
    /// zero publishes a valid empty message.
    ///
    /// `T` cannot borrow from the buffer (the closure is higher-ranked over
    /// the slice lifetime), so no borrow can escape into the published
    /// message.
    ///
    /// # Panics and unwinding
    ///
    /// If the closure panics, the reservation is cancelled during unwinding
    /// (or leaked if recycling fails).  No partial message is published and
    /// the channel remains usable.  No `catch_unwind` is used inside the
    /// library; the cleanup is a drop guard.
    ///
    /// # Errors
    ///
    /// Returns the same errors as [`Channel::try_send`], including
    /// [`TrySendError::TooLarge`] for a returned length greater than
    /// `slot_size`.
    pub fn send_with<T, F>(&self, f: F) -> Result<T, TrySendError>
    where
        F: for<'a> FnOnce(&'a mut [u8]) -> (usize, T),
    {
        let mut buffer: *mut c_void = ptr::null_mut();
        let mut capacity: u64 = 0;
        let mut ticket = ffi::mpmc_shm_ticket {
            owner: ptr::null_mut(),
            slot: 0,
        };

        // SAFETY: `inner` is live and the three out-parameters are valid for
        // the call.  On success the C function returns an owned reservation.
        let status = unsafe {
            ffi::mpmc_shm_try_reserve(self.inner.as_ptr(), &mut buffer, &mut capacity, &mut ticket)
        };
        if status != ffi::status::OK {
            return Err(send_error(status));
        }

        let reservation = Reservation {
            channel: self,
            ticket,
            armed: true,
        };

        let Some(data) = NonNull::new(buffer.cast::<u8>()) else {
            // The C contract says a successful reserve is non-null.  If a
            // future C implementation violates that, recycle and report a
            // corrupt channel instead of constructing an invalid slice.
            let _ = reservation.cancel();
            return Err(TrySendError::Corrupt);
        };

        let (len, value) = {
            // SAFETY: on success the C function provides a writable buffer of
            // `capacity` bytes (the configured slot size).  The protocol
            // guarantees that every slot byte is initialized.  The borrow
            // ends before the reservation is published or cancelled.
            let slot = unsafe { slice::from_raw_parts_mut(data.as_ptr(), capacity as usize) };
            f(slot)
        };

        if len as u64 > self.slot_size {
            // Recycling failure leaks the slot, exactly like the C path.
            let _ = reservation.cancel();
            return Err(TrySendError::TooLarge);
        }

        reservation.publish(len as u64)?;
        Ok(value)
    }

    /// Attempts to receive the next message in publication order.
    ///
    /// Returns `Ok(None)` when no message is available,
    /// `Ok(Some(Message))` when one was delivered, and an error for a
    /// removed, corrupt, exhausted, or forked channel.  The returned message
    /// borrows this channel and releases its slot on drop.
    ///
    /// [`TryRecvError::Removed`] means two observations: a pop returned
    /// empty, and then the retirement flag was observed.  It is neither a
    /// joint snapshot nor terminal; a reservation admitted before retirement
    /// may still publish, and a later receive may observe it.  After seeing
    /// retirement the C layer makes one more pop attempt; that message, if
    /// any, is returned instead of the error.  A final drain requires
    /// producer quiescence.
    ///
    /// # Errors
    ///
    /// See [`TryRecvError`].
    pub fn try_recv(&self) -> Result<Option<Message<'_>>, TryRecvError> {
        let mut raw = ffi::mpmc_shm_message {
            owner: ptr::null_mut(),
            slot: 0,
            len: 0,
            data: ptr::null(),
        };
        // SAFETY: `inner` is live and `raw` is a valid, writable
        // out-parameter.  On success the C function fills `raw` with an
        // owned message token.
        let status = unsafe { ffi::mpmc_shm_try_recv(self.inner.as_ptr(), &mut raw) };
        match status {
            ffi::status::OK => {
                if raw.data.is_null() || raw.len > self.slot_size {
                    // Defensive: an accepted descriptor should always be
                    // in range.  Do not construct a slice from it; the
                    // popped slot is leaked.
                    return Err(TryRecvError::Corrupt);
                }
                Ok(Some(Message { channel: self, raw }))
            }
            ffi::status::EMPTY => Ok(None),
            other => Err(recv_error(other)),
        }
    }
}

impl fmt::Debug for Channel {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("Channel")
            .field("capacity", &self.capacity)
            .field("slot_size", &self.slot_size)
            .finish_non_exhaustive()
    }
}

impl Drop for Channel {
    fn drop(&mut self) {
        // SAFETY: `self` is the unique owner of the handle, and messages
        // borrow the channel, so no token or operation can be in flight.
        // A token deliberately leaked with `mem::forget` is abandoned, which
        // the C close path tolerates.
        unsafe { ffi::mpmc_shm_close(self.inner.as_ptr()) };
    }
}

/// A received message that returns its slot to the free queue on drop.
///
/// `Message` is move-only and borrows its [`Channel`] through a shared
/// reference, so the channel cannot be closed while the message is usable.
/// It dereferences to the delivered bytes; the slice is read in place and
/// must not be written.
///
/// Dropping the message releases the slot.  Calling [`std::mem::forget`] on
/// a message ends that borrow without releasing the slot: this is safe but
/// leaks one slot of capacity until the channel is closed, and the fixed
/// queue may then report `NoBuffer` earlier.  The C close path tolerates
/// abandoned tokens, so dropping the channel afterwards is legal.
pub struct Message<'a> {
    channel: &'a Channel,
    raw: ffi::mpmc_shm_message,
}

impl std::ops::Deref for Message<'_> {
    type Target = [u8];

    fn deref(&self) -> &[u8] {
        // SAFETY: `try_recv` only constructs a `Message` with a non-null
        // data pointer and `len <= slot_size`.  The protocol guarantees that
        // every byte of every slot is initialized and that a published
        // payload is immutable while this token is alive.
        unsafe { slice::from_raw_parts(self.raw.data, self.raw.len as usize) }
    }
}

impl fmt::Debug for Message<'_> {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("Message")
            .field("len", &self.raw.len)
            .finish_non_exhaustive()
    }
}

impl Drop for Message<'_> {
    fn drop(&mut self) {
        // SAFETY: this is the unique owner of the message token, and
        // `channel` is alive for `'a`.  The C release consumes the token.
        // A failure (for example an exhausted free queue) leaks the slot by
        // design; `Drop` never panics.
        unsafe { ffi::mpmc_shm_release(self.channel.inner.as_ptr(), &mut self.raw) };
    }
}

/// Drop guard for a writable reservation.
///
/// If the closure in [`Channel::send_with`] panics or returns early, `Drop`
/// cancels the reservation.  `publish` and `cancel` disarm it first because
/// the C functions consume a valid ticket on every path.
struct Reservation<'a> {
    channel: &'a Channel,
    ticket: ffi::mpmc_shm_ticket,
    armed: bool,
}

impl Reservation<'_> {
    fn publish(mut self, len: u64) -> Result<(), TrySendError> {
        self.armed = false;
        // SAFETY: `channel` is live and `ticket` is the valid, unspent
        // reservation returned by `try_reserve`.  A valid ticket is consumed
        // by C on every path, including error paths, so disarming first is
        // correct.  (An impossible `INVALID` status would leak the slot,
        // never double-release it.)
        let status =
            unsafe { ffi::mpmc_shm_publish(self.channel.inner.as_ptr(), &mut self.ticket, len) };
        if status == ffi::status::OK {
            Ok(())
        } else {
            Err(send_error(status))
        }
    }

    fn cancel(mut self) -> Result<(), TrySendError> {
        self.armed = false;
        // SAFETY: as in `publish`; C consumes the ticket before recycling.
        let status = unsafe { ffi::mpmc_shm_cancel(self.channel.inner.as_ptr(), &mut self.ticket) };
        if status == ffi::status::OK {
            Ok(())
        } else {
            Err(send_error(status))
        }
    }
}

impl Drop for Reservation<'_> {
    fn drop(&mut self) {
        if self.armed {
            // SAFETY: the reservation is still owned by this guard and the
            // channel is alive.  Any failure leaks the slot; `Drop` cannot
            // report it and must not panic.
            unsafe {
                ffi::mpmc_shm_cancel(self.channel.inner.as_ptr(), &mut self.ticket);
            }
        }
    }
}

/// Returns true for a name accepted by the public C API.
fn valid_name(name: &str) -> bool {
    let bytes = name.as_bytes();
    !bytes.is_empty()
        && bytes.len() <= MAX_NAME_BYTES
        && !bytes.contains(&b'/')
        && !bytes.contains(&0)
        && bytes != b"."
        && bytes != b".."
}

/// Mirrors the default C geometry check for an early error.
fn mapping_bytes(slots: u64, slot_size: u64) -> Option<u64> {
    let stride = align_up(slot_size, SLOT_ALIGN)?;
    let data_end = DATA_OFFSET.checked_add(slots.checked_mul(stride)?)?;
    let dataq_off = align_up(data_end, SLOT_ALIGN)?.checked_add(GUARD_BYTES)?;
    let queue_bytes = QUEUE_HEADER_BYTES.checked_add(slots.checked_mul(QUEUE_SLOT_BYTES)?)?;
    let dataq_end = dataq_off.checked_add(queue_bytes)?;
    let freeq_off = align_up(dataq_end, SLOT_ALIGN)?.checked_add(GUARD_BYTES)?;
    freeq_off.checked_add(queue_bytes)
}

fn align_up(value: u64, align: u64) -> Option<u64> {
    let remainder = value % align;
    if remainder == 0 {
        Some(value)
    } else {
        value.checked_add(align - remainder)
    }
}

fn connect_error(status: c_int) -> ConnectError {
    match status {
        ffi::status::INVALID_NAME => ConnectError::InvalidName,
        ffi::status::INVALID_CONFIG => ConnectError::InvalidConfig,
        ffi::status::TRUST_NOT_DECLARED => ConnectError::TrustNotDeclared,
        ffi::status::TIMEOUT => ConnectError::Timeout,
        ffi::status::BUSY => ConnectError::Busy,
        ffi::status::MISMATCH => ConnectError::Mismatch,
        ffi::status::VERSION_MISMATCH => ConnectError::VersionMismatch,
        ffi::status::PERMISSION => ConnectError::Permission,
        ffi::status::UNSUPPORTED => ConnectError::Unsupported,
        ffi::status::NO_SPACE => ConnectError::NoSpace,
        ffi::status::CORRUPT => ConnectError::Corrupt,
        ffi::status::NAME_COLLISION => ConnectError::NameCollision,
        ffi::status::IO => ConnectError::Io,
        ffi::status::INVALID => ConnectError::Corrupt,
        // `NOT_FOUND`, an unexpected status, or a null handle with `OK`:
        // report an I/O failure rather than exposing a raw code.
        _ => ConnectError::Io,
    }
}

fn remove_error(status: c_int) -> RemoveError {
    match status {
        ffi::status::INVALID_NAME => RemoveError::InvalidName,
        ffi::status::TIMEOUT => RemoveError::Timeout,
        ffi::status::BUSY => RemoveError::Busy,
        ffi::status::MISMATCH => RemoveError::Mismatch,
        ffi::status::VERSION_MISMATCH => RemoveError::VersionMismatch,
        ffi::status::PERMISSION => RemoveError::Permission,
        ffi::status::UNSUPPORTED => RemoveError::Unsupported,
        ffi::status::NO_SPACE => RemoveError::NoSpace,
        ffi::status::CORRUPT => RemoveError::Corrupt,
        ffi::status::NAME_COLLISION => RemoveError::NameCollision,
        ffi::status::IO => RemoveError::Io,
        // `NOT_FOUND` (handled as success before this) or an unexpected
        // status.
        _ => RemoveError::Io,
    }
}

fn send_error(status: c_int) -> TrySendError {
    match status {
        ffi::status::NO_BUFFER => TrySendError::NoBuffer,
        ffi::status::TOO_LARGE => TrySendError::TooLarge,
        ffi::status::EXHAUSTED => TrySendError::Exhausted,
        ffi::status::REMOVED => TrySendError::Removed,
        ffi::status::FORKED => TrySendError::Forked,
        ffi::status::INVALID => TrySendError::Corrupt,
        // `CORRUPT` or an unexpected status: the safe wrapper cannot recover
        // a meaningful message from it.
        _ => TrySendError::Corrupt,
    }
}

fn recv_error(status: c_int) -> TryRecvError {
    match status {
        ffi::status::EXHAUSTED => TryRecvError::Exhausted,
        ffi::status::REMOVED => TryRecvError::Removed,
        ffi::status::FORKED => TryRecvError::Forked,
        // `CORRUPT`, `INVALID`, or an unexpected status.
        _ => TryRecvError::Corrupt,
    }
}

#[cfg(test)]
mod layout_tests {
    use super::mapping_bytes;

    #[test]
    fn mapping_matches_the_c_and_lean_layout_table() {
        // Same independently evaluated table as bindings/c/tests/test_shm_core.c.
        assert_eq!(mapping_bytes(2, 1), Some(71_168));
        assert_eq!(mapping_bytes(4096, 64), Some(1_643_264));
        assert_eq!(mapping_bytes(4096, 4096), Some(17_896_192));
        assert_eq!(mapping_bytes(256, 1_048_576), Some(268_571_392));
        assert_eq!(mapping_bytes(16_777_216, 1), Some(6_442_521_344));
        assert_eq!(mapping_bytes(2, 1_073_741_824), Some(2_147_554_560));
    }
}
