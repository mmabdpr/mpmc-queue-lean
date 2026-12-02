// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0
// The contents of this file are subject to the Common Public Attribution
// License Version 1.0 (the "License"); you may not use this file except in
// compliance with the License. You may obtain a copy of the License at
// https://opensource.org/license/cpal-1-0.
// The Original Code is mpmc-lean. The Initial Developer is Mohammad Mahdi
// Abdollahpour. See LICENSE and NOTICE.

//! Named, same-machine channels of fixed-size slots.
//!
//! A channel is a bounded MPMC FIFO shared by ordinary processes. There is no
//! broker, daemon, socket, or helper thread. The hot path does not allocate or
//! take a lock.
//!
//! # Safety contract
//!
//! [`Channel::connect`] is safe only when every process that can attach is
//! protocol-conforming: it uses this API, never writes a published payload or
//! a live reservation, never forges a token, never mutates channel metadata,
//! and keeps every slot byte initialized. A C or C++ peer must not copy
//! indeterminate bytes or leave an uninitialized tail; [`Channel::send_with`]
//! exposes the whole slot as `&mut [u8]`. Mode `0600` and the ownership check
//! keep other users out, but a malicious same-UID peer is outside the
//! guarantee. State the contract with [`Config::trust_peers`].
//!
//! A channel is ephemeral across a gap with no live handles. The last clean
//! close tries to unlink; the next connect reclaims a crashed object only when
//! its ownership prefix authenticates.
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
use std::ops::ControlFlow;
use std::os::raw::{c_char, c_int, c_void};
use std::ptr::{self, NonNull};
use std::slice;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::time::Duration;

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
    /// The only v1 mode: same-user, protocol-conforming peers. See the module
    /// documentation for the exact contract and its limits.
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
    /// Every process that can attach must be protocol-conforming. Mode `0600`
    /// and the ownership check keep other users out, but a malicious same-UID
    /// peer is outside the safety guarantee. Without this call, `connect`
    /// returns [`ConnectError::TrustNotDeclared`].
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
    /// A name collision during creation; not proof of a different scope.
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
            Self::NameCollision => "name collision during creation",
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

/// Error returned by [`Message::release`].
#[non_exhaustive]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ReleaseError {
    /// The free-queue publication horizon is exhausted; the slot leaked.
    Exhausted,
    /// The descriptor, slot, or channel state is inconsistent.
    Corrupt,
    /// The message was inherited across `fork` and is not usable in the child.
    Forked,
    /// The native release returned an unexpected status.
    Other,
}

impl fmt::Display for ReleaseError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        let text = match self {
            Self::Exhausted => "the free-queue publication horizon is exhausted",
            Self::Corrupt => "the message or channel state is inconsistent",
            Self::Forked => "the message was inherited across fork",
            Self::Other => "the native release returned an unexpected status",
        };
        f.write_str(text)
    }
}

impl std::error::Error for ReleaseError {}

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
    /// A name collision during creation; not proof of a different scope.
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
            Self::NameCollision => "name collision during creation",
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
        recycle_failures: AtomicU64::new(0),
    })
}

/// A handle to a named shared-memory channel.
///
/// `Channel` is `Send + Sync`; all operations take `&self`. It is not `Clone`:
/// connect again for an independent lifetime, or share it with `Arc`. A
/// [`Message`] borrows the channel, so the mapping cannot be released while the
/// message is alive. After `fork`, inherited handles are unusable. A
/// multithreaded child must `exec` or `_exit`; a single-threaded child may close
/// and reconnect.
pub struct Channel {
    inner: NonNull<ffi::mpmc_shm>,
    capacity: u64,
    slot_size: u64,
    recycle_failures: AtomicU64,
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
    /// nor `..`. A stale crashed channel is reclaimed only when its ownership
    /// prefix authenticates; otherwise this fails closed with
    /// [`ConnectError::Corrupt`], [`ConnectError::Mismatch`], or
    /// [`ConnectError::VersionMismatch`]. The handle supports both directions
    /// and is `Send + Sync`, not `Clone`.
    ///
    /// # Errors
    ///
    /// [`ConnectError::InvalidName`], [`ConnectError::TrustNotDeclared`], and
    /// the other variants of [`ConnectError`].
    pub fn connect(name: &str, config: Config) -> Result<Self, ConnectError> {
        connect_impl(name, config)
    }

    /// Marks a channel for retirement.
    ///
    /// With no live handle, this also unlinks the object. Otherwise sends and
    /// reservations return [`TrySendError::Removed`]; existing reservations
    /// may still publish, and receives drain queued messages first. Removing
    /// a missing name is success. A final drain needs producer quiescence.
    ///
    /// # Errors
    ///
    /// [`RemoveError::InvalidName`] and mapped C failures such as an
    /// unauthenticated object or lock timeout.
    pub fn remove(name: &str) -> Result<(), RemoveError> {
        name_op(name, ffi::mpmc_shm_remove)
    }

    /// Recovers a creator that died after writing the recovery witness but
    /// before committing the ownership prefix.
    ///
    /// A ready or authenticated channel is never touched; use
    /// [`Channel::remove`]. A missing object is success.
    ///
    /// # Errors
    ///
    /// [`RemoveError`] for an invalid name, a live creator/holder, a replaced
    /// sidecar, or a corrupt object.
    pub fn recover(name: &str) -> Result<(), RemoveError> {
        name_op(name, ffi::mpmc_shm_recover)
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
    /// The closure gets the whole slot and may read stale but initialized
    /// bytes. A returned length above `slot_size` returns
    /// [`TrySendError::TooLarge`] and recycles or leaks the slot; zero
    /// publishes an empty message. `T` cannot borrow from the buffer, so no
    /// borrow escapes into the published message.
    ///
    /// If the closure panics, the reservation is cancelled during unwinding,
    /// or leaked if recycling fails. No partial message is published.
    ///
    /// # Errors
    ///
    /// Same as [`Channel::try_send`], including [`TrySendError::TooLarge`].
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

    /// Failed native slot recycles observed by this handle.
    ///
    /// A release failure consumes the token and leaks that slot for the
    /// channel's remaining generation; this counter makes the leak
    /// observable, including failures on panic unwinding.
    #[must_use]
    pub fn recycle_failures(&self) -> u64 {
        self.recycle_failures.load(Ordering::Relaxed)
    }

    fn release_failure(&self, error: ReleaseError) -> ReleaseError {
        self.recycle_failures.fetch_add(1, Ordering::Relaxed);
        error
    }

    /// Attempts to receive the next message in publication order.
    ///
    /// Returns `Ok(None)` when empty, or `Ok(Some(Message))`; the message
    /// borrows this channel and releases its slot on drop.
    /// [`TryRecvError::Removed`] is not terminal: a reservation admitted before
    /// retirement may still publish, and a later receive may observe it.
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
                    self.recycle_failures.fetch_add(1, Ordering::Relaxed);
                    return Err(TryRecvError::Corrupt);
                }
                Ok(Some(Message { channel: self, raw }))
            }
            ffi::status::EMPTY => Ok(None),
            other => Err(recv_error(other)),
        }
    }

    /// Starts a lazy, destructive consumer recipe.
    ///
    /// The recipe borrows this channel, so the mapping cannot be closed while
    /// a terminal is running.  A terminal creates no payload copy and holds
    /// each native message token only while the filter/action reads it.
    /// Rejected messages are released and are not visible to another consumer.
    #[must_use = "a consume recipe does nothing without a terminal"]
    pub fn consume(&self) -> Consume<'_, fn(&[u8]) -> bool> {
        Consume {
            channel: self,
            filter: accept_all as fn(&[u8]) -> bool,
            take: None,
            attempt_budget: None,
            stop: None,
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
/// An inherited view is not usable after `fork`. It dereferences to the
/// delivered bytes; the slice is read in place and must not be written.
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

impl Message<'_> {
    /// Release the message slot with an explicit status.
    ///
    /// `Drop` remains the fallback and discards a recycle failure. Use this
    /// method when a leaked slot must be observable, for example on the final
    /// received chunk of a long transfer.
    pub fn release(self) -> Result<(), ReleaseError> {
        let channel = self.channel;
        let mut raw = self.raw;
        std::mem::forget(self);
        // SAFETY: this is the unique owner of the message token, and
        // `channel` is alive for the borrow's lifetime. The C release
        // consumes the token exactly once.
        let status = unsafe { ffi::mpmc_shm_release(channel.inner.as_ptr(), &mut raw) };
        match status {
            ffi::status::OK => Ok(()),
            ffi::status::EXHAUSTED => Err(channel.release_failure(ReleaseError::Exhausted)),
            ffi::status::CORRUPT => Err(channel.release_failure(ReleaseError::Corrupt)),
            ffi::status::FORKED => Err(channel.release_failure(ReleaseError::Forked)),
            _ => Err(channel.release_failure(ReleaseError::Other)),
        }
    }
}

impl Drop for Message<'_> {
    fn drop(&mut self) {
        // SAFETY: this is the unique owner of the message token, and
        // `channel` is alive for `'a`.  The C release consumes the token.
        // A failure (for example an exhausted free queue) leaks the slot by
        // design; `Drop` never panics.
        let status = unsafe { ffi::mpmc_shm_release(self.channel.inner.as_ptr(), &mut self.raw) };
        if status != ffi::status::OK {
            self.channel
                .recycle_failures
                .fetch_add(1, Ordering::Relaxed);
        }
    }
}

/// A predicate used by [`Consume::keep_if`].
///
/// Implemented for every closure `Fn(&[u8]) -> bool`.  It receives the
/// published bytes in place; it may inspect them but cannot return or retain a
/// borrow of them through this trait.
pub trait ByteFilter {
    /// Returns true when the message should reach the action.
    fn accept(&self, bytes: &[u8]) -> bool;
}

impl<F> ByteFilter for F
where
    F: for<'m> Fn(&'m [u8]) -> bool,
{
    fn accept(&self, bytes: &[u8]) -> bool {
        self(bytes)
    }
}

struct And<A, B> {
    a: A,
    b: B,
}

impl<A: ByteFilter, B: ByteFilter> ByteFilter for And<A, B> {
    fn accept(&self, bytes: &[u8]) -> bool {
        self.a.accept(bytes) && self.b.accept(bytes)
    }
}

struct FnFilter<G>(G);

impl<G> ByteFilter for FnFilter<G>
where
    G: for<'m> Fn(&'m [u8]) -> bool,
{
    fn accept(&self, bytes: &[u8]) -> bool {
        (self.0)(bytes)
    }
}

/// Non-fatal end of one non-blocking or blocking drain.
#[non_exhaustive]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum DrainStatus {
    /// A take limit was satisfied.
    Completed,
    /// The action, a stop flag, or a stop predicate ended the drain.
    Stopped,
    /// The attempt budget was exhausted.
    AttemptBudget,
    /// The queue was empty.  This is an observation, not end-of-stream.
    Empty,
    /// The channel was retired.  This is an observation; a reservation
    /// admitted before retirement may still publish.
    Removed,
}

impl DrainStatus {
    /// True for normal observations and false for faults.
    #[must_use]
    pub fn is_ok(self) -> bool {
        matches!(
            self,
            Self::Completed | Self::Stopped | Self::AttemptBudget | Self::Empty | Self::Removed
        )
    }
}

/// Counters and stop reason for one drain.
///
/// `stop` is `Some` only when the action returned `ControlFlow::Break`.
/// `releases` counts successful native recycles; a release failure is returned
/// as [`DrainError::Release`] or [`DrainError::StopRelease`] and stops the run.
#[must_use = "inspect the drain result"]
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct DrainOutcome<E = ()> {
    /// Terminal observation.
    pub status: DrainStatus,
    /// Receive calls, including rejected and empty scans.
    pub attempts: u64,
    /// Successful native receives.
    pub receives: u64,
    /// Messages that passed the filters and reached the action.
    pub matches: u64,
    /// Successful native releases.
    pub releases: u64,
    /// True when a take limit was reached.
    pub take_satisfied: bool,
    /// Value supplied by `ControlFlow::Break`; `None` for ordinary completion.
    pub stop: Option<E>,
}

/// A receive, release, or combined stop/release failure.
#[non_exhaustive]
#[derive(Debug)]
pub enum DrainError<E> {
    /// A receive or terminal receive state failed.
    Receive(TryRecvError),
    /// A release failed after a delivered message.
    Release(ReleaseError),
    /// The action stopped and the subsequent release also failed.  Both
    /// outcomes are preserved; the token was not retried.  The failed recycle
    /// is also counted by [`Channel::recycle_failures`].
    StopRelease {
        /// Value supplied by `ControlFlow::Break`.
        stop: E,
        /// Native recycle failure.
        release: ReleaseError,
    },
}

impl<E: fmt::Debug> fmt::Display for DrainError<E> {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::Receive(error) => write!(f, "receive failed: {error}"),
            Self::Release(error) => write!(f, "release failed: {error}"),
            Self::StopRelease { release, .. } => {
                write!(f, "release failed after action stop: {release}")
            }
        }
    }
}

impl<E: fmt::Debug> std::error::Error for DrainError<E> {}

/// A lazy destructive consumer recipe over one [`Channel`].
///
/// Build it with [`Channel::consume`], add [`keep_if`](Self::keep_if)
/// predicates, an optional [`take`](Self::take), and a terminal such as
/// [`try_for_each`](Self::try_for_each).  The recipe borrows the channel, so
/// the mapping cannot close while a terminal runs.
#[must_use = "a consume recipe does nothing without a terminal"]
pub struct Consume<'a, F = fn(&[u8]) -> bool> {
    channel: &'a Channel,
    filter: F,
    take: Option<u64>,
    attempt_budget: Option<u64>,
    stop: Option<&'a AtomicBool>,
}

impl<'a, F> Consume<'a, F>
where
    F: ByteFilter + 'a,
{
    /// Adds a destructive filter.  Messages that do not pass are released and
    /// are not available to any other consumer.
    #[must_use = "a consume recipe does nothing without a terminal"]
    pub fn keep_if<G>(self, filter: G) -> Consume<'a, impl ByteFilter + 'a>
    where
        G: for<'m> Fn(&'m [u8]) -> bool + 'a,
    {
        Consume {
            channel: self.channel,
            filter: And {
                a: self.filter,
                b: FnFilter(filter),
            },
            take: self.take,
            attempt_budget: self.attempt_budget,
            stop: self.stop,
        }
    }

    /// Counts matches after the keep-if predicates.  `take(0)` receives
    /// nothing.
    #[must_use = "a consume recipe does nothing without a terminal"]
    pub fn take(mut self, matches: u64) -> Self {
        self.take = Some(matches);
        self
    }

    /// Bounds receive calls, including rejected and empty scans.  It is not a
    /// match limit.  A non-blocking terminal defaults to `capacity + 1`; a
    /// blocking terminal is unlimited unless this is set.
    #[must_use = "a consume recipe does nothing without a terminal"]
    pub fn attempt_budget(mut self, attempts: u64) -> Self {
        self.attempt_budget = Some(attempts);
        self
    }

    /// Cancellation flag checked between receive attempts.  The flag must
    /// outlive the terminal; the borrow checker enforces that.
    #[must_use = "a consume recipe does nothing without a terminal"]
    pub fn stop_flag(mut self, flag: &'a AtomicBool) -> Self {
        self.stop = Some(flag);
        self
    }

    fn stop_requested(&self) -> bool {
        self.stop.is_some_and(|flag| flag.load(Ordering::Relaxed))
    }

    /// Non-blocking terminal.  Releases every slot it still owns before
    /// returning.  A callback panic releases through [`Message`]'s drop guard
    /// and then propagates.
    ///
    /// # Errors
    ///
    /// [`DrainError::Receive`] for exhausted, corrupt, or forked receives;
    /// [`DrainError::Release`] for a recycle failure; and
    /// [`DrainError::StopRelease`] when the action stops and release fails.
    ///
    /// The callback runs under a higher-ranked lifetime bound.  It cannot
    /// store the slice for use after the callback:
    ///
    /// ```compile_fail
    /// use mpmc_lean::shm::{Channel, Config, Peers};
    /// use std::ops::ControlFlow;
    ///
    /// # fn main() -> Result<(), Box<dyn std::error::Error>> {
    /// let config = Config::new(4, 64)?.trust_peers(Peers::SameUid);
    /// let channel = Channel::connect("rust-fluent-compile-fail", config)?;
    /// let mut stored: Option<&[u8]> = None;
    /// channel.consume().try_for_each(|bytes| {
    ///     stored = Some(bytes);
    ///     ControlFlow::<()>::Continue(())
    /// })?;
    /// # Ok(())
    /// # }
    /// ```
    pub fn try_for_each<A, E>(&self, action: A) -> Result<DrainOutcome<E>, DrainError<E>>
    where
        A: for<'m> FnMut(&'m [u8]) -> ControlFlow<E>,
    {
        self.run(action, false)
    }

    /// Blocking terminal.  Backs off on an empty queue; a stop flag or action
    /// stop ends the run.  It never sleeps while a message is available.
    ///
    /// # Errors
    ///
    /// The same variants as [`Consume::try_for_each`].
    pub fn for_each<A, E>(&self, action: A) -> Result<DrainOutcome<E>, DrainError<E>>
    where
        A: for<'m> FnMut(&'m [u8]) -> ControlFlow<E>,
    {
        self.run(action, true)
    }

    fn run<A, E>(&self, mut action: A, blocking: bool) -> Result<DrainOutcome<E>, DrainError<E>>
    where
        A: for<'m> FnMut(&'m [u8]) -> ControlFlow<E>,
    {
        let mut outcome: DrainOutcome<E> = DrainOutcome {
            status: DrainStatus::Completed,
            attempts: 0,
            receives: 0,
            matches: 0,
            releases: 0,
            take_satisfied: false,
            stop: None,
        };

        if self.take == Some(0) {
            outcome.take_satisfied = true;
            return Ok(outcome);
        }

        let unlimited = self.attempt_budget.is_none() && blocking;
        let budget = self
            .attempt_budget
            .unwrap_or_else(|| self.channel.capacity().saturating_add(1));
        let initial_backoff = Duration::from_micros(50);
        let max_backoff = Duration::from_micros(200);
        let mut backoff = initial_backoff;
        let mut spins = 0u32;

        loop {
            if let Some(limit) = self.take {
                if outcome.matches >= limit {
                    outcome.status = DrainStatus::Completed;
                    outcome.take_satisfied = true;
                    return Ok(outcome);
                }
            }
            if self.stop_requested() {
                outcome.status = DrainStatus::Stopped;
                return Ok(outcome);
            }
            if !unlimited && outcome.attempts >= budget {
                outcome.status = DrainStatus::AttemptBudget;
                return Ok(outcome);
            }

            outcome.attempts += 1;
            match self.channel.try_recv() {
                Ok(None) => {
                    outcome.status = DrainStatus::Empty;
                    if !blocking {
                        return Ok(outcome);
                    }
                    if self.stop_requested() {
                        outcome.status = DrainStatus::Stopped;
                        return Ok(outcome);
                    }
                    if !unlimited && outcome.attempts >= budget {
                        outcome.status = DrainStatus::AttemptBudget;
                        return Ok(outcome);
                    }
                    if spins < 64 {
                        spins += 1;
                        std::thread::yield_now();
                    } else {
                        std::thread::sleep(backoff);
                        if backoff < max_backoff {
                            backoff *= 2;
                            if backoff > max_backoff {
                                backoff = max_backoff;
                            }
                        }
                    }
                }
                Err(TryRecvError::Removed) => {
                    outcome.status = DrainStatus::Removed;
                    return Ok(outcome);
                }
                Err(error) => return Err(DrainError::Receive(error)),
                Ok(Some(message)) => {
                    outcome.receives += 1;
                    if !self.filter.accept(&message) {
                        message.release().map_err(DrainError::Release)?;
                        outcome.releases += 1;
                        spins = 0;
                        backoff = initial_backoff;
                        continue;
                    }

                    outcome.matches += 1;
                    let control = action(&message);
                    let released = message.release();
                    match control {
                        ControlFlow::Continue(()) => {
                            released.map_err(DrainError::Release)?;
                            outcome.releases += 1;
                            spins = 0;
                            backoff = initial_backoff;
                        }
                        ControlFlow::Break(stop) => {
                            return match released {
                                Ok(()) => {
                                    outcome.releases += 1;
                                    outcome.status = DrainStatus::Stopped;
                                    outcome.stop = Some(stop);
                                    outcome.take_satisfied =
                                        self.take.is_some_and(|limit| outcome.matches >= limit);
                                    Ok(outcome)
                                }
                                Err(release) => Err(DrainError::StopRelease { stop, release }),
                            };
                        }
                    }
                }
            }
        }
    }
}

fn accept_all(_bytes: &[u8]) -> bool {
    true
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

fn name_op(
    name: &str,
    op: unsafe extern "C" fn(*const c_char, *mut c_int) -> c_int,
) -> Result<(), RemoveError> {
    if !valid_name(name) {
        return Err(RemoveError::InvalidName);
    }
    let c_name = CString::new(name).map_err(|_| RemoveError::InvalidName)?;
    let mut status: c_int = ffi::status::OK;
    // SAFETY: `c_name` is a NUL-terminated owned string and `status` is a
    // valid out-parameter. The call does not retain either pointer.
    let returned = unsafe { op(c_name.as_ptr(), &mut status) };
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
