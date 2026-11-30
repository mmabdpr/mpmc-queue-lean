// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0
//
// 01 - Job queue.
//
// The safe `Queue` in its simplest role: a bounded FIFO of `u64` job IDs.
// The queue is created with capacity 1024, filled to capacity, probed for the
// full and empty edges, and drained in the exact push order.
//
// Usage: run the binary with no arguments
// (`bazel run //examples/rust:01_job_queue`).

use std::error::Error;

use mpmc_lean::{PushError, Queue};

const CAPACITY: usize = 1024;

fn main() -> Result<(), Box<dyn Error>> {
    let queue = Queue::new(CAPACITY)?;
    assert_eq!(queue.capacity(), CAPACITY);

    // An empty queue reports an empty pop rather than blocking.
    assert_eq!(queue.pop(), None, "a fresh queue must be empty");

    for job in 0..CAPACITY {
        queue.push(job as u64)?;
    }

    // The next push cannot be accepted while the queue is full.
    assert_eq!(
        queue.push(u64::MAX),
        Err(PushError::Full),
        "a full queue must reject the extra job"
    );

    // Pop one, which frees exactly one slot, then restore the full state.
    assert_eq!(queue.pop(), Some(0));
    queue.push(CAPACITY as u64)?;
    assert_eq!(queue.push(u64::MAX), Err(PushError::Full));

    // Drain in FIFO order: 1..=CAPACITY after the single pop above.
    for expected in 1..=CAPACITY as u64 {
        assert_eq!(queue.pop(), Some(expected), "job {expected} out of order");
    }
    assert_eq!(queue.pop(), None, "the drained queue must be empty");

    println!(
        "01_job_queue: {CAPACITY} jobs accepted and drained in FIFO order; \
         full and empty edges handled"
    );
    Ok(())
}
