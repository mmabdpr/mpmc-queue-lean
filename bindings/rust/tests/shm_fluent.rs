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
use std::time::{Duration, Instant};

use mpmc_lean::shm::{Channel, Config, Disposition, DrainStatus, Peers, TryRecvError};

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

#[test]
fn disposition_ack_and_stop() {
    let name = name("disposition-stop");
    cleanup(&name);
    let channel = Channel::connect(&name, config(8, 16)).expect("connect");
    channel.try_send(b"a").expect("send");
    channel.try_send(b"b").expect("send");
    channel.try_send(b"c").expect("send");

    let mut seen = Vec::new();
    let outcome = channel
        .consume()
        .take(10)
        .try_for_each_disposition(|bytes: &[u8]| {
            seen.push(bytes.to_vec());
            if bytes == b"b" {
                Disposition::AckAndStop
            } else {
                Disposition::Ack
            }
        })
        .expect("disposition stop");
    assert_eq!(outcome.status, DrainStatus::Stopped);
    assert_eq!(outcome.stop, Some(()));
    assert_eq!(outcome.attempts, 2);
    assert_eq!(outcome.receives, 2);
    assert_eq!(outcome.matches, 2);
    assert_eq!(outcome.releases, 2);
    assert_eq!(outcome.requeues, 0);
    assert!(!outcome.take_satisfied);
    assert_eq!(seen, vec![b"a".to_vec(), b"b".to_vec()]);

    // The stop happened before "c" was received.
    let remaining = channel
        .try_recv()
        .expect("receive remaining")
        .expect("c is still queued");
    assert_eq!(&*remaining, b"c");
    drop(remaining);
    assert_eq!(channel.recycle_failures(), 0);
    cleanup(&name);
}

#[test]
fn disposition_requeue_preserves_order_and_satisfies_take() {
    let name = name("disposition-requeue");
    cleanup(&name);
    let channel = Channel::connect(&name, config(8, 16)).expect("connect");
    channel.try_send(b"a").expect("send a");
    channel.try_send(b"b").expect("send b");

    let mut seen = Vec::new();
    let outcome = channel
        .consume()
        .take(1)
        .try_for_each_disposition(|bytes: &[u8]| {
            seen.push(bytes.to_vec());
            Disposition::Requeue
        })
        .expect("requeue");
    assert_eq!(outcome.status, DrainStatus::Requeued);
    assert_eq!(outcome.attempts, 1);
    assert_eq!(outcome.receives, 1);
    assert_eq!(outcome.matches, 1);
    assert_eq!(outcome.releases, 0);
    assert_eq!(outcome.requeues, 1);
    assert_eq!(outcome.stop, None);
    assert!(outcome.take_satisfied);
    assert_eq!(seen, vec![b"a".to_vec()]);
    assert!(DrainStatus::Requeued.is_ok());

    // "a" is now a new tail event behind "b".
    let mut order = Vec::new();
    let drained = channel
        .consume()
        .take(2)
        .try_for_each_disposition(|bytes: &[u8]| {
            order.push(bytes.to_vec());
            Disposition::Ack
        })
        .expect("drain after requeue");
    assert_eq!(drained.status, DrainStatus::Completed);
    assert_eq!(drained.receives, 2);
    assert_eq!(drained.matches, 2);
    assert_eq!(drained.releases, 2);
    assert_eq!(drained.requeues, 0);
    assert_eq!(order, vec![b"b".to_vec(), b"a".to_vec()]);

    // An empty payload is preserved across a requeue.
    channel.try_send(b"").expect("send empty");
    let empty = channel
        .consume()
        .take(1)
        .try_for_each_disposition(|bytes: &[u8]| {
            assert!(bytes.is_empty());
            Disposition::Requeue
        })
        .expect("requeue empty");
    assert_eq!(empty.status, DrainStatus::Requeued);
    assert_eq!(empty.requeues, 1);
    let empty_again = channel
        .consume()
        .take(1)
        .try_for_each_disposition(|bytes: &[u8]| {
            assert!(bytes.is_empty());
            Disposition::Ack
        })
        .expect("ack empty");
    assert_eq!(empty_again.status, DrainStatus::Completed);
    assert_eq!(empty_again.receives, 1);
    assert_eq!(empty_again.releases, 1);
    assert_eq!(channel.recycle_failures(), 0);
    cleanup(&name);
}

#[test]
fn disposition_filters_and_budget_counts_receives() {
    let name = name("disposition-filter");
    cleanup(&name);
    let channel = Channel::connect(&name, config(4, 16)).expect("connect");
    channel.try_send(b"skip").expect("send skip");
    channel.try_send(b"keep").expect("send keep");

    let mut seen = Vec::new();
    let outcome = channel
        .consume()
        .keep_if(|bytes: &[u8]| bytes == b"keep")
        .take(1)
        .try_for_each_disposition(|bytes: &[u8]| {
            seen.push(bytes.to_vec());
            Disposition::Ack
        })
        .expect("filtered disposition");
    assert_eq!(outcome.status, DrainStatus::Completed);
    assert_eq!(outcome.attempts, 2);
    assert_eq!(outcome.receives, 2);
    assert_eq!(outcome.matches, 1);
    assert_eq!(outcome.releases, 2);
    assert_eq!(outcome.requeues, 0);
    assert_eq!(seen, vec![b"keep".to_vec()]);

    let budget = channel
        .consume()
        .attempt_budget(0)
        .try_for_each_disposition(|_: &[u8]| Disposition::Ack)
        .expect("empty budget");
    assert_eq!(budget.status, DrainStatus::AttemptBudget);
    assert_eq!(budget.attempts, 0);
    assert_eq!(budget.receives, 0);

    // Disposition terminals share the same deadline plan.
    let timed = channel
        .consume()
        .timeout(Duration::ZERO)
        .try_for_each_disposition(|_: &[u8]| Disposition::Ack)
        .expect("disposition deadline");
    assert_eq!(timed.status, DrainStatus::TimedOut);
    assert_eq!(timed.attempts, 0);
    cleanup(&name);
}

#[test]
fn disposition_action_panic_releases_the_slot() {
    let name = name("disposition-panic");
    cleanup(&name);
    let channel = Channel::connect(&name, config(2, 16)).expect("connect");
    channel.try_send(b"panic").expect("send");

    let panic = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        let _ = channel
            .consume()
            .take(1)
            .try_for_each_disposition(|_: &[u8]| -> Disposition { panic!("action panic") });
    }));
    assert!(panic.is_err());
    assert_eq!(channel.recycle_failures(), 0);

    // Both slots are usable: the panic released the held message and did not
    // requeue it.
    channel.try_send(b"first").expect("first slot");
    channel.try_send(b"second").expect("second slot");
    let first = channel.try_recv().expect("recv").expect("first");
    assert_eq!(&*first, b"first");
    drop(first);
    let second = channel.try_recv().expect("recv").expect("second");
    assert_eq!(&*second, b"second");
    drop(second);
    cleanup(&name);
}

#[test]
fn disposition_requeue_is_allowed_after_retirement() {
    let name = name("disposition-retired");
    cleanup(&name);
    let channel = Channel::connect(&name, config(4, 16)).expect("connect");
    channel.try_send(b"late").expect("send");
    Channel::remove(&name).expect("retire");

    let outcome = channel
        .consume()
        .take(1)
        .try_for_each_disposition(|bytes: &[u8]| {
            assert_eq!(bytes, b"late");
            Disposition::Requeue
        })
        .expect("requeue after retirement");
    assert_eq!(outcome.status, DrainStatus::Requeued);
    assert_eq!(outcome.receives, 1);
    assert_eq!(outcome.requeues, 1);

    // The requeued event is still drainable by an issued handle.
    let again = channel
        .try_recv()
        .expect("receive requeued")
        .expect("requeued message is available");
    assert_eq!(&*again, b"late");
    drop(again);
    assert!(matches!(channel.try_recv(), Err(TryRecvError::Removed)));
    assert_eq!(channel.recycle_failures(), 0);
    cleanup(&name);
}

#[test]
fn deadlines_precede_attempts_and_respect_precedence() {
    let name = name("deadline");
    cleanup(&name);
    let channel = Channel::connect(&name, config(4, 16)).expect("connect");
    channel.try_send(b"pending").expect("send");

    // timeout(0) checks the deadline before the first receive.
    let timed = channel
        .consume()
        .timeout(Duration::ZERO)
        .take(1)
        .try_for_each(|_: &[u8]| ControlFlow::<()>::Continue(()))
        .expect("timed out");
    assert_eq!(timed.status, DrainStatus::TimedOut);
    assert_eq!(timed.attempts, 0);
    assert_eq!(timed.receives, 0);
    assert!(DrainStatus::TimedOut.is_ok());

    // take(0) is satisfied before the deadline.
    let take_zero = channel
        .consume()
        .take(0)
        .timeout(Duration::ZERO)
        .try_for_each(|_: &[u8]| ControlFlow::<()>::Continue(()))
        .expect("take zero");
    assert_eq!(take_zero.status, DrainStatus::Completed);
    assert!(take_zero.take_satisfied);
    assert_eq!(take_zero.attempts, 0);

    // The deadline precedes the attempt budget.
    let precedence = channel
        .consume()
        .attempt_budget(0)
        .timeout(Duration::ZERO)
        .try_for_each(|_: &[u8]| ControlFlow::<()>::Continue(()))
        .expect("deadline before budget");
    assert_eq!(precedence.status, DrainStatus::TimedOut);
    assert_eq!(precedence.attempts, 0);

    // A stop flag precedes the deadline.
    let stop = AtomicBool::new(true);
    let stopped = channel
        .consume()
        .stop_flag(&stop)
        .timeout(Duration::ZERO)
        .try_for_each(|_: &[u8]| ControlFlow::<()>::Continue(()))
        .expect("stop before deadline");
    assert_eq!(stopped.status, DrainStatus::Stopped);

    // The pending message was not consumed by any of the timed-out runs.
    let pending = channel
        .try_recv()
        .expect("receive pending")
        .expect("pending message");
    assert_eq!(&*pending, b"pending");
    pending.release().expect("release pending");

    // Work inside the deadline completes normally.
    channel.try_send(b"work").expect("send work");
    let mut seen = false;
    let completed = channel
        .consume()
        .take(1)
        .timeout(Duration::from_secs(1))
        .try_for_each(|bytes: &[u8]| {
            seen = bytes == b"work";
            ControlFlow::<()>::Continue(())
        })
        .expect("work before deadline");
    assert_eq!(completed.status, DrainStatus::Completed);
    assert_eq!(completed.receives, 1);
    assert!(seen);

    // A deadline that expires while the action runs does not preempt it; the
    // message is released and the next attempt boundary reports the timeout.
    channel.try_send(b"slow").expect("send slow");
    let slow_started = Instant::now();
    let late = channel
        .consume()
        .take(2)
        .timeout(Duration::from_millis(10))
        .try_for_each(|bytes: &[u8]| {
            thread::sleep(Duration::from_millis(25));
            assert_eq!(bytes, b"slow");
            ControlFlow::<()>::Continue(())
        })
        .expect("in-flight action");
    assert_eq!(late.status, DrainStatus::TimedOut);
    assert_eq!(late.receives, 1);
    assert_eq!(late.releases, 1);
    assert!(
        slow_started.elapsed() >= Duration::from_millis(20),
        "the action was preempted by the deadline"
    );

    // A non-blocking empty observation is Empty, not TimedOut, while the
    // deadline is still in the future.
    let empty = channel
        .consume()
        .timeout(Duration::from_secs(1))
        .try_for_each(|_: &[u8]| ControlFlow::<()>::Continue(()))
        .expect("empty before deadline");
    assert_eq!(empty.status, DrainStatus::Empty);
    cleanup(&name);
}

#[test]
fn blocking_deadline_expires_on_an_empty_queue() {
    let name = name("deadline-blocking");
    cleanup(&name);
    let channel = Channel::connect(&name, config(2, 16)).expect("connect");

    let started = Instant::now();
    let outcome = channel
        .consume()
        .timeout(Duration::from_millis(40))
        .for_each(|_: &[u8]| ControlFlow::<()>::Continue(()))
        .expect("blocking timeout");
    assert_eq!(outcome.status, DrainStatus::TimedOut);
    assert!(outcome.attempts >= 1);
    assert!(
        started.elapsed() >= Duration::from_millis(20),
        "a blocking deadline returned too early"
    );
    assert!(
        started.elapsed() < Duration::from_secs(5),
        "a blocking deadline did not cap its sleep"
    );

    // The relative timeout is computed when `timeout` is called, not when the
    // terminal starts.
    let recipe = channel.consume().timeout(Duration::from_millis(10));
    thread::sleep(Duration::from_millis(25));
    let expired = recipe
        .for_each(|_: &[u8]| ControlFlow::<()>::Continue(()))
        .expect("expired recipe");
    assert_eq!(expired.status, DrainStatus::TimedOut);
    assert_eq!(expired.attempts, 0);

    // An absolute deadline in the past behaves the same way.
    let absolute = channel
        .consume()
        .deadline(Instant::now())
        .try_for_each(|_: &[u8]| ControlFlow::<()>::Continue(()))
        .expect("absolute deadline");
    assert_eq!(absolute.status, DrainStatus::TimedOut);
    assert_eq!(absolute.attempts, 0);
    cleanup(&name);
}
