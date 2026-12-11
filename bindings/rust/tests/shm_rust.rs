// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0
// The contents of this file are subject to the Common Public Attribution
// License Version 1.0 (the "License"); you may not use this file except in
// compliance with the License. You may obtain a copy of the License at
// https://opensource.org/license/cpal-1-0.
// The Original Code is mpmc-lean. The Initial Developer is Mohammad Mahdi
// Abdollahpour. See LICENSE and NOTICE.

//! Integration tests for the shared-memory Rust API.
//!
//! Tests follow Arrange-Act-Assert. The cross-process helpers perform the
//! exercised exchange and assert its outcome; the child-process entry point
//! documents its deliberate exception inline because the role loop is the
//! operation under test.

use std::env;
use std::fs;
use std::path::PathBuf;
use std::process::{Child, Command, Stdio};
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Mutex, MutexGuard};
use std::thread;
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

use mpmc_lean::shm::{
    atomic_backend, AtomicBackend, Channel, Config, ConfigError, ConnectError, Peers, RemoveError,
    TryRecvError, TrySendError,
};

const CHILD_TEST: &str = "shm_child_process_entry";
const ENV_ROLE: &str = "MPMC_SHM_RUST_ROLE";
const ENV_NAME: &str = "MPMC_SHM_RUST_NAME";
const ENV_SLOTS: &str = "MPMC_SHM_RUST_SLOTS";
const ENV_SLOT_SIZE: &str = "MPMC_SHM_RUST_SLOT_SIZE";
const ENV_PRODUCER: &str = "MPMC_SHM_RUST_PRODUCER";
const ENV_PRODUCERS: &str = "MPMC_SHM_RUST_PRODUCERS";
const ENV_COUNT: &str = "MPMC_SHM_RUST_COUNT";
const ENV_RESULT: &str = "MPMC_SHM_RUST_RESULT";
const ENV_READY: &str = "MPMC_SHM_RUST_READY";

const STOP_TAG: u64 = u64::MAX;

static NAME_COUNTER: AtomicU64 = AtomicU64::new(0);

/// Serializes the tests in this binary.
///
/// `std::process::Command` forks; a child inherits every open descriptor
/// until it execs.  Inherited `.live` descriptors keep their `flock` alive,
/// so a channel created by one test would otherwise appear to have a holder
/// while another test is forking.  The C contract requires `exec`/`_exit` in
/// a forked child, and this lock keeps that fork window away from the other
/// channel lifecycle tests.
static SERIAL: Mutex<()> = Mutex::new(());

fn serial() -> MutexGuard<'static, ()> {
    SERIAL
        .lock()
        .unwrap_or_else(std::sync::PoisonError::into_inner)
}

fn unique_name(prefix: &str) -> String {
    let nanos = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .expect("system clock")
        .as_nanos();
    let counter = NAME_COUNTER.fetch_add(1, Ordering::Relaxed);
    format!("rust-shm-{prefix}-{}-{nanos}-{counter}", std::process::id())
}

fn trusted_config(slots: u64, slot_size: u64) -> Config {
    Config::new(slots, slot_size)
        .expect("valid geometry")
        .trust_peers(Peers::SameUid)
}

fn create(name: &str, slots: u64, slot_size: u64) -> Channel {
    Channel::connect(name, trusted_config(slots, slot_size))
        .unwrap_or_else(|error| panic!("connect {name:?} ({slots} x {slot_size}): {error}"))
}

fn backoff(spins: &mut u32) {
    if *spins % 64 == 0 {
        thread::yield_now();
    } else {
        std::hint::spin_loop();
    }
    *spins = spins.wrapping_add(1);
}

// ---------------------------------------------------------------------------
// Configuration, names, and error mapping
// ---------------------------------------------------------------------------

#[test]
fn config_and_name_validation() {
    // Arrange
    let _serial = serial();
    let name = unique_name("trust");
    let bad_names = ["", ".", "..", "a/b"];
    let too_long = "a".repeat(201);

    // Act
    let zero_slots = Config::new(0, 64).unwrap_err();
    let one_slot = Config::new(1, 64).unwrap_err();
    let three_slots = Config::new(3, 64).unwrap_err();
    let excess_slots = Config::new(1 << 25, 64).unwrap_err();
    let zero_slot_size = Config::new(2, 0).unwrap_err();
    let excess_slot_size = Config::new(2, (1 << 30) + 1).unwrap_err();
    let mapping_too_large = Config::new(1 << 24, 1 << 30).unwrap_err();
    // Minimum geometry and boundary geometries are accepted.
    let minimum_geometry = Config::new(2, 1);
    let maximum_slot_size = Config::new(2, 1 << 30);
    let maximum_slot_count = Config::new(1 << 24, 1);
    let common_geometry = Config::new(4096, 64);

    let undeclared_trust = Channel::connect(&name, Config::new(2, 64).expect("config")).map(|_| ());
    let bad_name_results = bad_names
        .iter()
        .map(|&bad| {
            (
                bad,
                Channel::connect(bad, trusted_config(2, 64)).map(|_| ()),
                Channel::remove(bad),
            )
        })
        .collect::<Vec<_>>();
    let nul_name = Channel::connect("a\0b", trusted_config(2, 64)).map(|_| ());
    let long_name = Channel::connect(&too_long, trusted_config(2, 64)).map(|_| ());
    // Removing a name that does not exist is idempotent.
    let missing_remove = Channel::remove(&unique_name("missing"));

    // Assert
    assert_eq!(zero_slots, ConfigError::InvalidSlots(0));
    assert_eq!(one_slot, ConfigError::InvalidSlots(1));
    assert_eq!(three_slots, ConfigError::InvalidSlots(3));
    assert_eq!(excess_slots, ConfigError::InvalidSlots(1 << 25));
    assert_eq!(zero_slot_size, ConfigError::InvalidSlotSize(0));
    assert_eq!(
        excess_slot_size,
        ConfigError::InvalidSlotSize((1 << 30) + 1)
    );
    assert_eq!(mapping_too_large, ConfigError::MappingTooLarge);
    assert!(minimum_geometry.is_ok());
    assert!(maximum_slot_size.is_ok());
    assert!(maximum_slot_count.is_ok());
    assert!(common_geometry.is_ok());
    assert_eq!(undeclared_trust, Err(ConnectError::TrustNotDeclared));
    for (bad, connect, remove) in &bad_name_results {
        assert_eq!(connect, &Err(ConnectError::InvalidName), "name {bad:?}");
        assert_eq!(remove, &Err(RemoveError::InvalidName));
    }
    assert_eq!(nul_name, Err(ConnectError::InvalidName));
    assert_eq!(long_name, Err(ConnectError::InvalidName));
    assert_eq!(missing_remove, Ok(()));
}

// ---------------------------------------------------------------------------
// Single-process behavior
// ---------------------------------------------------------------------------

#[test]
fn single_process_fifo_zero_length_and_wraparound() {
    // Arrange
    let _serial = serial();
    let name = unique_name("fifo");
    let channel = create(&name, 8, 16);

    // Act
    let capacity = channel.capacity();
    let slot_size = channel.slot_size();
    let _generation = channel.generation();

    for value in 0..8u64 {
        channel
            .try_send(&value.to_le_bytes())
            .expect("queue has space");
    }
    let overflow = channel.try_send(b"x");
    let too_large = channel.try_send(&[0u8; 17]);

    let messages = (0..8u64)
        .map(|_| {
            channel
                .try_recv()
                .expect("receive")
                .expect("message is available")
                .to_vec()
        })
        .collect::<Vec<_>>();
    let empty_receive = channel.try_recv().expect("empty receive").is_none();

    // Zero-length messages are valid and expose an empty slice.
    channel.try_send(&[]).expect("empty message");
    let empty = channel
        .try_recv()
        .expect("receive empty")
        .expect("empty message is available");
    let empty_len = empty.len();
    drop(empty);

    // Wraparound: many full cycles through the ring.
    let mut observed = Vec::new();
    for round in 0..200u64 {
        for index in 0..8u64 {
            let value = round * 8 + index;
            channel
                .try_send(&value.to_le_bytes())
                .expect("queue has space");
        }
        for _ in 0..8u64 {
            observed.push(
                channel
                    .try_recv()
                    .expect("receive")
                    .expect("message is available")
                    .to_vec(),
            );
        }
    }

    drop(channel);
    let removed = Channel::remove(&name);

    // Assert
    assert_eq!(capacity, 8);
    assert_eq!(slot_size, 16);
    assert_eq!(overflow, Err(TrySendError::NoBuffer));
    assert_eq!(too_large, Err(TrySendError::TooLarge));
    let expected_messages = (0..8u64)
        .map(|value| value.to_le_bytes().to_vec())
        .collect::<Vec<_>>();
    assert_eq!(messages, expected_messages);
    assert!(empty_receive);
    assert_eq!(empty_len, 0);
    let expected_observed = (0..200u64 * 8)
        .map(|value| value.to_le_bytes().to_vec())
        .collect::<Vec<_>>();
    assert_eq!(observed, expected_observed);
    assert_eq!(removed, Ok(()));
}

#[test]
fn connect_mismatch_and_fresh_generation() {
    // Arrange
    let _serial = serial();
    let name = unique_name("mismatch");
    let channel = create(&name, 4, 32);

    // Act
    let slots_mismatch = Channel::connect(&name, trusted_config(8, 32)).map(|_| ());
    let slot_size_mismatch = Channel::connect(&name, trusted_config(4, 64)).map(|_| ());
    drop(channel);

    // With no live holders, the name is reclaimed as a fresh generation.
    let fresh = create(&name, 8, 32);
    let fresh_capacity = fresh.capacity();
    let fresh_slot_size = fresh.slot_size();
    drop(fresh);
    let removed = Channel::remove(&name);

    // Assert
    assert_eq!(slots_mismatch, Err(ConnectError::Mismatch));
    assert_eq!(slot_size_mismatch, Err(ConnectError::Mismatch));
    assert_eq!(fresh_capacity, 8);
    assert_eq!(fresh_slot_size, 32);
    assert_eq!(removed, Ok(()));
}

#[test]
fn message_drop_releases_the_slot() {
    // Arrange
    let _serial = serial();
    let name = unique_name("drop");
    let channel = create(&name, 2, 8);
    channel.try_send(b"a").expect("first");
    channel.try_send(b"b").expect("second");

    // Act
    let overflow = channel.try_send(b"c");
    let received = {
        let message = channel
            .try_recv()
            .expect("receive")
            .expect("message is available");
        let bytes = message.to_vec();
        drop(message);
        bytes
    };

    // Dropping the message returned its slot to the free queue.
    channel.try_send(b"c").expect("released slot is reusable");
    drop(channel);
    let removed = Channel::remove(&name);

    // Assert
    assert_eq!(overflow, Err(TrySendError::NoBuffer));
    assert_eq!(received.as_slice(), b"a");
    assert_eq!(removed, Ok(()));
}

#[test]
fn message_checked_release_returns_the_slot() {
    // Arrange
    let _serial = serial();
    let name = unique_name("checked-release");
    let channel = create(&name, 2, 8);
    channel.try_send(b"a").expect("first");
    channel.try_send(b"b").expect("second");

    // Act
    let message = channel
        .try_recv()
        .expect("receive")
        .expect("message is available");
    let received = message.to_vec();
    let release = message.release();

    channel.try_send(b"c").expect("released slot is reusable");
    drop(channel);
    let removed = Channel::remove(&name);

    // Assert
    assert_eq!(received.as_slice(), b"a");
    assert!(release.is_ok());
    assert_eq!(removed, Ok(()));
}

#[test]
fn message_requeue_preserves_payload_and_publication_order() {
    // Arrange
    let _serial = serial();
    let name = unique_name("requeue");
    let channel = create(&name, 4, 16);
    channel.try_send(b"first").expect("first");
    channel.try_send(b"second").expect("second");

    // Act
    let first = channel.try_recv().expect("receive").expect("first message");
    let first_bytes = first.to_vec();
    let first_requeue = first.requeue();

    // The requeued descriptor is a new tail event.
    channel.try_send(b"third").expect("third");

    let second = channel
        .try_recv()
        .expect("receive")
        .expect("second message");
    let second_bytes = second.to_vec();
    drop(second);

    let first_again = channel
        .try_recv()
        .expect("receive")
        .expect("requeued message");
    let first_again_bytes = first_again.to_vec();
    drop(first_again);

    let third = channel.try_recv().expect("receive").expect("third message");
    let third_bytes = third.to_vec();
    drop(third);

    let empty_receive = channel.try_recv().expect("empty receive").is_none();

    // Empty payloads keep their zero length across a requeue.
    channel.try_send(&[]).expect("empty");
    let empty = channel
        .try_recv()
        .expect("receive empty")
        .expect("empty message");
    let empty_is_empty = empty.is_empty();
    let empty_requeue = empty.requeue();
    let empty_again = channel
        .try_recv()
        .expect("receive requeued empty")
        .expect("empty message");
    let empty_again_is_empty = empty_again.is_empty();
    let empty_release = empty_again.release();

    let failures = channel.recycle_failures();
    drop(channel);
    let removed = Channel::remove(&name);

    // Assert
    assert_eq!(first_bytes.as_slice(), b"first");
    assert!(first_requeue.is_ok());
    assert_eq!(second_bytes.as_slice(), b"second");
    assert_eq!(first_again_bytes.as_slice(), b"first");
    assert_eq!(third_bytes.as_slice(), b"third");
    assert!(empty_receive);
    assert!(empty_is_empty);
    assert!(empty_requeue.is_ok());
    assert!(empty_again_is_empty);
    assert!(empty_release.is_ok());
    assert_eq!(failures, 0);
    assert_eq!(removed, Ok(()));
}

#[test]
fn requeue_after_retirement_keeps_the_issued_token_usable() {
    // Arrange
    let _serial = serial();
    let name = unique_name("requeue-retired");
    let channel = create(&name, 2, 8);
    channel.try_send(b"late").expect("send");
    Channel::remove(&name).expect("retire");

    // Act
    let message = channel
        .try_recv()
        .expect("receive after retirement")
        .expect("pre-retirement message");
    let message_bytes = message.to_vec();
    let requeue = message.requeue();

    let again = channel
        .try_recv()
        .expect("receive requeued")
        .expect("requeued message");
    let again_bytes = again.to_vec();
    let release = again.release();

    let after_release = matches!(channel.try_recv(), Err(TryRecvError::Removed));
    let failures = channel.recycle_failures();
    drop(channel);
    let removed = Channel::remove(&name);

    // Assert
    assert_eq!(message_bytes.as_slice(), b"late");
    assert!(requeue.is_ok());
    assert_eq!(again_bytes.as_slice(), b"late");
    assert!(release.is_ok());
    assert!(after_release);
    assert_eq!(failures, 0);
    assert_eq!(removed, Ok(()));
}

#[test]
fn remove_if_generation_fences_a_different_generation() {
    // Arrange
    let _serial = serial();
    let name = unique_name("fenced-remove");
    let channel = create(&name, 4, 8);
    let generation = channel.generation();

    // Act
    // A wrong nonce is rejected and leaves the channel usable.
    let wrong_nonce = Channel::remove_if_generation(&name, generation ^ 1);
    channel.try_send(b"alive").expect("channel is still live");
    let message = channel.try_recv().expect("receive").expect("message");
    let alive_bytes = message.to_vec();
    drop(message);

    // The matching nonce retires exactly this generation.
    let matching_nonce = Channel::remove_if_generation(&name, generation);
    let after_retirement = channel.try_send(b"x");

    drop(channel);
    // Missing is success, matching `Channel::remove`.
    let missing = Channel::remove_if_generation(&name, generation);
    let empty_name = Channel::remove_if_generation("", generation);
    let bad_name = Channel::remove_if_generation("bad/name", generation);

    // Assert
    assert_eq!(wrong_nonce, Err(RemoveError::Mismatch));
    assert_eq!(alive_bytes.as_slice(), b"alive");
    assert_eq!(matching_nonce, Ok(()));
    assert_eq!(after_retirement, Err(TrySendError::Removed));
    assert_eq!(missing, Ok(()));
    assert_eq!(empty_name, Err(RemoveError::InvalidName));
    assert_eq!(bad_name, Err(RemoveError::InvalidName));
}

#[test]
fn remove_if_generation_fences_a_recreated_channel() {
    // Arrange
    let _serial = serial();
    let name = unique_name("fenced-recreate");
    let first = create(&name, 2, 8);
    let stale = first.generation();
    drop(first);

    let second = create(&name, 2, 8);
    let current = second.generation();

    // Act
    let stale_removal = Channel::remove_if_generation(&name, stale);
    let current_removal = Channel::remove_if_generation(&name, current);
    let after_retirement = second.try_send(b"x");

    drop(second);
    let removed = Channel::remove(&name);

    // Assert
    assert_ne!(stale, current, "a recreated channel gets a fresh nonce");
    assert_eq!(stale_removal, Err(RemoveError::Mismatch));
    assert_eq!(current_removal, Ok(()));
    assert_eq!(after_retirement, Err(TrySendError::Removed));
    assert_eq!(removed, Ok(()));
}

#[test]
fn atomic_backend_is_reported_consistently() {
    // Arrange
    let backend = atomic_backend();

    // Act
    let reported_again = atomic_backend();

    // Assert
    assert_eq!(backend, reported_again);
    // The live-channel tests in this binary need a supported backend.
    assert_ne!(backend, AtomicBackend::Unavailable);
    #[cfg(target_arch = "x86_64")]
    assert_eq!(backend, AtomicBackend::X86_64Cmpxchg16b);
    #[cfg(target_arch = "aarch64")]
    assert!(matches!(
        backend,
        AtomicBackend::Arm64Lse | AtomicBackend::Arm64LlscExperimental
    ));
    #[cfg(not(any(target_arch = "x86_64", target_arch = "aarch64")))]
    assert!(matches!(
        backend,
        AtomicBackend::Unavailable
            | AtomicBackend::X86_64Cmpxchg16b
            | AtomicBackend::Arm64Lse
            | AtomicBackend::Arm64LlscExperimental
    ));
}

#[test]
fn forgetting_a_message_leaks_one_slot_but_remains_safe() {
    // Arrange
    let _serial = serial();
    let name = unique_name("forget");
    let channel = create(&name, 2, 8);
    channel.try_send(b"a").expect("first");
    channel.try_send(b"b").expect("second");

    // Act
    let message = channel
        .try_recv()
        .expect("receive")
        .expect("message is available");
    std::mem::forget(message);

    // One slot is still held by the abandoned token, so capacity drops.
    let overflow = channel.try_send(b"c");

    // The borrow ended with `forget`; closing the channel is legal and the
    // C close path tolerates the abandoned token.
    drop(channel);
    let removed = Channel::remove(&name);

    // Assert
    assert_eq!(overflow, Err(TrySendError::NoBuffer));
    assert_eq!(removed, Ok(()));
}

#[test]
fn remove_is_nonterminal_until_drained() {
    // Arrange
    let _serial = serial();
    let name = unique_name("remove");
    let channel = create(&name, 4, 8);
    channel.try_send(b"one").expect("send");

    // Act
    let retirement = Channel::remove(&name);
    let after_retirement = channel.try_send(b"two");

    let message = channel
        .try_recv()
        .expect("drain after retirement")
        .expect("pre-removal message is delivered");
    let delivered = message.to_vec();
    drop(message);

    let drained = matches!(channel.try_recv(), Err(TryRecvError::Removed));

    drop(channel);
    // Already unlinked by the last close, or never found: both mean success.
    let second_remove = Channel::remove(&name);

    // Assert
    assert!(retirement.is_ok());
    assert_eq!(after_retirement, Err(TrySendError::Removed));
    assert_eq!(delivered.as_slice(), b"one");
    assert!(drained);
    assert_eq!(second_remove, Ok(()));
}

// ---------------------------------------------------------------------------
// Zero-copy send
// ---------------------------------------------------------------------------

#[test]
fn send_with_value_length_and_too_large() {
    // Arrange
    let _serial = serial();
    let name = unique_name("sendwith");
    let channel = create(&name, 2, 16);

    // Act
    let mut buffer_len = 0;
    let value = channel
        .send_with(|buffer| {
            buffer_len = buffer.len();
            buffer[..5].copy_from_slice(b"hello");
            (5, 0xfeed_u32)
        })
        .expect("send_with");

    let message = channel
        .try_recv()
        .expect("receive")
        .expect("message is available");
    let received = message.to_vec();
    drop(message);

    // An empty message is a successful publication.
    let empty_published = channel.send_with(|_| (0, ()));
    let empty = channel
        .try_recv()
        .expect("receive empty")
        .expect("empty message is available");
    let empty_len = empty.len();
    drop(empty);

    // A returned length above the slot size recycles the reservation.
    let too_large = channel.send_with(|buffer| {
        buffer[0] = 0xff;
        (17, ())
    });

    // Both slots are still available.
    channel.try_send(b"a").expect("slot was recycled");
    channel.try_send(b"b").expect("second slot");

    // Assert
    assert_eq!(buffer_len, 16);
    assert_eq!(value, 0xfeed);
    assert_eq!(received.as_slice(), b"hello");
    assert_eq!(empty_published, Ok(()));
    assert_eq!(empty_len, 0);
    assert_eq!(too_large, Err(TrySendError::TooLarge));
}

#[test]
fn send_with_panic_cancels_without_publishing() {
    // Arrange
    let _serial = serial();
    let name = unique_name("panic");
    let channel = create(&name, 2, 8);

    // Act
    let result = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        let _ = channel.send_with::<(), _>(|buffer| {
            buffer[0] = 0xff;
            panic!("intentional test panic");
        });
    }));

    // The reservation was cancelled: no partial message, both slots free.
    channel.try_send(b"a").expect("first slot");
    channel.try_send(b"b").expect("second slot");
    let overflow = channel.try_send(b"c");

    let mut lengths = Vec::new();
    while let Some(message) = channel.try_recv().expect("drain") {
        lengths.push(message.len());
    }

    drop(channel);
    let removed = Channel::remove(&name);

    // Assert
    assert!(result.is_err(), "the closure panic must unwind");
    assert_eq!(overflow, Err(TrySendError::NoBuffer));
    assert!(lengths.iter().all(|&length| length == 1));
    assert_eq!(lengths.len(), 2);
    assert_eq!(removed, Ok(()));
}

fn assert_send_sync<T: Send + Sync>() {}

#[test]
fn channel_is_send_and_sync() {
    // Arrange: there is no runtime state to prepare.
    // Act: the compile-time trait bound is the operation under test.
    // Assert: if the bound did not hold, this would not compile. This is a
    // deliberate compile-time check rather than a runtime assertion.
    assert_send_sync::<Channel>();
}

// ---------------------------------------------------------------------------
// Cross-process tests
//
// The integration test binary re-executes itself with `--ignored --exact` to
// run `shm_child_process_entry` as an ordinary child process.  No libc or
// extra dependency is needed.
// ---------------------------------------------------------------------------

fn message_producer(payload: &[u8]) -> u64 {
    let mut bytes = [0u8; 8];
    bytes.copy_from_slice(&payload[..8]);
    u64::from_le_bytes(bytes)
}

fn message_sequence(payload: &[u8]) -> u64 {
    let mut bytes = [0u8; 8];
    bytes.copy_from_slice(&payload[8..16]);
    u64::from_le_bytes(bytes)
}

fn fill_payload(payload: &mut [u8], producer: u64, sequence: u64) {
    assert!(payload.len() >= 16, "cross-process payloads need 16 bytes");
    payload[..8].copy_from_slice(&producer.to_le_bytes());
    payload[8..16].copy_from_slice(&sequence.to_le_bytes());
    for (index, byte) in payload[16..].iter_mut().enumerate() {
        *byte = expected_byte(producer, sequence, index);
    }
}

fn expected_byte(producer: u64, sequence: u64, index: usize) -> u8 {
    producer.to_le_bytes()[0]
        .wrapping_mul(31)
        .wrapping_add(sequence.to_le_bytes()[0].wrapping_mul(17))
        .wrapping_add(index.to_le_bytes()[0].wrapping_mul(7))
}

fn check_payload(payload: &[u8], producer: u64, sequence: u64) -> bool {
    if payload.len() < 16
        || message_producer(payload) != producer
        || message_sequence(payload) != sequence
    {
        return false;
    }
    for (index, byte) in payload[16..].iter().enumerate() {
        if *byte != expected_byte(producer, sequence, index) {
            return false;
        }
    }
    true
}

fn mix(mut value: u64) -> u64 {
    value ^= value >> 33;
    value = value.wrapping_mul(0xff51_afd7_ed55_8ccd);
    value ^= value >> 33;
    value
}

fn message_hash(producer: u64, sequence: u64) -> u64 {
    mix(producer
        .wrapping_mul(0x9e37_79b9_7f4a_7c15)
        .wrapping_add(sequence))
}

fn expected_checksum(producers: u64, count: u64) -> u64 {
    let mut sum = 0u64;
    for producer in 0..producers {
        for sequence in 0..count {
            sum = sum.wrapping_add(message_hash(producer, sequence));
        }
    }
    sum
}

fn result_path(label: &str) -> PathBuf {
    let nanos = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .expect("system clock")
        .as_nanos();
    env::temp_dir().join(format!(
        "mpmc-shm-rust-{label}-{}-{nanos}.txt",
        std::process::id()
    ))
}

struct ChildSpec<'a> {
    role: &'a str,
    name: &'a str,
    slots: u64,
    slot_size: u64,
    producer: u64,
    producers: u64,
    count: u64,
    result: Option<&'a PathBuf>,
    ready: Option<&'a PathBuf>,
}

fn spawn_child(spec: &ChildSpec<'_>) -> Child {
    let exe = env::current_exe().expect("current test executable");
    let mut command = Command::new(exe);
    command
        .args(["--ignored", "--exact", CHILD_TEST, "--nocapture"])
        .env(ENV_ROLE, spec.role)
        .env(ENV_NAME, spec.name)
        .env(ENV_SLOTS, spec.slots.to_string())
        .env(ENV_SLOT_SIZE, spec.slot_size.to_string())
        .env(ENV_PRODUCER, spec.producer.to_string())
        .env(ENV_PRODUCERS, spec.producers.to_string())
        .env(ENV_COUNT, spec.count.to_string())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped());
    match spec.result {
        Some(path) => {
            command.env(ENV_RESULT, path);
        }
        None => {
            command.env_remove(ENV_RESULT);
        }
    }
    match spec.ready {
        Some(path) => {
            command.env(ENV_READY, path);
        }
        None => {
            command.env_remove(ENV_READY);
        }
    }
    command.spawn().expect("spawn child process")
}

fn wait_ready(paths: &[&PathBuf], children: &mut [&mut Child], label: &str) {
    let deadline = Instant::now() + Duration::from_secs(60);
    while !paths.iter().all(|path| path.exists()) {
        for child in children.iter_mut() {
            if let Ok(Some(status)) = child.try_wait() {
                panic!("{label} exited before becoming ready: {status}");
            }
        }
        assert!(Instant::now() < deadline, "{label} did not become ready");
        thread::sleep(Duration::from_millis(5));
    }
}

fn wait_child(child: Child, label: &str) {
    let mut child = child;
    let deadline = Instant::now() + Duration::from_secs(120);
    loop {
        match child.try_wait() {
            Ok(Some(_)) => {
                let output = child.wait_with_output().expect("collect child output");
                assert!(
                    output.status.success(),
                    "{label} failed with {}\nstdout:\n{}\nstderr:\n{}",
                    output.status,
                    String::from_utf8_lossy(&output.stdout),
                    String::from_utf8_lossy(&output.stderr)
                );
                return;
            }
            Ok(None) => {
                if Instant::now() >= deadline {
                    let _ = child.kill();
                    let _ = child.wait();
                    panic!("{label} timed out");
                }
                thread::sleep(Duration::from_millis(5));
            }
            Err(error) => panic!("{label} wait failed: {error}"),
        }
    }
}

fn send_real_message(channel: &Channel, producer: u64, sequence: u64, deadline: Instant) {
    let mut spins = 0u32;
    loop {
        let result = channel.send_with(|buffer| {
            fill_payload(buffer, producer, sequence);
            (buffer.len(), ())
        });
        match result {
            Ok(()) => return,
            Err(TrySendError::NoBuffer) => {
                assert!(Instant::now() < deadline, "producer timed out");
                backoff(&mut spins);
            }
            Err(error) => panic!("producer send failed: {error}"),
        }
    }
}

fn send_stops(channel: &Channel, count: usize, deadline: Instant) {
    for _ in 0..count {
        let mut spins = 0u32;
        loop {
            match channel.try_send(&STOP_TAG.to_le_bytes()) {
                Ok(()) => break,
                Err(TrySendError::NoBuffer) => {
                    assert!(Instant::now() < deadline, "stop send timed out");
                    backoff(&mut spins);
                }
                Err(error) => panic!("stop send failed: {error}"),
            }
        }
    }
}

fn read_result(path: &PathBuf) -> (u64, u64) {
    let text = fs::read_to_string(path).expect("read child result");
    let mut fields = text.split_whitespace();
    let count = fields
        .next()
        .expect("result count")
        .parse::<u64>()
        .expect("count is an integer");
    let checksum = fields
        .next()
        .expect("result checksum")
        .parse::<u64>()
        .expect("checksum is an integer");
    (count, checksum)
}

fn run_1p1c(slot_size: u64, count: u64) {
    let name = unique_name(&format!("1p1c-{slot_size}"));
    let channel = create(&name, 16, slot_size);
    let result = result_path("1p1c");
    let ready = result_path("1p1c-ready");
    let _ = fs::remove_file(&result);
    let _ = fs::remove_file(&ready);
    let mut consumer = spawn_child(&ChildSpec {
        role: "consumer",
        name: &name,
        slots: 16,
        slot_size,
        producer: 0,
        producers: 1,
        count,
        result: Some(&result),
        ready: Some(&ready),
    });
    wait_ready(&[&ready], &mut [&mut consumer], "1P1C consumer");

    let deadline = Instant::now() + Duration::from_secs(90);
    for sequence in 0..count {
        send_real_message(&channel, 0, sequence, deadline);
    }
    send_stops(&channel, 1, deadline);
    wait_child(consumer, "1P1C consumer");

    let (seen, checksum) = read_result(&result);
    assert_eq!(seen, count, "consumer did not see every message");
    assert_eq!(checksum, expected_checksum(1, count), "payload checksum");
    let _ = fs::remove_file(&result);
    let _ = fs::remove_file(&ready);

    drop(channel);
    assert_eq!(Channel::remove(&name), Ok(()));
}

fn run_2p2c(slot_size: u64, count: u64) {
    let name = unique_name(&format!("2p2c-{slot_size}"));
    let channel = create(&name, 32, slot_size);
    let result0 = result_path("2p2c-0");
    let result1 = result_path("2p2c-1");
    let ready0 = result_path("2p2c-ready-0");
    let ready1 = result_path("2p2c-ready-1");
    let _ = fs::remove_file(&result0);
    let _ = fs::remove_file(&result1);
    let _ = fs::remove_file(&ready0);
    let _ = fs::remove_file(&ready1);

    let mut consumer0 = spawn_child(&ChildSpec {
        role: "consumer",
        name: &name,
        slots: 32,
        slot_size,
        producer: 0,
        producers: 2,
        count,
        result: Some(&result0),
        ready: Some(&ready0),
    });
    let mut consumer1 = spawn_child(&ChildSpec {
        role: "consumer",
        name: &name,
        slots: 32,
        slot_size,
        producer: 0,
        producers: 2,
        count,
        result: Some(&result1),
        ready: Some(&ready1),
    });
    wait_ready(
        &[&ready0, &ready1],
        &mut [&mut consumer0, &mut consumer1],
        "2P2C consumers",
    );
    let producer1 = spawn_child(&ChildSpec {
        role: "producer",
        name: &name,
        slots: 32,
        slot_size,
        producer: 1,
        producers: 2,
        count,
        result: None,
        ready: None,
    });

    let deadline = Instant::now() + Duration::from_secs(90);
    for sequence in 0..count {
        send_real_message(&channel, 0, sequence, deadline);
    }
    wait_child(producer1, "2P2C producer");

    // After both producers quiesce, real messages precede every stop in FIFO
    // order.  Extra stops and the subsequent retirement observation let each
    // consumer terminate even if one consumer happens to take two stops.
    // Both consumers were connected before production started, so retirement
    // cannot race a consumer that has not attached yet.
    send_stops(&channel, 3, deadline);
    Channel::remove(&name).expect("mark retirement for late consumers");
    wait_child(consumer0, "2P2C consumer 0");
    wait_child(consumer1, "2P2C consumer 1");

    let (seen0, checksum0) = read_result(&result0);
    let (seen1, checksum1) = read_result(&result1);
    assert_eq!(
        seen0 + seen1,
        2 * count,
        "consumers did not collectively see every message"
    );
    assert_eq!(
        checksum0.wrapping_add(checksum1),
        expected_checksum(2, count),
        "collective payload checksum"
    );
    let _ = fs::remove_file(&result0);
    let _ = fs::remove_file(&result1);
    let _ = fs::remove_file(&ready0);
    let _ = fs::remove_file(&ready1);

    drop(channel);
    assert_eq!(Channel::remove(&name), Ok(()));
}

#[test]
fn cross_process_1p1c_64_bytes() {
    // Arrange
    let _serial = serial();

    // Act
    run_1p1c(64, 5000);

    // Assert
    // The helper asserts the received count, payload checksum, and cleanup.
}

#[test]
fn cross_process_1p1c_4_kib() {
    // Arrange
    let _serial = serial();

    // Act
    run_1p1c(4096, 400);

    // Assert
    // The helper asserts the received count, payload checksum, and cleanup.
}

#[test]
fn cross_process_2p2c_64_bytes() {
    // Arrange
    let _serial = serial();

    // Act
    run_2p2c(64, 2000);

    // Assert
    // The helper asserts the collective count, checksum, and cleanup.
}

#[test]
fn cross_process_2p2c_4_kib() {
    // Arrange
    let _serial = serial();

    // Act
    run_2p2c(4096, 250);

    // Assert
    // The helper asserts the collective count, checksum, and cleanup.
}

/// Child-process entry point, selected by `--ignored --exact` and an
/// environment role.  It is ignored during a normal test run.
#[test]
#[ignore = "spawned as a child by the cross-process tests"]
fn shm_child_process_entry() {
    // Arrange
    let Ok(role) = env::var(ENV_ROLE) else {
        return;
    };
    let name = env::var(ENV_NAME).expect("child channel name");
    let slots = env_var_u64(ENV_SLOTS);
    let slot_size = env_var_u64(ENV_SLOT_SIZE);
    let producer = env_var_u64(ENV_PRODUCER);
    let producers = env_var_u64(ENV_PRODUCERS);
    let count = env_var_u64(ENV_COUNT);

    let channel = create(&name, slots, slot_size);
    let deadline = Instant::now() + Duration::from_secs(90);

    // Act
    // Arrange-Act-Assert exception: this child entry point is driven by the
    // parent test. The role-specific producer/consumer helper is the
    // exercised operation and asserts protocol, ordering, and payload
    // invariants as it runs, because those failures must terminate the child.
    match role.as_str() {
        "producer" => child_produce(&channel, producer, count, deadline),
        "consumer" => {
            if let Ok(path) = env::var(ENV_READY) {
                fs::write(path, b"ready\n").expect("write ready file");
            }
            child_consume(&channel, producers, count, slot_size, deadline);
        }
        other => panic!("unknown child role {other:?}"),
    }

    // Assert
    // The consumer helper writes its observed count and checksum, which the
    // parent test asserts after the child exits successfully.
}

fn env_var_u64(key: &str) -> u64 {
    env::var(key)
        .unwrap_or_else(|_| panic!("missing environment variable {key}"))
        .parse()
        .unwrap_or_else(|_| panic!("environment variable {key} is not an integer"))
}

fn child_produce(channel: &Channel, producer: u64, count: u64, deadline: Instant) {
    for sequence in 0..count {
        send_real_message(channel, producer, sequence, deadline);
    }
}

fn child_consume(channel: &Channel, producers: u64, count: u64, slot_size: u64, deadline: Instant) {
    let mut last_sequence: Vec<Option<u64>> =
        vec![None; usize::try_from(producers).expect("producer count fits usize")];
    let mut seen = 0u64;
    let mut checksum = 0u64;
    let mut idle = 0u32;

    loop {
        match channel.try_recv() {
            Ok(Some(message)) => {
                idle = 0;
                if message.len() == 8 && message_producer(&message) == STOP_TAG {
                    break;
                }
                assert_eq!(
                    message.len() as u64,
                    slot_size,
                    "descriptor length does not match slot size"
                );
                let producer = message_producer(&message);
                let sequence = message_sequence(&message);
                assert!(producer < producers, "invalid producer {producer}");
                assert!(sequence < count, "invalid sequence {sequence}");
                assert!(
                    check_payload(&message, producer, sequence),
                    "payload mismatch for producer {producer} sequence {sequence}"
                );
                if let Some(previous) =
                    last_sequence[usize::try_from(producer).expect("producer index fits usize")]
                {
                    assert!(
                        sequence > previous,
                        "producer {producer} was reordered: {previous} then {sequence}"
                    );
                }
                last_sequence[usize::try_from(producer).expect("producer index fits usize")] =
                    Some(sequence);
                seen += 1;
                checksum = checksum.wrapping_add(message_hash(producer, sequence));
            }
            Ok(None) => {
                assert!(Instant::now() < deadline, "consumer timed out");
                backoff(&mut idle);
            }
            Err(TryRecvError::Removed) => break,
            Err(error) => panic!("consumer receive failed: {error}"),
        }
    }

    let result = env::var(ENV_RESULT).expect("child result path");
    fs::write(result, format!("{seen} {checksum}\n")).expect("write child result");
}

#[test]
fn recover_is_idempotent_for_a_missing_name_and_rejects_invalid_names() {
    // Arrange
    let name = unique_name("recover-missing");

    // Act
    let first = Channel::recover(&name);
    let second = Channel::recover(&name);
    let empty_name = Channel::recover("");
    let bad_name = Channel::recover("bad/name");

    // Assert
    assert!(first.is_ok());
    assert!(second.is_ok());
    assert_eq!(empty_name, Err(RemoveError::InvalidName));
    assert_eq!(bad_name, Err(RemoveError::InvalidName));
}
