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
use std::time::{Duration, Instant};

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

/// The compiled 16-byte atomic backend after the runtime CPU capability gate.
///
/// This reports the instruction sequence in use; it is not a proof of
/// lock-freedom, wait-freedom, or liveness.  The baseline arm64 LL/SC path is
/// functional but experimental: concurrent producers can invalidate one
/// another's pending store-exclusive pair.
#[non_exhaustive]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum AtomicBackend {
    /// No supported lock-free 16-byte atomic backend is available.
    Unavailable,
    /// x86-64 `CMPXCHG16B`.
    X86_64Cmpxchg16b,
    /// `AArch64` LSE atomic instructions (including `CASP`).
    Arm64Lse,
    /// `AArch64` baseline `LL/SC` sequence; functional but experimental.
    Arm64LlscExperimental,
}

/// Reports the compiled 16-byte atomic backend.
///
/// The answer is fixed for the loaded native library.  An unknown value from
/// a future native build is reported as [`AtomicBackend::Unavailable`].
#[must_use]
pub fn atomic_backend() -> AtomicBackend {
    // SAFETY: the function has no arguments, returns an enum as an `int`, and
    // touches no caller-owned memory.
    classify_atomic_backend(unsafe { ffi::mpmc_shm_atomic_backend_class() })
}

/// Maps a native backend class to the public enum.
fn classify_atomic_backend(class: c_int) -> AtomicBackend {
    match class {
        ffi::atomic_backend::X86_64_CMPXCHG16B => AtomicBackend::X86_64Cmpxchg16b,
        ffi::atomic_backend::ARM64_LSE => AtomicBackend::Arm64Lse,
        ffi::atomic_backend::ARM64_LLSC_EXPERIMENTAL => AtomicBackend::Arm64LlscExperimental,
        // `UNAVAILABLE` and any unknown future value.
        _ => AtomicBackend::Unavailable,
    }
}

/// A validated channel geometry plus the required trust declaration.
///
/// Build it with [`Config::new`] and state the trust contract with
/// [`Config::trust_peers`].  A configuration without that declaration is
/// rejected by [`Channel::connect`] with
/// [`ConnectError::TrustNotDeclared`].  `Config` is `Clone` but not `Copy`;
/// [`Channel::connect`] takes it by value, so clone it to reuse the same
/// configuration.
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
        if total > MAX_MAPPING_BYTES {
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

/// Error returned by [`Message::requeue`].
///
/// Every variant consumes the Rust [`Message`] wrapper; the native token is
/// never retried as a release or a second requeue.  A native slot is definitely
/// leaked only for the accepted [`Self::Exhausted`] and [`Self::Corrupt`]
/// failures; [`Self::Invalid`] and [`Self::Forked`] are rejected without native
/// consumption, and [`Self::Other`] leaves native consumption unknown.  Every
/// failed requeue is counted by [`Channel::recycle_failures`].
#[non_exhaustive]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum RequeueError {
    /// The data queue's publication horizon is exhausted.  The native token
    /// was consumed and the slot was abandoned.
    Exhausted,
    /// The descriptor, slot, or channel state is inconsistent.  The native
    /// token was consumed and the slot was abandoned.
    Corrupt,
    /// The token owner or slot was rejected as invalid.  The native token was
    /// not consumed, but the wrapper abandons it rather than retrying.
    Invalid,
    /// The message was inherited across `fork` and is not usable in the child.
    /// The native token was not consumed, but the wrapper abandons it.
    Forked,
    /// The native requeue returned an unexpected status.  The wrapper abandons
    /// the token rather than disposing of it twice.
    Other,
}

impl fmt::Display for RequeueError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        let text = match self {
            Self::Exhausted => "the data-queue publication horizon is exhausted",
            Self::Corrupt => "the message or channel state is inconsistent",
            Self::Invalid => "the native requeue rejected the token",
            Self::Forked => "the message was inherited across fork",
            Self::Other => "the native requeue returned an unexpected status",
        };
        f.write_str(text)
    }
}

impl std::error::Error for RequeueError {}

/// Error returned by [`Channel::remove`], [`Channel::recover`], and
/// [`Channel::remove_if_generation`].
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

fn connect_impl(
    name: &str,
    slots: u64,
    slot_size: u64,
    trusted: bool,
) -> Result<Channel, ConnectError> {
    if !valid_name(name) {
        return Err(ConnectError::InvalidName);
    }
    if !trusted {
        return Err(ConnectError::TrustNotDeclared);
    }
    let c_name = CString::new(name).map_err(|_| ConnectError::InvalidName)?;
    let raw_config = ffi::mpmc_shm_config {
        size: u32::try_from(std::mem::size_of::<ffi::mpmc_shm_config>())
            .expect("the FFI config size fits u32"),
        peers: ffi::PEERS_SAME_UID,
        slots,
        slot_size,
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
    // The public contract hands the validated `Config` to the channel by value.
    // Taking a reference or restoring `Copy` would change that move semantics,
    // so this exact lint is the false positive relative to the API contract.
    #[allow(clippy::needless_pass_by_value)]
    pub fn connect(name: &str, config: Config) -> Result<Self, ConnectError> {
        let Config {
            slots,
            slot_size,
            trusted,
        } = config;
        connect_impl(name, slots, slot_size, trusted)
    }

    /// Marks a channel for retirement.
    ///
    /// With no live handle, this also unlinks the object. Otherwise sends and
    /// reservations return [`TrySendError::Removed`]; existing reservations
    /// may still publish, and receives drain queued messages first. Removing
    /// a missing name is success. A final drain needs publisher and requeuer quiescence.
    ///
    /// # Errors
    ///
    /// [`RemoveError::InvalidName`] and mapped C failures such as an
    /// unauthenticated object or lock timeout.
    pub fn remove(name: &str) -> Result<(), RemoveError> {
        name_op(name, ffi::mpmc_shm_remove)
    }

    /// Marks or unlinks only the channel generation named by `generation`.
    ///
    /// The check and the mutation are serialized by the native namespace
    /// lock and authenticated ownership-prefix checks.  A different
    /// generation returns [`RemoveError::Mismatch`] and is left untouched; a
    /// missing name is success, matching [`Channel::remove`].  An unready or
    /// incompatible matching object is rejected instead of inheriting
    /// `remove`'s orphan cleanup.
    ///
    /// `generation` is the value returned by [`Channel::generation`],
    /// converted to the native `(lo, hi)` nonce pair.  The caller is
    /// responsible for checking that the nonce still identifies the channel
    /// it intends to retire; a concurrent recreation is fenced by the native
    /// call.
    ///
    /// # Errors
    ///
    /// [`RemoveError::InvalidName`] and mapped C failures, notably
    /// [`RemoveError::Mismatch`] for a different existing generation.
    ///
    /// # Panics
    ///
    /// Panics only if a 64-bit nonce half cannot be represented on the target;
    /// the supported x86-64 and `AArch64` targets cannot hit this.
    pub fn remove_if_generation(name: &str, generation: u128) -> Result<(), RemoveError> {
        if !valid_name(name) {
            return Err(RemoveError::InvalidName);
        }
        let c_name = CString::new(name).map_err(|_| RemoveError::InvalidName)?;
        let nonce = ffi::mpmc_shm_nonce {
            lo: u64::try_from(generation & u128::from(u64::MAX))
                .expect("the low nonce half is masked to u64"),
            hi: u64::try_from(generation >> 64).expect("the high nonce half fits u64"),
        };
        let mut status: c_int = ffi::status::OK;
        // SAFETY: `c_name` is a NUL-terminated owned string, `nonce` is a
        // plain value, and `status` is a valid out-parameter.  The call does
        // not retain either pointer.
        let returned =
            unsafe { ffi::mpmc_shm_remove_if_generation(c_name.as_ptr(), nonce, &mut status) };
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
        send_status(unsafe { ffi::mpmc_shm_send(self.inner.as_ptr(), pointer, len) })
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
    ///
    /// # Panics
    ///
    /// Panics only if the validated slot size cannot be represented as
    /// `usize`; the supported x86-64 and `AArch64` targets cannot hit this.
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
        send_status(status)?;

        let (reservation, data, capacity) = open_reservation(self, ticket, buffer, capacity)?;

        let (len, value) = {
            // SAFETY: on success the C function provides a writable buffer of
            // `capacity` bytes (the configured slot size).  The protocol
            // guarantees that every slot byte is initialized.  The borrow
            // ends before the reservation is published or cancelled.
            let slot = unsafe { slice::from_raw_parts_mut(data.as_ptr(), capacity) };
            f(slot)
        };

        if len as u64 > self.slot_size {
            // Recycling failure leaks the slot, exactly like the C path.
            drop(reservation);
            return Err(TrySendError::TooLarge);
        }

        reservation.publish(len as u64)?;
        Ok(value)
    }

    /// Counts one abandoned native slot.
    fn note_recycle_failure(&self) {
        self.recycle_failures.fetch_add(1, Ordering::Relaxed);
    }

    /// Counts a native disposition that did not succeed.
    fn note_recycle_status(&self, status: c_int) {
        if status != ffi::status::OK {
            self.note_recycle_failure();
        }
    }

    /// Failed native slot recycles or requeues observed by this handle.
    ///
    /// A failed release or requeue abandons the Rust wrapper and is counted
    /// here.  When the native call consumed the token, the slot leaks for the
    /// channel's remaining generation; rejected or unknown outcomes may leave
    /// native consumption unresolved.  This makes failures observable,
    /// including failures on panic unwinding.
    #[must_use]
    pub fn recycle_failures(&self) -> u64 {
        self.recycle_failures.load(Ordering::Relaxed)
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
            ffi::status::OK => Ok(Some(self.received_message(raw)?)),
            ffi::status::EMPTY => Ok(None),
            other => Err(recv_error(other)),
        }
    }

    /// Wraps an accepted native message descriptor.
    ///
    /// A successful native receive always reports a non-null payload inside
    /// the configured slot size.  A violated contract is reported as a corrupt
    /// channel and counted as a failed recycle; no slice is constructed from
    /// the invalid descriptor.
    fn received_message(&self, raw: ffi::mpmc_shm_message) -> Result<Message<'_>, TryRecvError> {
        if raw.data.is_null() || raw.len > self.slot_size {
            self.note_recycle_failure();
            return Err(TryRecvError::Corrupt);
        }
        Ok(Message { channel: self, raw })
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
            deadline: None,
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
///
/// [`Message::requeue`] returns the message to the data queue without copying
/// its payload and without freeing its slot.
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
        unsafe {
            slice::from_raw_parts(
                self.raw.data,
                usize::try_from(self.raw.len).expect("the message length fits usize"),
            )
        }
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
    ///
    /// # Errors
    ///
    /// Returns [`ReleaseError`] when the native release reports a non-success
    /// status.
    pub fn release(self) -> Result<(), ReleaseError> {
        let channel = self.channel;
        let mut raw = self.raw;
        std::mem::forget(self);
        // SAFETY: this is the unique owner of the message token, and
        // `channel` is alive for the borrow's lifetime. The C release
        // consumes the token exactly once.
        let status = unsafe { ffi::mpmc_shm_release(channel.inner.as_ptr(), &mut raw) };
        channel.note_recycle_status(status);
        release_error(status)
    }

    /// Return the message to the data queue without copying its payload.
    ///
    /// The native token is consumed and its same `(len, slot)` descriptor is
    /// appended as a new publication, so a later receive can observe the same
    /// bytes and length.  The slot is not returned to the free queue.  This is
    /// allowed after the channel is retired, like [`Message::release`]; a
    /// final drain therefore needs both publishers and requeuers to be
    /// quiescent.  Requeuing can deliver a message more than once, so
    /// external side effects must be idempotent or deduplicated.
    ///
    /// This method consumes the message.  It never falls back to a release
    /// and never retries: every error path abandons the wrapper and the native
    /// token is not retried.  A definite native slot leak is limited to the
    /// accepted [`RequeueError::Exhausted`] and [`RequeueError::Corrupt`]
    /// failures; [`RequeueError::Invalid`] and [`RequeueError::Forked`] are
    /// rejected without native consumption, and [`RequeueError::Other`] leaves
    /// native consumption unknown.  Failed attempts are counted by
    /// [`Channel::recycle_failures`].
    ///
    /// # Errors
    ///
    /// See [`RequeueError`].  [`RequeueError::Exhausted`] and
    /// [`RequeueError::Corrupt`] mean the native token was consumed;
    /// [`RequeueError::Invalid`] and [`RequeueError::Forked`] are rejected
    /// without native consumption.  For [`RequeueError::Other`], native
    /// consumption is unknown; the wrapper still abandons the token and never
    /// retries it.
    pub fn requeue(mut self) -> Result<(), RequeueError> {
        let channel = self.channel;
        // SAFETY: this is the unique owner of the message token, and
        // `channel` is alive for the borrow's lifetime.  The C requeue
        // consumes the token exactly once on an accepted path, and the token
        // is abandoned on every error path.
        let status = unsafe { ffi::mpmc_shm_requeue(channel.inner.as_ptr(), &mut self.raw) };
        // The native call was made exactly once; prevent `Drop` from trying a
        // second disposition.  The wrapper is consumed even when the native
        // token was not (FORKED/INVALID), so it can never be retried.
        std::mem::forget(self);
        channel.note_recycle_status(status);
        requeue_error(status)
    }
}

impl Drop for Message<'_> {
    fn drop(&mut self) {
        // SAFETY: this is the unique owner of the message token, and
        // `channel` is alive for `'a`.  The C release consumes the token.
        // A failure (for example an exhausted free queue) leaks the slot by
        // design; `Drop` never panics.
        let status = unsafe { ffi::mpmc_shm_release(self.channel.inner.as_ptr(), &mut self.raw) };
        self.channel.note_recycle_status(status);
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

/// What a disposition terminal does with the message it just observed.
///
/// The disposition is returned while the native message token is still held.
/// The terminal then performs exactly one matching native disposition.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Disposition {
    /// Release the slot and continue with the next message.
    Ack,
    /// Release the slot and stop with [`DrainStatus::Stopped`].
    AckAndStop,
    /// Requeue the same message without copying and stop with
    /// [`DrainStatus::Requeued`].
    Requeue,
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
    /// The configured deadline was reached before the next receive attempt.
    TimedOut,
    /// A disposition action requeued its message and ended the drain.
    Requeued,
}

impl DrainStatus {
    /// True for normal observations and false for faults.
    #[must_use]
    pub fn is_ok(self) -> bool {
        matches!(
            self,
            Self::Completed
                | Self::Stopped
                | Self::AttemptBudget
                | Self::Empty
                | Self::Removed
                | Self::TimedOut
                | Self::Requeued
        )
    }
}

/// Counters and stop reason for one control-flow drain.
///
/// `stop` is `Some` when a `ControlFlow::Break` ended the drain.  A stop flag,
/// deadline, or requeue leaves it `None`.  On a normal (`Ok`) return every
/// received message has exactly one successful release, so `receives ==
/// releases`.  A release failure is returned as [`DrainError::Release`] or
/// [`DrainError::StopRelease`] and stops the run; the failed message is not
/// counted and its slot leaks by design.  The failed native attempt is also
/// counted by [`Channel::recycle_failures`].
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

/// Counters for one disposition-terminal drain.
///
/// `releases` counts successful acknowledgements and `requeues` counts
/// successful zero-copy requeues.  On a normal (`Ok`) return every received
/// message has exactly one successful disposition, so `receives == releases +
/// requeues`.  A release or requeue failure is returned as
/// [`DrainError::Release`], [`DrainError::StopRelease`], or
/// [`DrainError::Requeue`] and stops the run; the failed message is not counted
/// in either counter.  The wrapper is abandoned and never retried; see
/// [`ReleaseError`] and [`RequeueError`] for which native outcomes consume the
/// token.  The failed native attempt is also counted by
/// [`Channel::recycle_failures`].
#[must_use = "inspect the drain result"]
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct DispositionOutcome {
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
    /// Successful zero-copy requeues.
    pub requeues: u64,
    /// True when a take limit was reached.
    pub take_satisfied: bool,
    /// `Some(())` when the action returned [`Disposition::AckAndStop`].
    pub stop: Option<()>,
}

/// Private terminal result carrying both release and requeue counters.  The
/// public control-flow and disposition outcomes have different shapes; adding
/// `requeues` to `DrainOutcome` would break existing struct literals.
#[derive(Debug, Clone, PartialEq, Eq)]
struct RunOutcome<E> {
    status: DrainStatus,
    attempts: u64,
    receives: u64,
    matches: u64,
    releases: u64,
    requeues: u64,
    take_satisfied: bool,
    stop: Option<E>,
}

impl<E> From<RunOutcome<E>> for DrainOutcome<E> {
    fn from(outcome: RunOutcome<E>) -> Self {
        Self {
            status: outcome.status,
            attempts: outcome.attempts,
            receives: outcome.receives,
            matches: outcome.matches,
            releases: outcome.releases,
            take_satisfied: outcome.take_satisfied,
            stop: outcome.stop,
        }
    }
}

impl From<RunOutcome<()>> for DispositionOutcome {
    fn from(outcome: RunOutcome<()>) -> Self {
        Self {
            status: outcome.status,
            attempts: outcome.attempts,
            receives: outcome.receives,
            matches: outcome.matches,
            releases: outcome.releases,
            requeues: outcome.requeues,
            take_satisfied: outcome.take_satisfied,
            stop: outcome.stop,
        }
    }
}

/// Empty-poll spin and capped exponential backoff state for one terminal.
struct Backoff {
    initial: Duration,
    maximum: Duration,
    current: Duration,
    spins: u32,
}

impl Backoff {
    fn new() -> Self {
        let initial = Duration::from_micros(50);
        Self {
            initial,
            maximum: Duration::from_micros(200),
            current: initial,
            spins: 0,
        }
    }

    fn reset(&mut self) {
        self.current = self.initial;
        self.spins = 0;
    }

    fn advance(&mut self) {
        if self.current < self.maximum {
            self.current *= 2;
            if self.current > self.maximum {
                self.current = self.maximum;
            }
        }
    }
}

/// Yields or sleeps before the next receive attempt.
///
/// Returns a terminal status when the remaining deadline has already
/// elapsed; otherwise returns `None` and leaves the loop to retry.
fn backoff_wait(backoff: &mut Backoff, remaining: Option<Duration>) -> Option<DrainStatus> {
    if backoff.spins < 64 {
        backoff.spins += 1;
        std::thread::yield_now();
        return None;
    }
    let sleep = match remaining {
        Some(remaining) => {
            if remaining.is_zero() {
                return Some(DrainStatus::TimedOut);
            }
            backoff.current.min(remaining)
        }
        None => backoff.current,
    };
    std::thread::sleep(sleep);
    backoff.advance();
    None
}

/// Counters captured when a disposition terminal fails.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct DrainSnapshot {
    /// Receive calls, including rejected and empty scans.
    pub attempts: u64,
    /// Successful native receives.
    pub receives: u64,
    /// Messages that passed the filters and reached the action.
    pub matches: u64,
    /// Successful native releases.
    pub releases: u64,
    /// Successful zero-copy requeues.
    pub requeues: u64,
    /// True when a take limit was reached.
    pub take_satisfied: bool,
}

/// A receive, release, requeue, or combined stop/release failure.
#[non_exhaustive]
#[derive(Debug)]
pub enum DrainError<E> {
    /// A receive or terminal receive state failed.
    Receive(TryRecvError),
    /// A release failed after a delivered message.
    Release(ReleaseError),
    /// A requeue failed after the action returned [`Disposition::Requeue`].
    /// The message wrapper is abandoned and never retried as a release; the
    /// native outcome is described by [`RequeueError`], and a definite slot
    /// leak is limited to accepted `Exhausted`/`Corrupt`.  The failed attempt is
    /// also counted by [`Channel::recycle_failures`].
    Requeue {
        /// Native requeue failure, including an invalid token or fork.
        error: RequeueError,
        /// Counters reached before this failed disposition.
        snapshot: DrainSnapshot,
    },
    /// The action stopped and the subsequent release also failed.  Both
    /// outcomes are preserved; the token was not retried.  The failed recycle
    /// is also counted by [`Channel::recycle_failures`].
    StopRelease {
        /// Value supplied by `ControlFlow::Break` or
        /// [`Disposition::AckAndStop`].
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
            Self::Requeue { error, .. } => write!(f, "requeue failed: {error}"),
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
    deadline: Option<Instant>,
}

/// Internal terminal action outcome.
///
/// The control-flow terminals map `Continue`/`Break` here; the disposition
/// terminals map `Ack`, `AckAndStop`, and `Requeue` here.  Keeping one plan
/// for both terminal families means deadlines, take, and attempt budgeting
/// behave identically.
enum Decision<E> {
    Continue,
    Stop(E),
    Requeue,
}

/// The effect of one received message on the drain loop.
enum DispatchStep {
    Continue,
    Done,
}

/// One step produced by a non-blocking receive inside a drain loop.
enum ReceiveStep<'a> {
    Empty,
    Removed,
    Message(Message<'a>),
}

/// Classifies a receive result for the drain loop.
///
/// `Removed` is terminal for one pass but not an error: a late publication may
/// still appear on a later terminal.  Every other native failure is propagated
/// as a drain error.
fn receive_step<E>(
    result: Result<Option<Message<'_>>, TryRecvError>,
) -> Result<ReceiveStep<'_>, DrainError<E>> {
    match result {
        Ok(None) => Ok(ReceiveStep::Empty),
        Ok(Some(message)) => Ok(ReceiveStep::Message(message)),
        Err(TryRecvError::Removed) => Ok(ReceiveStep::Removed),
        Err(error) => Err(DrainError::Receive(error)),
    }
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
            deadline: self.deadline,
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

    /// Sets an absolute deadline for the terminal.
    ///
    /// The deadline is checked before each receive attempt with the
    /// precedence take limit, stop flag, deadline, attempt budget.  It never
    /// interrupts an in-flight filter, action, or native disposition.  A
    /// reached deadline returns [`DrainStatus::TimedOut`] unless a take limit
    /// was already satisfied or a stop flag was observed.
    #[must_use = "a consume recipe does nothing without a terminal"]
    pub fn deadline(mut self, deadline: Instant) -> Self {
        self.deadline = Some(deadline);
        self
    }

    /// Sets a relative deadline measured from this call, not from terminal
    /// start.
    ///
    /// It is equivalent to `deadline(Instant::now() + timeout)`: building a
    /// recipe and then delaying the terminal shortens the remaining time.  A
    /// duration too large for the platform clock clears the deadline
    /// (no timeout).
    #[must_use = "a consume recipe does nothing without a terminal"]
    pub fn timeout(mut self, timeout: Duration) -> Self {
        self.deadline = Instant::now().checked_add(timeout);
        self
    }

    fn stop_requested(&self) -> bool {
        self.stop.is_some_and(|flag| flag.load(Ordering::Relaxed))
    }

    fn deadline_reached(&self) -> bool {
        self.deadline
            .is_some_and(|deadline| Instant::now() >= deadline)
    }

    fn remaining_deadline(&self) -> Option<Duration> {
        self.deadline
            .map(|deadline| deadline.saturating_duration_since(Instant::now()))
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
    pub fn try_for_each<A, E>(&self, mut action: A) -> Result<DrainOutcome<E>, DrainError<E>>
    where
        A: for<'m> FnMut(&'m [u8]) -> ControlFlow<E>,
    {
        self.run(
            move |bytes| match action(bytes) {
                ControlFlow::Continue(()) => Decision::Continue,
                ControlFlow::Break(stop) => Decision::Stop(stop),
            },
            false,
        )
        .map(Into::into)
    }

    /// Blocking terminal.  Backs off on an empty queue; a stop flag or action
    /// stop ends the run.  It never sleeps while a message is available, and
    /// caps a backoff sleep at the remaining deadline.
    ///
    /// # Errors
    ///
    /// The same variants as [`Consume::try_for_each`].
    pub fn for_each<A, E>(&self, mut action: A) -> Result<DrainOutcome<E>, DrainError<E>>
    where
        A: for<'m> FnMut(&'m [u8]) -> ControlFlow<E>,
    {
        self.run(
            move |bytes| match action(bytes) {
                ControlFlow::Continue(()) => Decision::Continue,
                ControlFlow::Break(stop) => Decision::Stop(stop),
            },
            true,
        )
        .map(Into::into)
    }

    /// Non-blocking terminal with an explicit per-message disposition.
    ///
    /// The action runs while the native message token is held and returns a
    /// [`Disposition`].  Exactly one native disposition then happens:
    /// [`Disposition::Ack`] releases and continues, [`Disposition::AckAndStop`]
    /// releases and stops with [`DrainStatus::Stopped`], and
    /// [`Disposition::Requeue`] returns the same payload to the data queue
    /// without copying and stops with [`DrainStatus::Requeued`].  A requeue
    /// failure is returned as [`DrainError::Requeue`] and is never retried as
    /// a release.
    ///
    /// `take` counts action invocations, so a requeue can satisfy a take
    /// limit.  Filters still count as non-matching receives and releases.
    ///
    /// # Errors
    ///
    /// [`DrainError::Receive`] for exhausted, corrupt, or forked receives;
    /// [`DrainError::Release`] for a recycle failure; [`DrainError::Requeue`]
    /// for a failed requeue; and [`DrainError::StopRelease`] when `AckAndStop`
    /// releases but the release fails.
    ///
    /// The callback runs under a higher-ranked lifetime bound.  It cannot
    /// store the slice for use after the callback:
    ///
    /// ```compile_fail
    /// use mpmc_lean::shm::{Channel, Config, Disposition, Peers};
    ///
    /// # fn main() -> Result<(), Box<dyn std::error::Error>> {
    /// let config = Config::new(4, 64)?.trust_peers(Peers::SameUid);
    /// let channel = Channel::connect("rust-disposition-compile-fail", config)?;
    /// let mut stored: Option<&[u8]> = None;
    /// channel.consume().try_for_each_disposition(|bytes| {
    ///     stored = Some(bytes);
    ///     Disposition::Ack
    /// })?;
    /// # Ok(())
    /// # }
    /// ```
    pub fn try_for_each_disposition<A>(
        &self,
        action: A,
    ) -> Result<DispositionOutcome, DrainError<()>>
    where
        A: for<'m> FnMut(&'m [u8]) -> Disposition,
    {
        let mut action = action;
        self.run(
            move |bytes| match action(bytes) {
                Disposition::Ack => Decision::Continue,
                Disposition::AckAndStop => Decision::Stop(()),
                Disposition::Requeue => Decision::Requeue,
            },
            false,
        )
        .map(Into::into)
    }

    /// Blocking disposition terminal.
    ///
    /// Backs off on an empty queue and caps each sleep at the remaining
    /// deadline.  The action and disposition semantics are the same as
    /// [`Consume::try_for_each_disposition`].
    ///
    /// # Errors
    ///
    /// The same variants as [`Consume::try_for_each_disposition`].
    pub fn for_each_disposition<A>(&self, action: A) -> Result<DispositionOutcome, DrainError<()>>
    where
        A: for<'m> FnMut(&'m [u8]) -> Disposition,
    {
        let mut action = action;
        self.run(
            move |bytes| match action(bytes) {
                Disposition::Ack => Decision::Continue,
                Disposition::AckAndStop => Decision::Stop(()),
                Disposition::Requeue => Decision::Requeue,
            },
            true,
        )
        .map(Into::into)
    }

    /// Return the terminal status that preempts the next receive, if any.
    fn terminal_status<E>(
        &self,
        outcome: &RunOutcome<E>,
        unlimited: bool,
        budget: u64,
    ) -> Option<(DrainStatus, bool)> {
        if let Some(limit) = self.take {
            if outcome.matches >= limit {
                return Some((DrainStatus::Completed, true));
            }
        }
        if self.stop_requested() {
            return Some((DrainStatus::Stopped, false));
        }
        if self.deadline_reached() {
            return Some((DrainStatus::TimedOut, false));
        }
        if !unlimited && outcome.attempts >= budget {
            return Some((DrainStatus::AttemptBudget, false));
        }
        None
    }

    /// Wait for work, returning a terminal status when the loop must stop.
    fn wait_for_work<E>(
        &self,
        outcome: &RunOutcome<E>,
        blocking: bool,
        unlimited: bool,
        budget: u64,
        backoff: &mut Backoff,
    ) -> Option<DrainStatus> {
        if !blocking {
            // A non-blocking empty observation is returned even if the
            // deadline passes during the native receive; the deadline is only
            // checked at attempt boundaries.
            return Some(DrainStatus::Empty);
        }
        // Recheck before yielding or sleeping so a concurrent stop or an
        // expired deadline does not cost a full backoff.
        if self.stop_requested() {
            return Some(DrainStatus::Stopped);
        }
        if self.deadline_reached() {
            return Some(DrainStatus::TimedOut);
        }
        if !unlimited && outcome.attempts >= budget {
            return Some(DrainStatus::AttemptBudget);
        }
        backoff_wait(backoff, self.remaining_deadline())
    }

    /// Record a successful action stop and its release result.
    fn finish_stop<E>(
        &self,
        outcome: &mut RunOutcome<E>,
        message: Message<'_>,
        stop: E,
    ) -> Result<(), DrainError<E>> {
        match message.release() {
            Ok(()) => {
                outcome.releases += 1;
                outcome.status = DrainStatus::Stopped;
                outcome.stop = Some(stop);
                outcome.take_satisfied = self.take.is_some_and(|limit| outcome.matches >= limit);
                Ok(())
            }
            Err(release) => Err(DrainError::StopRelease { stop, release }),
        }
    }

    /// Record a requeue result and its snapshot.
    fn finish_requeue<E>(
        &self,
        outcome: &mut RunOutcome<E>,
        message: Message<'_>,
    ) -> Result<(), DrainError<E>> {
        match message.requeue() {
            Ok(()) => {
                outcome.requeues += 1;
                outcome.status = DrainStatus::Requeued;
                outcome.take_satisfied = self.take.is_some_and(|limit| outcome.matches >= limit);
                Ok(())
            }
            Err(error) => Err(DrainError::Requeue {
                error,
                snapshot: DrainSnapshot {
                    attempts: outcome.attempts,
                    receives: outcome.receives,
                    matches: outcome.matches,
                    releases: outcome.releases,
                    requeues: outcome.requeues,
                    take_satisfied: self.take.is_some_and(|limit| outcome.matches >= limit),
                },
            }),
        }
    }

    /// Apply one received message and report whether the loop continues.
    fn dispatch_message<A, E>(
        &self,
        action: &mut A,
        outcome: &mut RunOutcome<E>,
        message: Message<'_>,
        backoff: &mut Backoff,
    ) -> Result<DispatchStep, DrainError<E>>
    where
        A: FnMut(&[u8]) -> Decision<E>,
    {
        outcome.receives += 1;
        if !self.filter.accept(&message) {
            message.release().map_err(DrainError::Release)?;
            outcome.releases += 1;
            backoff.reset();
            return Ok(DispatchStep::Continue);
        }

        outcome.matches += 1;
        match action(&message) {
            Decision::Continue => {
                message.release().map_err(DrainError::Release)?;
                outcome.releases += 1;
                backoff.reset();
                Ok(DispatchStep::Continue)
            }
            Decision::Stop(stop) => {
                self.finish_stop(outcome, message, stop)?;
                Ok(DispatchStep::Done)
            }
            Decision::Requeue => {
                self.finish_requeue(outcome, message)?;
                Ok(DispatchStep::Done)
            }
        }
    }

    fn run<A, E>(&self, mut action: A, blocking: bool) -> Result<RunOutcome<E>, DrainError<E>>
    where
        A: FnMut(&[u8]) -> Decision<E>,
    {
        let mut outcome: RunOutcome<E> = RunOutcome {
            status: DrainStatus::Completed,
            attempts: 0,
            receives: 0,
            matches: 0,
            releases: 0,
            requeues: 0,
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
        let mut backoff = Backoff::new();

        loop {
            // Precedence is fixed: take, stop flag, deadline, attempt budget.
            // None of these preempts an in-flight action or disposition.
            if let Some((status, satisfied)) = self.terminal_status(&outcome, unlimited, budget) {
                outcome.status = status;
                outcome.take_satisfied |= satisfied;
                return Ok(outcome);
            }

            outcome.attempts += 1;
            match receive_step(self.channel.try_recv())? {
                ReceiveStep::Empty => {
                    outcome.status = DrainStatus::Empty;
                    if let Some(status) =
                        self.wait_for_work(&outcome, blocking, unlimited, budget, &mut backoff)
                    {
                        outcome.status = status;
                        return Ok(outcome);
                    }
                }
                ReceiveStep::Removed => {
                    outcome.status = DrainStatus::Removed;
                    return Ok(outcome);
                }
                ReceiveStep::Message(message) => {
                    if let DispatchStep::Done =
                        self.dispatch_message(&mut action, &mut outcome, message, &mut backoff)?
                    {
                        return Ok(outcome);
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
/// cancels the reservation.  `publish` disarms it first because the C
/// function consumes a valid ticket on every path.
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
        send_status(status)
    }
}

/// Opens a successful native reservation as a writable slot.
///
/// The C contract guarantees a non-null buffer of `capacity` bytes on
/// success.  A violated contract cancels the reservation and reports a
/// corrupt channel instead of constructing an invalid slice.
fn open_reservation(
    channel: &Channel,
    ticket: ffi::mpmc_shm_ticket,
    buffer: *mut c_void,
    capacity: u64,
) -> Result<(Reservation<'_>, NonNull<u8>, usize), TrySendError> {
    let reservation = Reservation {
        channel,
        ticket,
        armed: true,
    };
    let Some(data) = NonNull::new(buffer.cast::<u8>()) else {
        drop(reservation);
        return Err(TrySendError::Corrupt);
    };
    let capacity = usize::try_from(capacity).expect("the slot size fits usize");
    Ok((reservation, data, capacity))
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
    let data_region_end = DATA_OFFSET.checked_add(slots.checked_mul(stride)?)?;
    let data_queue_off = align_up(data_region_end, SLOT_ALIGN)?.checked_add(GUARD_BYTES)?;
    let queue_bytes = QUEUE_HEADER_BYTES.checked_add(slots.checked_mul(QUEUE_SLOT_BYTES)?)?;
    let data_queue_end = data_queue_off.checked_add(queue_bytes)?;
    let free_queue_off = align_up(data_queue_end, SLOT_ALIGN)?.checked_add(GUARD_BYTES)?;
    free_queue_off.checked_add(queue_bytes)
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
        ffi::status::CORRUPT | ffi::status::INVALID => ConnectError::Corrupt,
        ffi::status::NAME_COLLISION => ConnectError::NameCollision,
        // `IO`, `NOT_FOUND`, an unexpected status, or a null handle with
        // `OK`: report an I/O failure rather than exposing a raw code.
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
        // `IO`, `NOT_FOUND` (handled as success before this), or an
        // unexpected status.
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
        // `CORRUPT`, `INVALID`, or an unexpected status: the safe wrapper
        // cannot recover a meaningful message from it.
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

/// Converts a send, publish, or cancel status into the public result.
fn send_status(status: c_int) -> Result<(), TrySendError> {
    if status == ffi::status::OK {
        Ok(())
    } else {
        Err(send_error(status))
    }
}

/// Maps a native release status to the public release result.
fn release_error(status: c_int) -> Result<(), ReleaseError> {
    match status {
        ffi::status::OK => Ok(()),
        ffi::status::EXHAUSTED => Err(ReleaseError::Exhausted),
        ffi::status::CORRUPT => Err(ReleaseError::Corrupt),
        ffi::status::FORKED => Err(ReleaseError::Forked),
        _ => Err(ReleaseError::Other),
    }
}

/// Maps a native requeue status to the public requeue result.
fn requeue_error(status: c_int) -> Result<(), RequeueError> {
    match status {
        ffi::status::OK => Ok(()),
        ffi::status::EXHAUSTED => Err(RequeueError::Exhausted),
        ffi::status::CORRUPT => Err(RequeueError::Corrupt),
        ffi::status::INVALID => Err(RequeueError::Invalid),
        ffi::status::FORKED => Err(RequeueError::Forked),
        _ => Err(RequeueError::Other),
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

#[cfg(test)]
mod disposition_tests {
    use super::{Channel, Config, Message, Peers, RequeueError};

    fn config() -> Config {
        Config::new(2, 8)
            .expect("valid config")
            .trust_peers(Peers::SameUid)
    }

    #[test]
    fn requeue_rejects_a_wrong_owner_without_retrying() {
        let name = format!("shm-rust-unit-wrong-owner-{}", std::process::id());
        let _ = Channel::remove(&name);
        let owner = Channel::connect(&name, config()).expect("owner handle");
        let other = Channel::connect(&name, config()).expect("other handle");
        other.try_send(b"x").expect("send");
        let message = other.try_recv().expect("receive").expect("message");

        // Deliberately present `other`'s token through `owner`.  This is the
        // only way to exercise the native wrong-owner (INVALID) path without
        // exposing token forgery in the public API.
        let raw = message.raw;
        std::mem::forget(message);
        let wrong = Message {
            channel: &owner,
            raw,
        };
        assert_eq!(wrong.requeue(), Err(RequeueError::Invalid));
        assert_eq!(owner.recycle_failures(), 1);

        drop(other);
        drop(owner);
        let _ = Channel::remove(&name);
    }
}

#[cfg(test)]
mod display_tests {
    use super::{
        ConfigError, ConnectError, DrainError, DrainSnapshot, ReleaseError, RemoveError,
        RequeueError, TryRecvError, TrySendError,
    };
    use std::error::Error;

    fn snapshot() -> DrainSnapshot {
        DrainSnapshot {
            attempts: 1,
            receives: 1,
            matches: 1,
            releases: 0,
            requeues: 0,
            take_satisfied: false,
        }
    }

    #[test]
    fn config_errors_name_the_accepted_range() {
        assert_eq!(
            ConfigError::InvalidSlots(3).to_string(),
            "slot count 3 is not a power of two in [2, 16777216]"
        );
        assert_eq!(
            ConfigError::InvalidSlotSize(0).to_string(),
            "slot size 0 is not in [1, 1073741824]"
        );
        assert_eq!(
            ConfigError::MappingTooLarge.to_string(),
            "requested geometry exceeds the maximum shared-memory mapping \
             or its size arithmetic overflows"
        );
    }

    #[test]
    fn connect_errors_are_described() {
        let cases = [
            (ConnectError::InvalidName, "invalid channel name"),
            (ConnectError::InvalidConfig, "invalid channel configuration"),
            (
                ConnectError::TrustNotDeclared,
                "the same-UID peer trust contract was not declared with Config::trust_peers",
            ),
            (
                ConnectError::Timeout,
                "timed out waiting for the channel namespace lock",
            ),
            (
                ConnectError::Busy,
                "channel is busy or being initialized; retry",
            ),
            (
                ConnectError::Mismatch,
                "existing channel geometry or identity does not match",
            ),
            (
                ConnectError::VersionMismatch,
                "existing channel version or ABI is incompatible",
            ),
            (
                ConnectError::Permission,
                "channel object or sidecar has the wrong owner or mode",
            ),
            (ConnectError::Io, "I/O or mapping error"),
            (
                ConnectError::Unsupported,
                "required lock-free 16-byte atomics are unavailable on this platform",
            ),
            (ConnectError::NoSpace, "shared-memory backing store is full"),
            (
                ConnectError::Corrupt,
                "channel object is corrupt or failed ownership authentication",
            ),
            (
                ConnectError::NameCollision,
                "name collision during creation",
            ),
        ];
        for (error, expected) in cases {
            assert_eq!(error.to_string(), expected);
        }
    }

    #[test]
    fn send_errors_are_described() {
        let cases = [
            (
                TrySendError::NoBuffer,
                "no free slot is currently available (retryable)",
            ),
            (
                TrySendError::TooLarge,
                "message is larger than the channel's slot size",
            ),
            (
                TrySendError::Exhausted,
                "queue publication horizon is exhausted",
            ),
            (TrySendError::Removed, "channel has been removed"),
            (
                TrySendError::Corrupt,
                "channel state or descriptor is inconsistent",
            ),
            (
                TrySendError::Forked,
                "handle was inherited across fork and is not usable",
            ),
        ];
        for (error, expected) in cases {
            assert_eq!(error.to_string(), expected);
        }
    }

    #[test]
    fn recv_errors_are_described() {
        let cases = [
            (
                TryRecvError::Exhausted,
                "queue consumption horizon is exhausted",
            ),
            (
                TryRecvError::Removed,
                "channel has been removed (nonterminal; a late publication may still appear)",
            ),
            (
                TryRecvError::Corrupt,
                "channel state or descriptor is inconsistent",
            ),
            (
                TryRecvError::Forked,
                "handle was inherited across fork and is not usable",
            ),
        ];
        for (error, expected) in cases {
            assert_eq!(error.to_string(), expected);
        }
    }

    #[test]
    fn release_errors_are_described() {
        let cases = [
            (
                ReleaseError::Exhausted,
                "the free-queue publication horizon is exhausted",
            ),
            (
                ReleaseError::Corrupt,
                "the message or channel state is inconsistent",
            ),
            (
                ReleaseError::Forked,
                "the message was inherited across fork",
            ),
            (
                ReleaseError::Other,
                "the native release returned an unexpected status",
            ),
        ];
        for (error, expected) in cases {
            assert_eq!(error.to_string(), expected);
        }
    }

    #[test]
    fn requeue_errors_are_described() {
        let cases = [
            (
                RequeueError::Exhausted,
                "the data-queue publication horizon is exhausted",
            ),
            (
                RequeueError::Corrupt,
                "the message or channel state is inconsistent",
            ),
            (
                RequeueError::Invalid,
                "the native requeue rejected the token",
            ),
            (
                RequeueError::Forked,
                "the message was inherited across fork",
            ),
            (
                RequeueError::Other,
                "the native requeue returned an unexpected status",
            ),
        ];
        for (error, expected) in cases {
            assert_eq!(error.to_string(), expected);
        }
    }

    #[test]
    fn remove_errors_are_described() {
        let cases = [
            (RemoveError::InvalidName, "invalid channel name"),
            (
                RemoveError::Timeout,
                "timed out waiting for the channel namespace lock",
            ),
            (
                RemoveError::Busy,
                "channel is busy; removal was not attempted",
            ),
            (
                RemoveError::Mismatch,
                "existing channel identity does not match",
            ),
            (
                RemoveError::VersionMismatch,
                "existing channel version or ABI is incompatible",
            ),
            (
                RemoveError::Permission,
                "channel object or sidecar has the wrong owner or mode",
            ),
            (RemoveError::Io, "I/O or mapping error"),
            (
                RemoveError::Unsupported,
                "required lock-free 16-byte atomics are unavailable on this platform",
            ),
            (RemoveError::NoSpace, "shared-memory backing store is full"),
            (
                RemoveError::Corrupt,
                "channel object is corrupt or failed ownership authentication",
            ),
            (RemoveError::NameCollision, "name collision during creation"),
        ];
        for (error, expected) in cases {
            assert_eq!(error.to_string(), expected);
        }
    }

    #[test]
    fn drain_errors_include_the_native_failure() {
        let cases: [(DrainError<&str>, &str); 4] = [
            (
                DrainError::Receive(TryRecvError::Forked),
                "receive failed: handle was inherited across fork and is not usable",
            ),
            (
                DrainError::Release(ReleaseError::Other),
                "release failed: the native release returned an unexpected status",
            ),
            (
                DrainError::Requeue {
                    error: RequeueError::Invalid,
                    snapshot: snapshot(),
                },
                "requeue failed: the native requeue rejected the token",
            ),
            (
                DrainError::StopRelease {
                    stop: "halt",
                    release: ReleaseError::Exhausted,
                },
                "release failed after action stop: the free-queue publication horizon is exhausted",
            ),
        ];
        for (error, expected) in cases {
            assert_eq!(error.to_string(), expected);
        }
    }

    #[test]
    fn public_errors_implement_the_std_error_trait() {
        fn boxed(error: impl Error + 'static) -> Box<dyn Error> {
            Box::new(error)
        }

        let errors = [
            boxed(ConfigError::MappingTooLarge),
            boxed(ConnectError::Busy),
            boxed(TrySendError::NoBuffer),
            boxed(TryRecvError::Exhausted),
            boxed(ReleaseError::Other),
            boxed(RequeueError::Invalid),
            boxed(RemoveError::Io),
            boxed(DrainError::<()>::Release(ReleaseError::Forked)),
        ];
        assert_eq!(errors.len(), 8);
        assert!(errors.iter().all(|error| !error.to_string().is_empty()));
    }
}

#[cfg(test)]
mod mapping_tests {
    use super::{
        classify_atomic_backend, connect_error, recv_error, release_error, remove_error,
        requeue_error, send_error, send_status, AtomicBackend, ConnectError, ReleaseError,
        RemoveError, RequeueError, TryRecvError, TrySendError,
    };
    use crate::shm_ffi as ffi;

    #[test]
    fn atomic_backend_classes_map_exhaustively() {
        assert_eq!(
            classify_atomic_backend(ffi::atomic_backend::X86_64_CMPXCHG16B),
            AtomicBackend::X86_64Cmpxchg16b
        );
        assert_eq!(
            classify_atomic_backend(ffi::atomic_backend::ARM64_LSE),
            AtomicBackend::Arm64Lse
        );
        assert_eq!(
            classify_atomic_backend(ffi::atomic_backend::ARM64_LLSC_EXPERIMENTAL),
            AtomicBackend::Arm64LlscExperimental
        );
        assert_eq!(
            classify_atomic_backend(ffi::atomic_backend::UNAVAILABLE),
            AtomicBackend::Unavailable
        );
        assert_eq!(classify_atomic_backend(-1), AtomicBackend::Unavailable);
    }

    #[test]
    fn connect_statuses_map_every_variant() {
        let cases = [
            (ffi::status::INVALID_NAME, ConnectError::InvalidName),
            (ffi::status::INVALID_CONFIG, ConnectError::InvalidConfig),
            (
                ffi::status::TRUST_NOT_DECLARED,
                ConnectError::TrustNotDeclared,
            ),
            (ffi::status::TIMEOUT, ConnectError::Timeout),
            (ffi::status::BUSY, ConnectError::Busy),
            (ffi::status::MISMATCH, ConnectError::Mismatch),
            (ffi::status::VERSION_MISMATCH, ConnectError::VersionMismatch),
            (ffi::status::PERMISSION, ConnectError::Permission),
            (ffi::status::UNSUPPORTED, ConnectError::Unsupported),
            (ffi::status::NO_SPACE, ConnectError::NoSpace),
            (ffi::status::CORRUPT, ConnectError::Corrupt),
            (ffi::status::INVALID, ConnectError::Corrupt),
            (ffi::status::NAME_COLLISION, ConnectError::NameCollision),
            (ffi::status::IO, ConnectError::Io),
            (ffi::status::NOT_FOUND, ConnectError::Io),
            (-1, ConnectError::Io),
        ];
        for (status, expected) in cases {
            assert_eq!(connect_error(status), expected);
        }
    }

    #[test]
    fn remove_statuses_map_every_variant() {
        let cases = [
            (ffi::status::INVALID_NAME, RemoveError::InvalidName),
            (ffi::status::TIMEOUT, RemoveError::Timeout),
            (ffi::status::BUSY, RemoveError::Busy),
            (ffi::status::MISMATCH, RemoveError::Mismatch),
            (ffi::status::VERSION_MISMATCH, RemoveError::VersionMismatch),
            (ffi::status::PERMISSION, RemoveError::Permission),
            (ffi::status::UNSUPPORTED, RemoveError::Unsupported),
            (ffi::status::NO_SPACE, RemoveError::NoSpace),
            (ffi::status::CORRUPT, RemoveError::Corrupt),
            (ffi::status::NAME_COLLISION, RemoveError::NameCollision),
            (ffi::status::IO, RemoveError::Io),
            (ffi::status::NOT_FOUND, RemoveError::Io),
            (-1, RemoveError::Io),
        ];
        for (status, expected) in cases {
            assert_eq!(remove_error(status), expected);
        }
    }

    #[test]
    fn send_statuses_map_every_variant() {
        let cases = [
            (ffi::status::NO_BUFFER, TrySendError::NoBuffer),
            (ffi::status::TOO_LARGE, TrySendError::TooLarge),
            (ffi::status::EXHAUSTED, TrySendError::Exhausted),
            (ffi::status::REMOVED, TrySendError::Removed),
            (ffi::status::FORKED, TrySendError::Forked),
            (ffi::status::CORRUPT, TrySendError::Corrupt),
            (ffi::status::INVALID, TrySendError::Corrupt),
            (-1, TrySendError::Corrupt),
        ];
        for (status, expected) in cases {
            assert_eq!(send_error(status), expected);
            assert_eq!(send_status(status), Err(expected));
        }
        assert_eq!(send_status(ffi::status::OK), Ok(()));
    }

    #[test]
    fn recv_statuses_map_every_variant() {
        let cases = [
            (ffi::status::EXHAUSTED, TryRecvError::Exhausted),
            (ffi::status::REMOVED, TryRecvError::Removed),
            (ffi::status::FORKED, TryRecvError::Forked),
            (ffi::status::CORRUPT, TryRecvError::Corrupt),
            (ffi::status::INVALID, TryRecvError::Corrupt),
            (-1, TryRecvError::Corrupt),
        ];
        for (status, expected) in cases {
            assert_eq!(recv_error(status), expected);
        }
    }

    #[test]
    fn release_and_requeue_statuses_map_every_variant() {
        let release_cases = [
            (ffi::status::EXHAUSTED, ReleaseError::Exhausted),
            (ffi::status::CORRUPT, ReleaseError::Corrupt),
            (ffi::status::FORKED, ReleaseError::Forked),
            (ffi::status::INVALID, ReleaseError::Other),
            (-1, ReleaseError::Other),
        ];
        for (status, expected) in release_cases {
            assert_eq!(release_error(status), Err(expected));
        }
        assert_eq!(release_error(ffi::status::OK), Ok(()));

        let requeue_cases = [
            (ffi::status::EXHAUSTED, RequeueError::Exhausted),
            (ffi::status::CORRUPT, RequeueError::Corrupt),
            (ffi::status::INVALID, RequeueError::Invalid),
            (ffi::status::FORKED, RequeueError::Forked),
            (-1, RequeueError::Other),
        ];
        for (status, expected) in requeue_cases {
            assert_eq!(requeue_error(status), Err(expected));
        }
        assert_eq!(requeue_error(ffi::status::OK), Ok(()));
    }
}

#[cfg(test)]
mod terminal_tests {
    use std::ops::ControlFlow;
    use std::ptr;
    use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
    use std::time::{Duration, Instant};

    use super::RemoveError;
    use super::{
        accept_all, backoff_wait, open_reservation, receive_step, Backoff, Channel, Config,
        ConfigError, Consume, Decision, DispatchStep, Disposition, DrainError, DrainSnapshot,
        DrainStatus, Message, Peers, ReceiveStep, ReleaseError, RequeueError, RunOutcome,
        TryRecvError, TrySendError,
    };
    use crate::shm_ffi as ffi;

    static COUNTER: AtomicU64 = AtomicU64::new(0);

    fn config(slots: u64, slot_size: u64) -> Config {
        Config::new(slots, slot_size)
            .expect("valid config")
            .trust_peers(Peers::SameUid)
    }

    fn name(tag: &str) -> String {
        let counter = COUNTER.fetch_add(1, Ordering::Relaxed);
        format!("shm-rust-unit-{tag}-{}-{counter}", std::process::id())
    }

    fn cleanup(name: &str) {
        let _ = Channel::remove(name);
    }

    fn recipe(channel: &Channel) -> Consume<'_, fn(&[u8]) -> bool> {
        Consume {
            channel,
            filter: accept_all,
            take: None,
            attempt_budget: None,
            stop: None,
            deadline: None,
        }
    }

    fn outcome<E>() -> RunOutcome<E> {
        RunOutcome {
            status: DrainStatus::Completed,
            attempts: 0,
            receives: 0,
            matches: 0,
            releases: 0,
            requeues: 0,
            take_satisfied: false,
            stop: None,
        }
    }

    fn forged<'a>(owner: &'a Channel, source: &Channel) -> Message<'a> {
        source.try_send(b"x").expect("send");
        let message = source.try_recv().expect("receive").expect("message");
        let raw = message.raw;
        std::mem::forget(message);
        Message {
            channel: owner,
            raw,
        }
    }

    fn empty_snapshot() -> DrainSnapshot {
        DrainSnapshot {
            attempts: 0,
            receives: 0,
            matches: 0,
            releases: 0,
            requeues: 0,
            take_satisfied: false,
        }
    }

    fn stop_release(error: &DrainError<&'static str>) -> Option<(&'static str, ReleaseError)> {
        match error {
            DrainError::StopRelease { stop, release } => Some((*stop, *release)),
            _ => None,
        }
    }

    fn requeue_failure(error: &DrainError<()>) -> Option<(RequeueError, DrainSnapshot)> {
        match error {
            DrainError::Requeue { error, snapshot } => Some((*error, *snapshot)),
            _ => None,
        }
    }

    fn message_bytes<'a>(step: &'a ReceiveStep<'a>) -> Option<&'a [u8]> {
        match step {
            ReceiveStep::Message(message) => Some(message),
            _ => None,
        }
    }

    #[test]
    fn backoff_clamps_and_reports_an_elapsed_deadline() {
        let mut clamped = Backoff {
            initial: Duration::from_micros(150),
            maximum: Duration::from_micros(200),
            current: Duration::from_micros(150),
            spins: 0,
        };
        clamped.advance();
        assert_eq!(clamped.current, clamped.maximum);

        let mut spins = Backoff::new();
        assert!(backoff_wait(&mut spins, None).is_none());
        assert_eq!(spins.spins, 1);

        spins.spins = 64;
        assert_eq!(
            backoff_wait(&mut spins, Some(Duration::ZERO)),
            Some(DrainStatus::TimedOut)
        );

        spins.spins = 64;
        let before = spins.current;
        assert!(backoff_wait(&mut spins, None).is_none());
        assert_eq!(spins.current, before * 2);

        spins.spins = 64;
        assert!(backoff_wait(&mut spins, Some(Duration::from_micros(1))).is_none());
        assert_eq!(spins.current, Duration::from_micros(200));
    }

    #[test]
    fn receive_steps_classify_every_outcome() {
        let channel_name = name("receive-step");
        cleanup(&channel_name);
        let channel = Channel::connect(&channel_name, config(2, 8)).expect("connect");

        assert!(matches!(
            receive_step::<()>(Ok(None)),
            Ok(ReceiveStep::Empty)
        ));
        assert!(matches!(
            receive_step::<()>(Err(TryRecvError::Removed)),
            Ok(ReceiveStep::Removed)
        ));
        assert!(matches!(
            receive_step::<()>(Err(TryRecvError::Corrupt)),
            Err(DrainError::Receive(TryRecvError::Corrupt))
        ));

        {
            channel.try_send(b"x").expect("send");
            let step = receive_step::<()>(channel.try_recv()).expect("message step");
            assert_eq!(message_bytes(&step), Some(&b"x"[..]));
            let empty = receive_step::<()>(Ok(None)).expect("empty step");
            assert_eq!(message_bytes(&empty), None);
        }

        drop(channel);
        cleanup(&channel_name);
    }

    #[test]
    fn wait_for_work_honors_stop_deadline_and_budget() {
        let channel_name = name("wait");
        cleanup(&channel_name);
        let channel = Channel::connect(&channel_name, config(2, 8)).expect("connect");
        let current: RunOutcome<()> = outcome();
        let mut backoff = Backoff::new();

        let stopped_flag = AtomicBool::new(true);
        let mut stopped = recipe(&channel);
        stopped.stop = Some(&stopped_flag);
        assert_eq!(
            stopped.wait_for_work(&current, true, false, 0, &mut backoff),
            Some(DrainStatus::Stopped)
        );

        let mut expired = recipe(&channel);
        expired.deadline = Some(
            Instant::now()
                .checked_sub(Duration::from_secs(1))
                .expect("clock supports one second back"),
        );
        assert_eq!(
            expired.wait_for_work(&current, true, false, 0, &mut backoff),
            Some(DrainStatus::TimedOut)
        );

        let budgeted = recipe(&channel);
        assert_eq!(
            budgeted.wait_for_work(&current, true, false, 0, &mut backoff),
            Some(DrainStatus::AttemptBudget)
        );

        let nonblocking = recipe(&channel);
        assert_eq!(
            nonblocking.wait_for_work(&current, false, false, 0, &mut backoff),
            Some(DrainStatus::Empty)
        );

        let waiting = recipe(&channel);
        assert_eq!(
            waiting.wait_for_work(&current, true, false, 1, &mut backoff),
            None
        );

        drop(channel);
        cleanup(&channel_name);
    }

    #[test]
    fn forged_tokens_report_stop_and_requeue_failures() {
        let channel_name = name("finish");
        cleanup(&channel_name);
        let owner = Channel::connect(&channel_name, config(4, 8)).expect("owner");
        let other = Channel::connect(&channel_name, config(4, 8)).expect("other");
        let recipe = recipe(&owner);

        let mut stopped_run = outcome::<&'static str>();
        let stop_error: DrainError<&'static str> = recipe
            .finish_stop(&mut stopped_run, forged(&owner, &other), "halt")
            .expect_err("forged release must fail");
        assert_eq!(
            stop_release(&stop_error),
            Some(("halt", ReleaseError::Other))
        );
        assert_eq!(
            stop_release(&DrainError::Release(ReleaseError::Other)),
            None
        );
        assert_eq!(stopped_run.releases, 0);
        assert_eq!(owner.recycle_failures(), 1);

        let mut requeued_run = outcome::<()>();
        let requeue_error = recipe
            .finish_requeue(&mut requeued_run, forged(&owner, &other))
            .expect_err("forged requeue must fail");
        assert_eq!(
            requeue_failure(&requeue_error),
            Some((RequeueError::Invalid, empty_snapshot()))
        );
        assert_eq!(
            requeue_failure(&DrainError::Release(ReleaseError::Other)),
            None
        );
        assert_eq!(requeued_run.requeues, 0);
        assert_eq!(owner.recycle_failures(), 2);

        drop(other);
        drop(owner);
        cleanup(&channel_name);
    }

    #[test]
    fn dispatch_steps_cover_every_decision() {
        let channel_name = name("dispatch");
        cleanup(&channel_name);
        let channel = Channel::connect(&channel_name, config(4, 8)).expect("connect");
        let mut backoff = Backoff::new();
        let mut action = |_: &[u8]| Decision::<&str>::Continue;

        let mut continued = outcome::<&str>();
        channel.try_send(b"a").expect("send");
        let message = channel.try_recv().expect("receive").expect("message");
        assert!(matches!(
            recipe(&channel).dispatch_message(&mut action, &mut continued, message, &mut backoff),
            Ok(DispatchStep::Continue)
        ));
        assert_eq!(continued.receives, 1);
        assert_eq!(continued.releases, 1);

        let mut rejected = outcome::<&str>();
        let rejecting = channel.consume().keep_if(|_: &[u8]| false);
        channel.try_send(b"b").expect("send");
        let message = channel.try_recv().expect("receive").expect("message");
        assert!(matches!(
            rejecting.dispatch_message(&mut action, &mut rejected, message, &mut backoff),
            Ok(DispatchStep::Continue)
        ));
        assert_eq!(rejected.matches, 0);
        assert_eq!(rejected.releases, 1);
        drop(rejecting);

        let mut stopping = |_: &[u8]| Decision::Stop("halt");
        let mut stopped_run = outcome::<&str>();
        channel.try_send(b"c").expect("send");
        let message = channel.try_recv().expect("receive").expect("message");
        assert!(matches!(
            recipe(&channel).dispatch_message(
                &mut stopping,
                &mut stopped_run,
                message,
                &mut backoff
            ),
            Ok(DispatchStep::Done)
        ));
        assert_eq!(stopped_run.status, DrainStatus::Stopped);
        assert_eq!(stopped_run.stop, Some("halt"));

        let mut requeuing = |_: &[u8]| Decision::<&str>::Requeue;
        let mut requeued_run = outcome::<&str>();
        channel.try_send(b"d").expect("send");
        let message = channel.try_recv().expect("receive").expect("message");
        assert!(matches!(
            recipe(&channel).dispatch_message(
                &mut requeuing,
                &mut requeued_run,
                message,
                &mut backoff
            ),
            Ok(DispatchStep::Done)
        ));
        assert_eq!(requeued_run.status, DrainStatus::Requeued);
        assert_eq!(requeued_run.requeues, 1);

        let message = channel.try_recv().expect("receive").expect("message");
        assert_eq!(&*message, b"d");
        drop(message);

        drop(channel);
        cleanup(&channel_name);
    }

    #[test]
    fn blocking_terminals_run_every_adapter_arm() {
        let channel_name = name("blocking-adapters");
        cleanup(&channel_name);
        let channel = Channel::connect(&channel_name, config(4, 8)).expect("connect");

        channel.try_send(b"one").expect("send");
        let continued = channel
            .consume()
            .take(1)
            .for_each(|_: &[u8]| ControlFlow::<()>::Continue(()))
            .expect("continue");
        assert_eq!(continued.status, DrainStatus::Completed);
        assert_eq!(continued.releases, 1);

        channel.try_send(b"two").expect("send");
        let stopped = channel
            .consume()
            .for_each(|_: &[u8]| ControlFlow::Break(9))
            .expect("break");
        assert_eq!(stopped.status, DrainStatus::Stopped);
        assert_eq!(stopped.stop, Some(9));

        channel.try_send(b"three").expect("send");
        let acked = channel
            .consume()
            .take(1)
            .for_each_disposition(|_: &[u8]| Disposition::Ack)
            .expect("ack");
        assert_eq!(acked.status, DrainStatus::Completed);
        assert_eq!(acked.releases, 1);

        channel.try_send(b"four").expect("send");
        let stop_ack = channel
            .consume()
            .for_each_disposition(|_: &[u8]| Disposition::AckAndStop)
            .expect("ack and stop");
        assert_eq!(stop_ack.status, DrainStatus::Stopped);
        assert_eq!(stop_ack.stop, Some(()));
        assert_eq!(stop_ack.releases, 1);

        channel.try_send(b"five").expect("send");
        let requeued = channel
            .consume()
            .for_each_disposition(|_: &[u8]| Disposition::Requeue)
            .expect("requeue");
        assert_eq!(requeued.status, DrainStatus::Requeued);
        assert_eq!(requeued.requeues, 1);

        drop(channel);
        cleanup(&channel_name);
    }

    #[test]
    fn invalid_received_descriptors_are_reported_as_corrupt() {
        let channel_name = name("received-descriptor");
        cleanup(&channel_name);
        let channel = Channel::connect(&channel_name, config(2, 8)).expect("connect");
        let byte = 0u8;
        let null_data = ffi::mpmc_shm_message {
            owner: ptr::null_mut(),
            slot: 0,
            len: 0,
            data: ptr::null(),
        };
        assert_eq!(
            channel.received_message(null_data).unwrap_err(),
            TryRecvError::Corrupt
        );
        assert_eq!(channel.recycle_failures(), 1);

        let oversized = ffi::mpmc_shm_message {
            owner: ptr::null_mut(),
            slot: 0,
            len: channel.slot_size() + 1,
            data: ptr::addr_of!(byte),
        };
        assert_eq!(
            channel.received_message(oversized).unwrap_err(),
            TryRecvError::Corrupt
        );
        assert_eq!(channel.recycle_failures(), 2);

        drop(channel);
        cleanup(&channel_name);
    }

    #[test]
    fn null_reservation_buffers_and_oversized_publishes_are_rejected() {
        let channel_name = name("reservation");
        cleanup(&channel_name);
        let channel = Channel::connect(&channel_name, config(2, 8)).expect("connect");

        let ticket = ffi::mpmc_shm_ticket {
            owner: ptr::null_mut(),
            slot: 0,
        };
        let rejected_corrupt = {
            let rejected = open_reservation(&channel, ticket, ptr::null_mut(), 8);
            matches!(rejected, Err(TrySendError::Corrupt))
        };
        assert!(rejected_corrupt);

        let error = channel
            .send_with(|_slot| (usize::MAX, ()))
            .expect_err("oversized value");
        assert_eq!(error, TrySendError::TooLarge);
        channel.try_send(b"ok").expect("channel stays usable");

        drop(channel);
        cleanup(&channel_name);
    }

    #[test]
    fn recovering_a_live_channel_reports_busy() {
        let channel_name = name("recover-busy");
        cleanup(&channel_name);
        let channel = Channel::connect(&channel_name, config(2, 8)).expect("connect");
        assert_eq!(Channel::recover(&channel_name), Err(RemoveError::Busy));
        drop(channel);
        cleanup(&channel_name);
    }

    #[test]
    fn channel_and_message_debug_describe_the_handle() {
        let channel_name = name("debug");
        cleanup(&channel_name);
        let channel = Channel::connect(&channel_name, config(2, 8)).expect("connect");
        assert_eq!(
            format!("{channel:?}"),
            "Channel { capacity: 2, slot_size: 8, .. }"
        );

        channel.try_send(b"abc").expect("send");
        let message = channel.try_recv().expect("receive").expect("message");
        assert_eq!(format!("{message:?}"), "Message { len: 3, .. }");
        drop(message);

        drop(channel);
        cleanup(&channel_name);
    }

    #[test]
    fn config_accepts_the_exact_boundaries() {
        assert!(Config::new(2, 1).is_ok());
        assert!(Config::new(1 << 24, 1).is_ok());
        assert!(Config::new(2, 1 << 30).is_ok());
        assert_eq!(Config::new(3, 8).unwrap_err(), ConfigError::InvalidSlots(3));
        assert_eq!(
            Config::new(2, 0).unwrap_err(),
            ConfigError::InvalidSlotSize(0)
        );
        assert_eq!(
            Config::new(1 << 24, 1 << 30).unwrap_err(),
            ConfigError::MappingTooLarge
        );
    }
}
