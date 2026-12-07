// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0
// The contents of this file are subject to the Common Public Attribution
// License Version 1.0 (the "License"); you may not use this file except in
// compliance with the License. You may obtain a copy of the License at
// https://opensource.org/license/cpal-1-0.
// The Original Code is mpmc-lean. The Initial Developer is Mohammad Mahdi
// Abdollahpour. See LICENSE and NOTICE.

//! Private FFI declarations for `include/mpmc/shm.h`.
//!
//! The types here mirror the C layout exactly.  Nothing in this module is
//! public API; `crate::shm` is the safe wrapper.

use std::os::raw::{c_char, c_int, c_void};

/// Opaque C channel handle.  Its layout belongs to `bindings/c/src/mpmc_shm.c`.
#[repr(C)]
pub struct mpmc_shm {
    _private: [u8; 0],
}

/// Versioned C configuration (`mpmc_shm_config`).
#[repr(C)]
#[derive(Clone, Copy)]
pub struct mpmc_shm_config {
    pub size: u32,
    pub peers: u32,
    pub slots: u64,
    pub slot_size: u64,
}

/// Single-use writable reservation (`mpmc_shm_ticket`).
#[repr(C)]
#[derive(Clone, Copy)]
pub struct mpmc_shm_ticket {
    pub owner: *mut mpmc_shm,
    pub slot: u64,
}

/// Single-use received message (`mpmc_shm_message`).
#[repr(C)]
#[derive(Clone, Copy)]
pub struct mpmc_shm_message {
    pub owner: *mut mpmc_shm,
    pub slot: u64,
    pub len: u64,
    pub data: *const u8,
}

/// 128-bit nonce (`mpmc_shm_nonce`).
#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct mpmc_shm_nonce {
    pub lo: u64,
    pub hi: u64,
}

/// C status values from `mpmc_shm_status`.
pub mod status {
    use std::os::raw::c_int;

    pub const OK: c_int = 0;
    pub const EMPTY: c_int = 1;
    pub const NO_BUFFER: c_int = 2;
    pub const TOO_LARGE: c_int = 3;
    pub const EXHAUSTED: c_int = 4;
    pub const REMOVED: c_int = 5;
    pub const CORRUPT: c_int = 6;
    pub const FORKED: c_int = 7;
    pub const INVALID: c_int = 8;
    pub const INVALID_NAME: c_int = 9;
    pub const INVALID_CONFIG: c_int = 10;
    pub const TRUST_NOT_DECLARED: c_int = 11;
    pub const TIMEOUT: c_int = 12;
    pub const BUSY: c_int = 13;
    pub const MISMATCH: c_int = 14;
    pub const VERSION_MISMATCH: c_int = 15;
    pub const PERMISSION: c_int = 16;
    #[allow(dead_code)] // ABI mirror; the safe mapping folds it into its wildcard.
    pub const IO: c_int = 17;
    pub const UNSUPPORTED: c_int = 18;
    pub const NO_SPACE: c_int = 19;
    pub const NOT_FOUND: c_int = 20;
    pub const NAME_COLLISION: c_int = 21;
}

/// `MPMC_SHM_PEERS_SAME_UID`.
pub const PEERS_SAME_UID: u32 = 1;

/// C values from `mpmc_shm_atomic_backend`.
pub mod atomic_backend {
    use std::os::raw::c_int;

    #[allow(dead_code)] // ABI mirror; the safe mapping folds it into its wildcard.
    pub const UNAVAILABLE: c_int = 0;
    pub const X86_64_CMPXCHG16B: c_int = 1;
    pub const ARM64_LSE: c_int = 2;
    pub const ARM64_LLSC_EXPERIMENTAL: c_int = 3;
}

extern "C" {
    pub fn mpmc_shm_connect(
        name: *const c_char,
        config: *const mpmc_shm_config,
        error: *mut c_int,
    ) -> *mut mpmc_shm;

    pub fn mpmc_shm_close(channel: *mut mpmc_shm);

    pub fn mpmc_shm_remove(name: *const c_char, error: *mut c_int) -> c_int;

    pub fn mpmc_shm_remove_if_generation(
        name: *const c_char,
        expected: mpmc_shm_nonce,
        error: *mut c_int,
    ) -> c_int;

    pub fn mpmc_shm_recover(name: *const c_char, error: *mut c_int) -> c_int;

    pub fn mpmc_shm_send(channel: *mut mpmc_shm, data: *const c_void, len: u64) -> c_int;

    pub fn mpmc_shm_try_reserve(
        channel: *mut mpmc_shm,
        buffer: *mut *mut c_void,
        capacity: *mut u64,
        ticket: *mut mpmc_shm_ticket,
    ) -> c_int;

    pub fn mpmc_shm_publish(
        channel: *mut mpmc_shm,
        ticket: *mut mpmc_shm_ticket,
        len: u64,
    ) -> c_int;

    pub fn mpmc_shm_cancel(channel: *mut mpmc_shm, ticket: *mut mpmc_shm_ticket) -> c_int;

    pub fn mpmc_shm_try_recv(channel: *mut mpmc_shm, message: *mut mpmc_shm_message) -> c_int;

    pub fn mpmc_shm_release(channel: *mut mpmc_shm, message: *mut mpmc_shm_message) -> c_int;

    pub fn mpmc_shm_requeue(channel: *mut mpmc_shm, message: *mut mpmc_shm_message) -> c_int;

    pub fn mpmc_shm_capacity(channel: *const mpmc_shm) -> u64;
    pub fn mpmc_shm_slot_size(channel: *const mpmc_shm) -> u64;
    pub fn mpmc_shm_generation(channel: *const mpmc_shm) -> mpmc_shm_nonce;

    pub fn mpmc_shm_atomic_backend_class() -> c_int;
}
