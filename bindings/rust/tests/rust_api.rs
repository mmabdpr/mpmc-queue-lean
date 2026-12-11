// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0
// The contents of this file are subject to the Common Public Attribution
// License Version 1.0 (the "License"); you may not use this file except in
// compliance with the License. You may obtain a copy of the License at
// https://opensource.org/license/cpal-1-0.
// The Original Code is mpmc-lean. The Initial Developer is Mohammad Mahdi
// Abdollahpour. See LICENSE and NOTICE.

//! Integration tests for the safe Rust queue API.
//!
//! Tests follow Arrange-Act-Assert. Stress loops and differential properties
//! document their deliberate exception inline: the setup is separated from the
//! exercised loop, and the aggregate outcome assertions follow it.

use std::collections::VecDeque;
use std::sync::atomic::{AtomicU8, AtomicUsize, Ordering};
use std::sync::{Arc, Barrier};
use std::thread;
use std::time::{Duration, Instant};

use mpmc_lean::{CreateError, PushError, Queue, MAX_CAPACITY, MIN_CAPACITY};

fn backoff(spins: &mut u32) {
    if *spins % 64 == 0 {
        std::thread::yield_now();
    } else {
        std::hint::spin_loop();
    }
    *spins = spins.wrapping_add(1);
}

#[test]
fn queue_reports_capacity_and_fifo() {
    // Arrange
    let queue = Queue::new(4).expect("create queue");
    for value in 0..4 {
        queue.push(value).expect("space");
    }

    // Act
    let capacity = queue.capacity();
    let overflow = queue.push(4);
    let mut popped = Vec::new();
    for _ in 0..4 {
        popped.push(queue.pop());
    }
    let empty = queue.pop();

    // Assert
    assert_eq!(capacity, 4);
    assert_eq!(overflow, Err(PushError::Full));
    assert_eq!(popped, [Some(0), Some(1), Some(2), Some(3)]);
    assert_eq!(empty, None);
}

#[test]
fn queue_round_trips_edge_values() {
    // Arrange
    let queue = Queue::new(2).expect("create queue");
    queue.push(0).expect("space");
    queue.push(u64::MAX).expect("space");

    // Act
    let first = queue.pop();
    let second = queue.pop();
    let empty = queue.pop();

    // Assert
    assert_eq!(first, Some(0));
    assert_eq!(second, Some(u64::MAX));
    assert_eq!(empty, None);
}

#[test]
fn dropping_queue_with_queued_values_is_safe() {
    // Arrange
    let queue = Queue::new(4).expect("create queue");
    for value in 0..4 {
        queue.push(value).expect("space");
    }

    // Act
    drop(queue);

    // Assert
    // Dropping is the exercised operation; a panic here fails the test. There
    // is no observable value to assert afterwards.
}

#[test]
fn randomized_sequential_matches_vecdeque() {
    // Arrange
    let queue = Queue::new(4).expect("create queue");
    let mut reference = VecDeque::new();
    for value in [11, 22, 33, 44] {
        reference.push_back(value);
        queue.push(value).expect("space");
    }

    // Act
    let overflow = queue.push(55);
    let mut drained = Vec::new();
    while let Some(expected) = reference.pop_front() {
        drained.push((queue.pop(), expected));
    }
    let empty = queue.pop();

    // Assert
    assert_eq!(overflow, Err(PushError::Full));
    assert_eq!(drained.len(), 4);
    assert_eq!(
        drained,
        [
            (Some(11), 11),
            (Some(22), 22),
            (Some(33), 33),
            (Some(44), 44)
        ]
    );
    assert_eq!(empty, None);

    // Arrange-Act-Assert exception: the randomized phase below is a
    // differential property loop. Each operation asserts its own invariant as
    // it runs, and the aggregate assertions follow the loop.
    let mut max_depth = 0;
    let mut full_events = 0;
    let mut empty_events = 0;
    let mut state = 0x9e37_79b9_7f4a_7c15_u64;
    for _ in 0..50_000 {
        state = state
            .wrapping_mul(6_364_136_223_846_793_005)
            .wrapping_add(1_442_695_040_888_963_407);
        if state >> 63 == 0 {
            if reference.len() == 4 {
                assert_eq!(queue.push(state), Err(PushError::Full));
                full_events += 1;
            } else {
                assert_eq!(queue.push(state), Ok(()));
                reference.push_back(state);
                max_depth = max_depth.max(reference.len());
            }
        } else if let Some(expected) = reference.pop_front() {
            assert_eq!(queue.pop(), Some(expected));
        } else {
            assert_eq!(queue.pop(), None);
            empty_events += 1;
        }
    }

    while let Some(expected) = reference.pop_front() {
        assert_eq!(queue.pop(), Some(expected));
    }
    assert_eq!(queue.pop(), None);
    assert!(full_events > 0);
    assert!(empty_events > 0);
    assert_eq!(max_depth, 4);
}

#[test]
fn invalid_capacities_are_rejected() {
    // Arrange
    let capacities = [0, 1, 3, MAX_CAPACITY + 1, usize::MAX];

    // Act
    let rejected = capacities
        .iter()
        .map(|&capacity| Queue::new(capacity).map(|_| ()))
        .collect::<Vec<_>>();

    // Assert
    assert_eq!(
        rejected,
        vec![
            Err(CreateError::InvalidCapacity(0)),
            Err(CreateError::InvalidCapacity(1)),
            Err(CreateError::InvalidCapacity(3)),
            Err(CreateError::InvalidCapacity(MAX_CAPACITY + 1)),
            Err(CreateError::InvalidCapacity(usize::MAX)),
        ]
    );
    assert_eq!(MIN_CAPACITY, 2);
}

fn assert_send_sync<T: Send + Sync>() {}

#[test]
fn queue_is_send_and_sync() {
    // Arrange: there is no runtime state to prepare.
    // Act: the compile-time trait bound is the operation under test.
    // Assert: if the bound did not hold, this would not compile. This is a
    // deliberate compile-time check rather than a runtime assertion.
    assert_send_sync::<Queue>();
}

#[test]
fn concurrent_exactly_once_delivery() {
    // Arrange
    const PRODUCERS: usize = 4;
    const CONSUMERS: usize = 4;
    const PER_PRODUCER: usize = 10_000;
    const TOTAL: usize = PRODUCERS * PER_PRODUCER;

    let queue = Arc::new(Queue::new(2).expect("create queue"));
    let seen = Arc::new(
        (0..TOTAL)
            .map(|_| AtomicU8::new(0))
            .collect::<Vec<AtomicU8>>(),
    );
    let consumed = Arc::new(AtomicUsize::new(0));
    let start = Arc::new(Barrier::new(PRODUCERS + CONSUMERS));
    let deadline = Instant::now() + Duration::from_secs(20);

    let mut handles = Vec::with_capacity(PRODUCERS + CONSUMERS);

    // Arrange-Act-Assert exception: this is a concurrency stress test. The
    // worker closures are the exercised operation and assert protocol
    // invariants (deadlines, uniqueness) while the loop runs; the aggregate
    // outcome assertions follow the joins.
    for producer in 0..PRODUCERS {
        let queue = Arc::clone(&queue);
        let start = Arc::clone(&start);
        handles.push(thread::spawn(move || {
            start.wait();
            for index in 0..PER_PRODUCER {
                let value = ((producer as u64) << 32) | index as u64;
                let mut spins = 0;
                loop {
                    if queue.push(value).is_ok() {
                        break;
                    }
                    assert!(
                        Instant::now() < deadline,
                        "producer {producer} timed out waiting for space"
                    );
                    backoff(&mut spins);
                }
            }
        }));
    }

    for _ in 0..CONSUMERS {
        let queue = Arc::clone(&queue);
        let seen = Arc::clone(&seen);
        let consumed = Arc::clone(&consumed);
        let start = Arc::clone(&start);
        handles.push(thread::spawn(move || {
            start.wait();
            let mut last_seen: [Option<u64>; PRODUCERS] = [None; PRODUCERS];
            let mut spins = 0;
            loop {
                let Some(value) = queue.pop() else {
                    if consumed.load(Ordering::SeqCst) == TOTAL {
                        break;
                    }
                    assert!(Instant::now() < deadline, "consumer timed out");
                    backoff(&mut spins);
                    continue;
                };
                let producer = (value >> 32) as usize;
                let index = (value & 0xffff_ffff) as usize;
                assert!(producer < PRODUCERS);
                assert!(index < PER_PRODUCER);
                if let Some(previous) = last_seen[producer] {
                    assert!(
                        index as u64 > previous,
                        "producer {producer} was reordered: {previous} after {index}"
                    );
                }
                last_seen[producer] = Some(index as u64);

                let slot = producer * PER_PRODUCER + index;
                let previous = seen[slot].fetch_add(1, Ordering::SeqCst);
                assert_eq!(previous, 0, "value {value:#x} delivered twice");

                let count = consumed.fetch_add(1, Ordering::SeqCst) + 1;
                if count == TOTAL {
                    break;
                }
            }
        }));
    }

    // Act
    for handle in handles {
        handle.join().expect("worker panicked");
    }

    // Assert
    for (index, count) in seen.iter().enumerate() {
        assert_eq!(count.load(Ordering::SeqCst), 1, "value {index} was lost");
    }
    assert_eq!(consumed.load(Ordering::SeqCst), TOTAL);
    assert_eq!(queue.pop(), None, "queue was not empty after delivery");
}

#[test]
fn single_consumer_preserves_per_producer_order() {
    // Arrange
    const PRODUCERS: usize = 4;
    const PER_PRODUCER: usize = 5_000;
    const TOTAL: usize = PRODUCERS * PER_PRODUCER;

    let queue = Arc::new(Queue::new(2).expect("create queue"));
    let start = Arc::new(Barrier::new(PRODUCERS + 1));
    let deadline = Instant::now() + Duration::from_secs(20);
    let mut handles = Vec::with_capacity(PRODUCERS);

    // Arrange-Act-Assert exception: this is a concurrency stress test. The
    // producer closures are the exercised operation and assert deadline
    // invariants while the loop runs; the outcome assertions follow the join.
    for producer in 0..PRODUCERS {
        let queue = Arc::clone(&queue);
        let start = Arc::clone(&start);
        handles.push(thread::spawn(move || {
            start.wait();
            let mut spins = 0;
            for index in 0..PER_PRODUCER {
                let value = ((producer as u64) << 32) | index as u64;
                loop {
                    if queue.push(value).is_ok() {
                        break;
                    }
                    assert!(Instant::now() < deadline, "producer timed out");
                    backoff(&mut spins);
                }
            }
        }));
    }

    // Act
    start.wait();
    let mut next = [0usize; PRODUCERS];
    let mut spins = 0;
    for _ in 0..TOTAL {
        loop {
            if let Some(value) = queue.pop() {
                let producer = (value >> 32) as usize;
                let index = (value & 0xffff_ffff) as usize;
                assert!(producer < PRODUCERS);
                assert_eq!(index, next[producer], "producer {producer} was reordered");
                next[producer] += 1;
                break;
            }
            assert!(Instant::now() < deadline, "consumer timed out");
            backoff(&mut spins);
        }
    }

    for handle in handles {
        handle.join().expect("producer panicked");
    }

    // Assert
    assert_eq!(next, [PER_PRODUCER; PRODUCERS]);
    assert_eq!(queue.pop(), None);
}

#[test]
fn mixed_push_pop_threads_preserve_values() {
    // Arrange
    const THREADS: usize = 4;
    const PUSHES: usize = 5_000;
    const OPS: usize = 20_000;

    let queue = Arc::new(Queue::new(8).expect("create queue"));
    let seen = Arc::new(
        (0..THREADS * PUSHES)
            .map(|_| AtomicU8::new(0))
            .collect::<Vec<AtomicU8>>(),
    );
    let start = Arc::new(Barrier::new(THREADS));
    let deadline = Instant::now() + Duration::from_secs(20);
    let mut handles = Vec::with_capacity(THREADS);

    // Arrange-Act-Assert exception: this is a mixed concurrency stress test.
    // The worker closures are the exercised operation and assert deadline and
    // duplicate invariants while the loop runs; the aggregate outcome
    // assertions follow the joins and the final drain.
    for thread_id in 0..THREADS {
        let queue = Arc::clone(&queue);
        let seen = Arc::clone(&seen);
        let start = Arc::clone(&start);
        handles.push(thread::spawn(move || {
            start.wait();
            let mut pushed = 0;
            let mut spins = 0;

            for op in 0..OPS {
                if op % 4 == 0 {
                    let slot = thread_id * PUSHES + pushed;
                    let value = ((thread_id as u64) << 32) | pushed as u64;
                    // Mark before publication: a consumer may pop the value
                    // immediately after a successful push returns.
                    seen[slot].store(1, Ordering::SeqCst);
                    loop {
                        if queue.push(value).is_ok() {
                            pushed += 1;
                            break;
                        }
                        if let Some(other) = queue.pop() {
                            mark_consumed(&seen, other, THREADS, PUSHES);
                        }
                        assert!(Instant::now() < deadline, "push timed out");
                        backoff(&mut spins);
                    }
                } else if let Some(value) = queue.pop() {
                    mark_consumed(&seen, value, THREADS, PUSHES);
                } else {
                    assert!(Instant::now() < deadline, "pop timed out");
                    backoff(&mut spins);
                }
            }

            assert_eq!(pushed, PUSHES);
        }));
    }

    // Act
    for handle in handles {
        handle.join().expect("worker panicked");
    }

    while let Some(value) = queue.pop() {
        mark_consumed(&seen, value, THREADS, PUSHES);
    }

    // Assert
    for (slot, state) in seen.iter().enumerate() {
        assert_eq!(state.load(Ordering::SeqCst), 2, "value {slot} was lost");
    }
    assert_eq!(queue.pop(), None);
}

fn mark_consumed(seen: &[AtomicU8], value: u64, threads: usize, pushes: usize) {
    let thread_id = (value >> 32) as usize;
    let index = (value & 0xffff_ffff) as usize;
    assert!(thread_id < threads);
    assert!(index < pushes);
    let slot = thread_id * pushes + index;
    let previous = seen[slot].swap(2, Ordering::SeqCst);
    assert_eq!(previous, 1, "value {value:#x} was duplicated or unseen");
}
