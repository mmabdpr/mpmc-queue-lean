// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0
//
// 02 - Worker pool.
//
// Two producer threads and three consumer threads share one bounded `Queue`.
// Producers stamp every job with their own rank and a monotonically increasing
// sequence number, so a job ID is globally unique and identifies both the
// producer and the position within that producer's stream.  Consumers mark
// each delivered ID in a shared bitmap; a second delivery is detected by the
// bitmap rather than by a counter.  Shutdown is a clean join: producers have a
// fixed amount of work, consumers stop once every job has been popped, and
// every join handle is checked.
//
// Usage: run the binary with no arguments
// (`bazel run //examples/rust:02_worker_pool`).

use std::error::Error;
use std::sync::atomic::{AtomicU8, AtomicUsize, Ordering};
use std::sync::{Arc, Barrier};
use std::thread;
use std::time::{Duration, Instant};

const PRODUCERS: usize = 2;
const CONSUMERS: usize = 3;
const JOBS_PER_PRODUCER: usize = 5_000;
const TOTAL: usize = PRODUCERS * JOBS_PER_PRODUCER;
const CAPACITY: usize = 256;

fn backoff(spins: &mut u32) {
    if *spins % 64 == 0 {
        thread::yield_now();
    } else {
        std::hint::spin_loop();
    }
    *spins = spins.wrapping_add(1);
}

fn encode(producer: usize, sequence: usize) -> u64 {
    ((producer as u64) << 32) | sequence as u64
}

fn main() -> Result<(), Box<dyn Error>> {
    let queue = Arc::new(mpmc_lean::Queue::new(CAPACITY)?);
    // One state per job: 0 = not seen, 1 = delivered exactly once.
    let seen: Arc<Vec<AtomicU8>> = Arc::new((0..TOTAL).map(|_| AtomicU8::new(0)).collect());
    let consumed = Arc::new(AtomicUsize::new(0));
    let start = Arc::new(Barrier::new(PRODUCERS + CONSUMERS));
    let deadline = Instant::now() + Duration::from_secs(30);

    let mut handles = Vec::with_capacity(PRODUCERS + CONSUMERS);

    for producer in 0..PRODUCERS {
        let queue = Arc::clone(&queue);
        let start = Arc::clone(&start);
        handles.push(thread::spawn(move || {
            start.wait();
            let mut spins = 0;
            for sequence in 0..JOBS_PER_PRODUCER {
                let job = encode(producer, sequence);
                loop {
                    match queue.push(job) {
                        Ok(()) => break,
                        Err(_) => {
                            assert!(
                                Instant::now() < deadline,
                                "producer {producer} timed out waiting for queue space"
                            );
                            backoff(&mut spins);
                        }
                    }
                }
            }
            JOBS_PER_PRODUCER
        }));
    }

    for consumer in 0..CONSUMERS {
        let queue = Arc::clone(&queue);
        let seen = Arc::clone(&seen);
        let consumed = Arc::clone(&consumed);
        let start = Arc::clone(&start);
        handles.push(thread::spawn(move || {
            start.wait();
            let mut spins = 0;
            loop {
                match queue.pop() {
                    Some(job) => {
                        let producer = (job >> 32) as usize;
                        let sequence = (job & 0xffff_ffff) as usize;
                        assert!(producer < PRODUCERS, "bad producer in {job:#x}");
                        assert!(sequence < JOBS_PER_PRODUCER, "bad sequence in {job:#x}");

                        let slot = producer * JOBS_PER_PRODUCER + sequence;
                        let previous = seen[slot].fetch_add(1, Ordering::SeqCst);
                        assert_eq!(previous, 0, "job {job:#x} was delivered twice");

                        consumed.fetch_add(1, Ordering::SeqCst);
                    }
                    None => {
                        if consumed.load(Ordering::SeqCst) == TOTAL {
                            return consumer;
                        }
                        assert!(
                            Instant::now() < deadline,
                            "consumer {consumer} timed out waiting for work"
                        );
                        backoff(&mut spins);
                    }
                }
            }
        }));
    }

    let mut produced = 0;
    let mut consumers_finished = 0;
    for (index, handle) in handles.into_iter().enumerate() {
        let result = handle
            .join()
            .map_err(|_| format!("worker thread {index} panicked"))?;
        if index < PRODUCERS {
            produced += result;
        } else {
            consumers_finished += 1;
        }
    }

    assert_eq!(produced, TOTAL, "producers did not publish every job");
    assert_eq!(consumers_finished, CONSUMERS);
    assert_eq!(consumed.load(Ordering::SeqCst), TOTAL);
    for (slot, state) in seen.iter().enumerate() {
        assert_eq!(state.load(Ordering::SeqCst), 1, "job {slot} was lost");
    }
    assert_eq!(queue.pop(), None, "queue must be empty after the join");

    println!(
        "02_worker_pool: {PRODUCERS} producers and {CONSUMERS} consumers delivered \
         {TOTAL} unique jobs exactly once; all workers joined cleanly"
    );
    Ok(())
}
