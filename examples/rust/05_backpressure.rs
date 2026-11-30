// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0
//
// 05 - Backpressure.
//
// A bounded channel is filled until it has no free slot.  The next send is
// rejected with `NoBuffer` immediately (no blocking, no allocation, no
// background drain), the queued values are drained in FIFO order, and the
// channel is retired.  After retirement the handle reports `Removed` for new
// sends and for a receive that finds no queued message, and a fresh connect
// to the same name observes an empty channel.
//
// Usage: run the binary with no arguments
// (`bazel run //examples/rust:05_backpressure`).

use std::error::Error;
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

use mpmc_lean::shm::{Channel, Config, Peers, TryRecvError, TrySendError};

const CAPACITY: u64 = 4;
const SLOT_SIZE: u64 = 8;

fn main() -> Result<(), Box<dyn Error>> {
    let nanos = SystemTime::now().duration_since(UNIX_EPOCH)?.as_nanos();
    let name = format!("mpmc-example-backpressure-{}-{nanos}", std::process::id());

    let config = Config::new(CAPACITY, SLOT_SIZE)?.trust_peers(Peers::SameUid);
    let channel = Channel::connect(&name, config)?;

    // Fill every slot with a little-endian sequence number.
    for value in 0..CAPACITY {
        channel.try_send(&value.to_le_bytes())?;
    }

    // The channel has no free slot: the send is rejected, not queued.
    let started = Instant::now();
    let rejected = channel.try_send(&CAPACITY.to_le_bytes());
    let elapsed = started.elapsed();
    assert_eq!(rejected, Err(TrySendError::NoBuffer));
    assert!(
        elapsed < Duration::from_secs(1),
        "NoBuffer took {elapsed:?}; try_send must be non-blocking"
    );

    // Drain in publication order and check that every slot is reusable.
    let mut freed = 0;
    for expected in 0..CAPACITY {
        let message = channel
            .try_recv()?
            .ok_or("queued value should have been available")?;
        assert_eq!(&*message, &expected.to_le_bytes(), "value {expected}");
        drop(message);
        freed += 1;
    }
    assert_eq!(freed, CAPACITY);
    assert!(channel.try_recv()?.is_none(), "the queue should be empty");

    // Retiring the name is visible through the existing handle...
    Channel::remove(&name)?;
    assert_eq!(
        channel.try_send(b"late"),
        Err(TrySendError::Removed),
        "a retired channel must reject new sends"
    );
    assert!(matches!(channel.try_recv(), Err(TryRecvError::Removed)));

    // ...and the last close unlinks it.  Removal is idempotent.
    drop(channel);
    Channel::remove(&name)?;

    // A fresh connect sees an empty channel with no leftovers.
    let fresh = Channel::connect(
        &name,
        Config::new(CAPACITY, SLOT_SIZE)?.trust_peers(Peers::SameUid),
    )?;
    assert_eq!(fresh.capacity(), CAPACITY);
    assert!(fresh.try_recv()?.is_none(), "a fresh channel must be empty");
    drop(fresh);
    Channel::remove(&name)?;

    println!(
        "05_backpressure: {CAPACITY} slots filled, the extra send was rejected \
         with NoBuffer in {elapsed:?}, drained in order, and the channel was removed"
    );
    Ok(())
}
