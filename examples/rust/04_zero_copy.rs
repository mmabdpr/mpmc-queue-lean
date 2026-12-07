// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0
//
// 04 - Zero-copy frames.
//
// `Channel::send_with` reserves a slot, hands the producer a `&mut [u8]` that
// points straight into the shared mapping, and publishes the prefix the
// closure reports.  `Channel::try_recv` returns a `Message` that dereferences
// to the slot in place, so the consumer reads the frame without a copy and
// releases the slot when the message is dropped.
//
// The frame is a small grayscale image with a 20-byte header (magic, version,
// width, height, flags, sequence, checksum).  The last frame is deliberately
// received again through the copy-out path (`to_vec()`), which costs one copy
// and releases the slot immediately; that is the only copy-out option the safe
// API offers, because there is no `recv_with` callback.
//
// Usage: run the binary with no arguments
// (`bazel run //examples/rust:04_zero_copy`).

use std::error::Error;

use mpmc_lean::shm::{Channel, Config, Peers};

const SLOTS: u64 = 8;
const SLOT_SIZE: u64 = 256;
const VERSION: u16 = 1;
const WIDTH: u16 = 16;
const HEIGHT: u16 = 14;
const HEADER_LEN: usize = 20;
const PAYLOAD_LEN: usize = WIDTH as usize * HEIGHT as usize;
const FRAME_LEN: usize = HEADER_LEN + PAYLOAD_LEN;
const FRAMES: u32 = 4;
const MAGIC: [u8; 4] = *b"FRM1";

fn pixel(sequence: u32, index: usize) -> u8 {
    sequence.to_le_bytes()[0]
        .wrapping_mul(29)
        .wrapping_add(index.to_le_bytes()[0].wrapping_mul(7))
        .wrapping_add((index / WIDTH as usize).to_le_bytes()[0])
}

fn checksum(bytes: &[u8]) -> u32 {
    let mut hash = 0x811c_9dc5_u32;
    for byte in bytes {
        hash ^= u32::from(*byte);
        hash = hash.wrapping_mul(0x0100_0193);
    }
    hash
}

/// Writes a complete frame into the reserved slot and returns its length.
fn write_frame(slot: &mut [u8], sequence: u32) -> usize {
    assert!(slot.len() >= FRAME_LEN, "slot is smaller than one frame");

    for (index, byte) in slot[HEADER_LEN..FRAME_LEN].iter_mut().enumerate() {
        *byte = pixel(sequence, index);
    }
    let payload_checksum = checksum(&slot[HEADER_LEN..FRAME_LEN]);

    slot[0..4].copy_from_slice(&MAGIC);
    slot[4..6].copy_from_slice(&VERSION.to_le_bytes());
    slot[6..8].copy_from_slice(&WIDTH.to_le_bytes());
    slot[8..10].copy_from_slice(&HEIGHT.to_le_bytes());
    slot[10..12].copy_from_slice(&0_u16.to_le_bytes());
    slot[12..16].copy_from_slice(&sequence.to_le_bytes());
    slot[16..20].copy_from_slice(&payload_checksum.to_le_bytes());
    FRAME_LEN
}

/// Validates the frame in place, without copying it out of the slot.
fn validate_frame(frame: &[u8], sequence: u32) -> Result<(), String> {
    if frame.len() != FRAME_LEN {
        return Err(format!(
            "frame length {}, expected {FRAME_LEN}",
            frame.len()
        ));
    }
    if frame[0..4] != MAGIC {
        return Err("bad magic".to_owned());
    }
    let version = u16::from_le_bytes([frame[4], frame[5]]);
    let width = u16::from_le_bytes([frame[6], frame[7]]);
    let height = u16::from_le_bytes([frame[8], frame[9]]);
    let frame_sequence = u32::from_le_bytes([frame[12], frame[13], frame[14], frame[15]]);
    let stored = u32::from_le_bytes([frame[16], frame[17], frame[18], frame[19]]);

    if version != VERSION || width != WIDTH || height != HEIGHT {
        return Err(format!("bad geometry: version {version}, {width}x{height}"));
    }
    if frame_sequence != sequence {
        return Err(format!("sequence {frame_sequence}, expected {sequence}"));
    }
    if stored != checksum(&frame[HEADER_LEN..]) {
        return Err("payload checksum mismatch".to_owned());
    }
    for (index, byte) in frame[HEADER_LEN..].iter().enumerate() {
        if *byte != pixel(sequence, index) {
            return Err(format!("payload byte {index} does not match"));
        }
    }
    Ok(())
}

fn main() -> Result<(), Box<dyn Error>> {
    let name = format!(
        "mpmc-example-zero-copy-{}-{}",
        std::process::id(),
        std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)?
            .as_nanos()
    );
    let config = Config::new(SLOTS, SLOT_SIZE)?.trust_peers(Peers::SameUid);
    let channel = Channel::connect(&name, config)?;

    // Reserve/publish: the producer writes the frame directly into the slot.
    for sequence in 0..FRAMES {
        let written = channel.send_with(|slot| {
            let length = write_frame(slot, sequence);
            (length, length)
        })?;
        assert_eq!(written, FRAME_LEN);
    }

    // Zero-copy receive: validate while the message borrows the slot.
    for sequence in 0..FRAMES {
        let message = channel
            .try_recv()?
            .ok_or("frame should have been published")?;
        validate_frame(&message, sequence)?;

        if sequence == FRAMES - 1 {
            // Copy-out variant: one explicit copy, then the slot is released
            // before validation.  The safe API has no separate copy receive.
            let owned = message.to_vec();
            drop(message);
            validate_frame(&owned, sequence)?;
            println!(
                "04_zero_copy: zero-copy frames 0..{} and one copy-out frame validated",
                FRAMES - 1
            );
        }
    }

    assert!(channel.try_recv()?.is_none(), "queue should be drained");

    drop(channel);
    Channel::remove(&name)?;
    println!(
        "04_zero_copy: {FRAMES} frames of {FRAME_LEN} bytes moved through \
         {SLOTS} slots of {SLOT_SIZE} bytes without a send-side copy"
    );
    Ok(())
}
