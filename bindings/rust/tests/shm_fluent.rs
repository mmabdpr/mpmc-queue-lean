// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0
//! Fluent consumer tests.
// The contents of this file are subject to the Common Public Attribution
// License Version 1.0 (the "License"); you may not use this file except in
// compliance with the License. You may obtain a copy of the License at
// https://opensource.org/license/cpal-1-0.
// The Original Code is mpmc-lean. The Initial Developer is Mohammad Mahdi
// Abdollahpour. See LICENSE and NOTICE.

use std::ops::ControlFlow;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use std::thread;
use std::time::Duration;

use mpmc_lean::shm::{Channel, Config, DrainStatus, Peers};

fn name(tag: &str) -> String {
    format!("shm-fluent-{}-{}", std::process::id(), tag)
}

fn config(slots: u64, slot_size: u64) -> Config {
    Config::new(slots, slot_size)
        .expect("valid config")
        .trust_peers(Peers::SameUid)
}

fn cleanup(name: &str) {
    let _ = Channel::remove(name);
}

#[test]
fn filters_take_and_empty_payloads() {
    let name = name("filters");
    cleanup(&name);
    let channel = Channel::connect(&name, config(8, 64)).expect("connect");
    channel.try_send(b"a").expect("send");
    channel.try_send(b"").expect("send empty");
    channel.try_send(b"abc").expect("send");
    channel.try_send(b"abcd").expect("send");

    let mut seen = Vec::new();
    let outcome = channel
        .consume()
        .keep_if(|bytes| !bytes.is_empty())
        .keep_if(|bytes: &[u8]| bytes.len() >= 3)
        .take(1)
        .try_for_each(|bytes: &[u8]| {
            seen.push(bytes.to_vec());
            ControlFlow::<()>::Continue(())
        })
        .expect("drain");
    assert_eq!(outcome.status, DrainStatus::Completed);
    assert!(outcome.take_satisfied);
    assert_eq!(outcome.receives, 3);
    assert_eq!(outcome.matches, 1);
    assert_eq!(outcome.releases, 3);
    assert_eq!(seen, vec![b"abc".to_vec()]);

    channel.try_send(b"").expect("send empty");
    let mut empty_seen = false;
    let empty = channel
        .consume()
        .keep_if(|bytes: &[u8]| bytes.is_empty())
        .take(1)
        .try_for_each(|bytes: &[u8]| {
            empty_seen = bytes.is_empty();
            ControlFlow::<()>::Continue(())
        })
        .expect("drain empty");
    assert_eq!(empty.status, DrainStatus::Completed);
    assert!(empty_seen);
    cleanup(&name);
}

#[test]
fn take_zero_and_budget_zero_receive_nothing() {
    let name = name("zero");
    cleanup(&name);
    let channel = Channel::connect(&name, config(4, 16)).expect("connect");
    channel.try_send(b"x").expect("send");

    let mut called = false;
    let take_zero = channel
        .consume()
        .take(0)
        .try_for_each(|_: &[u8]| {
            called = true;
            ControlFlow::<()>::Continue(())
        })
        .expect("take zero");
    assert_eq!(take_zero.status, DrainStatus::Completed);
    assert_eq!(take_zero.attempts, 0);
    assert!(!called);

    let budget_zero = channel
        .consume()
        .attempt_budget(0)
        .try_for_each(|_: &[u8]| ControlFlow::<()>::Continue(()))
        .expect("budget zero");
    assert_eq!(budget_zero.status, DrainStatus::AttemptBudget);
    assert_eq!(budget_zero.attempts, 0);

    let remaining = channel
        .consume()
        .take(1)
        .try_for_each(|_: &[u8]| ControlFlow::<()>::Continue(()))
        .expect("remaining");
    assert_eq!(remaining.status, DrainStatus::Completed);
    cleanup(&name);
}

#[test]
fn rejected_messages_are_released() {
    let name = name("release");
    cleanup(&name);
    let channel = Channel::connect(&name, config(2, 16)).expect("connect");
    channel.try_send(b"drop").expect("send");
    channel.try_send(b"keep").expect("send");

    assert_eq!(channel.recycle_failures(), 0);
    let outcome = channel
        .consume()
        .keep_if(|bytes: &[u8]| bytes == b"keep")
        .take(1)
        .try_for_each(|_: &[u8]| ControlFlow::<()>::Continue(()))
        .expect("drain");
    assert_eq!(outcome.status, DrainStatus::Completed);
    assert_eq!(outcome.releases, 2);
    assert_eq!(channel.recycle_failures(), 0);

    channel.try_send(b"one").expect("slot released");
    channel.try_send(b"two").expect("slot released");
    cleanup(&name);
}

#[test]
fn callback_panics_release_the_slot() {
    let name = name("panic");
    cleanup(&name);
    let channel = Channel::connect(&name, config(2, 16)).expect("connect");
    channel.try_send(b"filter").expect("send");

    let filter_panic = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        let _ = channel
            .consume()
            .keep_if(|_: &[u8]| panic!("filter panic"))
            .take(1)
            .try_for_each(|_: &[u8]| ControlFlow::<()>::Continue(()));
    }));
    assert!(filter_panic.is_err());
    assert_eq!(channel.recycle_failures(), 0);

    channel.try_send(b"action").expect("send");
    let action_panic = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        let _ = channel
            .consume()
            .take(1)
            .try_for_each(|_: &[u8]| -> ControlFlow<()> { panic!("action panic") });
    }));
    assert!(action_panic.is_err());
    assert_eq!(channel.recycle_failures(), 0);

    channel.try_send(b"after").expect("send");
    let outcome = channel
        .consume()
        .take(1)
        .try_for_each(|_: &[u8]| ControlFlow::<()>::Continue(()))
        .expect("after panic");
    assert_eq!(outcome.status, DrainStatus::Completed);
    assert_eq!(channel.recycle_failures(), 0);
    cleanup(&name);
}

#[test]
fn stop_flag_and_action_stop() {
    let name = name("stop");
    cleanup(&name);
    let channel = Channel::connect(&name, config(4, 16)).expect("connect");
    channel.try_send(b"a").expect("send");
    channel.try_send(b"b").expect("send");

    let stop = AtomicBool::new(false);
    let outcome = channel
        .consume()
        .stop_flag(&stop)
        .take(10)
        .try_for_each(|_: &[u8]| {
            stop.store(true, Ordering::Relaxed);
            ControlFlow::<()>::Continue(())
        })
        .expect("stop flag");
    assert_eq!(outcome.status, DrainStatus::Stopped);
    assert_eq!(outcome.matches, 1);

    let mut breaker = |bytes: &[u8]| ControlFlow::Break(bytes.len());
    let outcome = channel
        .consume()
        .take(10)
        .try_for_each(&mut breaker)
        .expect("action stop");
    assert_eq!(outcome.status, DrainStatus::Stopped);
    assert_eq!(outcome.stop, Some(1));
    assert!(!outcome.take_satisfied);
    cleanup(&name);
}

#[test]
fn removed_is_an_observation() {
    let name = name("removed");
    cleanup(&name);
    let channel = Channel::connect(&name, config(4, 16)).expect("connect");
    channel.try_send(b"kept").expect("send");
    Channel::remove(&name).expect("remove");

    let mut seen = Vec::new();
    let outcome = channel
        .consume()
        .try_for_each(|bytes: &[u8]| {
            seen.push(bytes.to_vec());
            ControlFlow::<()>::Continue(())
        })
        .expect("drain removed");
    assert_eq!(outcome.status, DrainStatus::Removed);
    assert_eq!(seen, vec![b"kept".to_vec()]);
    assert!(DrainStatus::Removed.is_ok());
    cleanup(&name);
}

#[test]
fn blocking_terminal_wakes_on_stop() {
    let name = name("blocking");
    cleanup(&name);
    let channel = Channel::connect(&name, config(2, 16)).expect("connect");
    let stop = Arc::new(AtomicBool::new(false));
    let signal = Arc::clone(&stop);
    let stopper = thread::spawn(move || {
        thread::sleep(Duration::from_millis(20));
        signal.store(true, Ordering::Relaxed);
    });

    let outcome = channel
        .consume()
        .stop_flag(stop.as_ref())
        .take(10)
        .for_each(|_: &[u8]| ControlFlow::<()>::Continue(()))
        .expect("blocking stop");
    stopper.join().expect("join");
    assert_eq!(outcome.status, DrainStatus::Stopped);
    assert_eq!(outcome.receives, 0);
    cleanup(&name);
}
