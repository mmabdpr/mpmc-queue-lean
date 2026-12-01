// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0
//
// Scenario: stream a 4 GiB or 8 GiB logical object through a dedicated
// shared-memory channel without materializing the object.
//
// Usage:
//   bazel run -c opt //examples/rust:06_large_object -- \
//     --bytes 64M --chunk 4M --slots 8 --kind records
//
// The default is small for CI; pass 4G or 8G for a production-sized run.
// The wire format is documented in examples/large_object/README.md.

use std::error::Error;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

use mpmc_lean::shm::{Channel, Config, Peers, TryRecvError, TrySendError};

const HEADER_BYTES: u64 = 64;
const MAGIC: u64 = 0x4d50_4d43_4c41_5247;
const VERSION: u32 = 1;
const KIND_ARRAY: u16 = 1;
const KIND_RECORDS: u16 = 2;
const FLAG_LAST: u16 = 1;
const HASH_OFFSET: u64 = 0xcbf2_9ce4_8422_2325;
const HASH_PRIME: u64 = 0x100_0000_01b3;
const VALUE_PRIME: u64 = 0x9e37_79b9_7f4a_7c15;
const WAIT: Duration = Duration::from_secs(120);

struct Run {
    channel: Arc<Channel>,
    total: u64,
    chunk: u64,
    chunk_count: u64,
    stream_id: u64,
    kind: u16,
    failed: AtomicBool,
    error: Mutex<String>,
}

fn fail(run: &Run, message: String) {
    if !run.failed.swap(true, Ordering::Relaxed) {
        *run.error.lock().expect("error lock") = message;
    }
}

fn put_u32(p: &mut [u8], value: u32) {
    p[..4].copy_from_slice(&value.to_le_bytes());
}

fn put_u64(p: &mut [u8], value: u64) {
    p[..8].copy_from_slice(&value.to_le_bytes());
}

fn get_u32(p: &[u8]) -> u32 {
    u32::from_le_bytes(p[..4].try_into().expect("u32"))
}

fn get_u64(p: &[u8]) -> u64 {
    u64::from_le_bytes(p[..8].try_into().expect("u64"))
}

fn hash_update(mut hash: u64, data: &[u8]) -> u64 {
    let mut i = 0;
    while i + 8 <= data.len() {
        hash = (hash ^ get_u64(&data[i..])).wrapping_mul(HASH_PRIME);
        i += 8;
    }
    while i < data.len() {
        hash = (hash ^ u64::from(data[i])).wrapping_mul(HASH_PRIME);
        i += 1;
    }
    hash
}

fn write_header(
    p: &mut [u8],
    run: &Run,
    offset: u64,
    payload: u64,
    index: u32,
    last: bool,
    checksum: u64,
) {
    p[..HEADER_BYTES as usize].fill(0);
    put_u64(&mut p[0..], MAGIC);
    put_u32(&mut p[8..], VERSION);
    put_u32(&mut p[12..], HEADER_BYTES as u32);
    put_u64(&mut p[16..], run.stream_id);
    put_u64(&mut p[24..], run.total);
    put_u64(&mut p[32..], offset);
    put_u32(&mut p[40..], payload as u32);
    put_u32(&mut p[44..], index);
    put_u32(&mut p[48..], run.chunk_count as u32);
    p[52] = run.kind as u8;
    p[54] = if last { FLAG_LAST as u8 } else { 0 };
    put_u64(&mut p[56..], checksum);
}

fn read_header(
    p: &[u8],
    run: &Run,
    offset: &mut u64,
    payload: &mut u64,
    index: &mut u32,
    last: &mut bool,
    checksum: &mut u64,
) -> bool {
    if get_u64(p) != MAGIC
        || get_u32(&p[8..]) != VERSION
        || get_u32(&p[12..]) != HEADER_BYTES as u32
        || get_u64(&p[16..]) != run.stream_id
        || get_u64(&p[24..]) != run.total
        || get_u32(&p[48..]) != run.chunk_count as u32
        || p[52] != run.kind as u8
        || p[53] != 0
        || p[55] != 0
        || p[54] & !(FLAG_LAST as u8) != 0
    {
        return false;
    }
    *offset = get_u64(&p[32..]);
    *payload = u64::from(get_u32(&p[40..]));
    *index = get_u32(&p[44..]);
    *last = p[54] & FLAG_LAST as u8 != 0;
    *checksum = get_u64(&p[56..]);
    if *index >= run.chunk_count as u32
        || *offset != u64::from(*index) * run.chunk
        || *offset >= run.total
        || *payload != (run.total - *offset).min(run.chunk)
    {
        return false;
    }
    *last == (*index + 1 == run.chunk_count as u32)
}

fn array_value(stream_id: u64, index: u64) -> u64 {
    stream_id ^ index.wrapping_mul(VALUE_PRIME)
}

fn fill_payload(run: &Run, data: &mut [u8], offset: u64) {
    if run.kind == KIND_ARRAY {
        for (i, word) in data.chunks_exact_mut(8).enumerate() {
            let index = (offset + (i * 8) as u64) / 8;
            put_u64(word, array_value(run.stream_id, index));
        }
    } else {
        for (i, record) in data.chunks_exact_mut(32).enumerate() {
            let index = (offset + (i * 32) as u64) / 32;
            let value = index.wrapping_mul(VALUE_PRIME);
            put_u64(&mut record[0..], index);
            put_u64(&mut record[8..], value);
            put_u64(&mut record[16..], run.stream_id);
            put_u64(&mut record[24..], index ^ value);
        }
    }
}

fn check_payload(run: &Run, data: &[u8], offset: u64) -> bool {
    if run.kind == KIND_ARRAY {
        for (i, word) in data.chunks_exact(8).enumerate() {
            let index = (offset + (i * 8) as u64) / 8;
            if get_u64(word) != array_value(run.stream_id, index) {
                return false;
            }
        }
    } else {
        for (i, record) in data.chunks_exact(32).enumerate() {
            let index = (offset + (i * 32) as u64) / 32;
            let value = index.wrapping_mul(VALUE_PRIME);
            if get_u64(&record[0..]) != index
                || get_u64(&record[8..]) != value
                || get_u64(&record[16..]) != run.stream_id
                || get_u64(&record[24..]) != (index ^ value)
            {
                return false;
            }
        }
    }
    true
}

fn consume(run: &Run) {
    let mut received = 0u64;
    let mut hash = HASH_OFFSET;
    let mut deadline = Instant::now() + WAIT;
    while received < run.chunk_count {
        if run.failed.load(Ordering::Relaxed) {
            return;
        }
        match run.channel.try_recv() {
            Ok(None) => {
                if Instant::now() > deadline {
                    fail(run, "consumer timed out".into());
                    return;
                }
                std::thread::yield_now();
            }
            Ok(Some(message)) => {
                let valid = if message.len() >= HEADER_BYTES as usize {
                    let mut offset = 0;
                    let mut payload = 0;
                    let mut index = 0;
                    let mut last = false;
                    let mut checksum = 0;
                    if read_header(
                        &message[..HEADER_BYTES as usize],
                        run,
                        &mut offset,
                        &mut payload,
                        &mut index,
                        &mut last,
                        &mut checksum,
                    ) && message.len() as u64 == HEADER_BYTES + payload
                        && index == received as u32
                    {
                        hash = hash_update(hash, &message[HEADER_BYTES as usize..]);
                        hash == checksum
                            && check_payload(run, &message[HEADER_BYTES as usize..], offset)
                            && last == (index + 1 == run.chunk_count as u32)
                    } else {
                        false
                    }
                } else {
                    false
                };
                if !valid {
                    fail(run, format!("invalid chunk {received}"));
                    return;
                }
                received += 1;
                deadline = Instant::now() + WAIT;
            }
            Err(TryRecvError::Removed) => {
                fail(run, "channel removed".into());
                return;
            }
            Err(error) => {
                fail(run, format!("receive failed: {error}"));
                return;
            }
        }
    }
}

fn produce(run: &Run) -> Result<(), Box<dyn Error>> {
    let mut hash = HASH_OFFSET;
    let mut deadline = Instant::now() + WAIT;
    for index in 0..run.chunk_count {
        if run.failed.load(Ordering::Relaxed) {
            return Err("consumer failed".into());
        }
        let offset = index * run.chunk;
        let payload = (run.total - offset).min(run.chunk);
        loop {
            if run.failed.load(Ordering::Relaxed) {
                return Err("consumer failed".into());
            }
            let mut checksum = 0;
            let result = run.channel.send_with(|buffer| {
                let data = &mut buffer[HEADER_BYTES as usize
                    ..HEADER_BYTES as usize + payload as usize];
                fill_payload(run, data, offset);
                checksum = hash_update(hash, data);
                write_header(
                    &mut buffer[..HEADER_BYTES as usize],
                    run,
                    offset,
                    payload,
                    index as u32,
                    index + 1 == run.chunk_count,
                    checksum,
                );
                (HEADER_BYTES as usize + payload as usize, ())
            });
            match result {
                Ok(()) => {
                    hash = checksum;
                    deadline = Instant::now() + WAIT;
                    break;
                }
                Err(TrySendError::NoBuffer) => {
                    if Instant::now() > deadline {
                        return Err("producer timed out".into());
                    }
                    std::thread::yield_now();
                }
                Err(error) => return Err(format!("send failed: {error}").into()),
            }
        }
    }
    Ok(())
}

fn parse_size(text: &str) -> Result<u64, Box<dyn Error>> {
    let split = text
        .find(|c: char| !c.is_ascii_digit())
        .unwrap_or(text.len());
    let value: u64 = text[..split].parse()?;
    if value == 0 {
        return Err("size must be nonzero".into());
    }
    let suffix = text[split..].to_ascii_lowercase();
    let multiplier = match suffix.trim_end_matches('b').trim_end_matches('i') {
        "" => 1,
        "k" => 1 << 10,
        "m" => 1 << 20,
        "g" => 1 << 30,
        _ => return Err("invalid size suffix".into()),
    };
    value
        .checked_mul(multiplier)
        .ok_or_else(|| "size overflow".into())
}

fn usage() {
    eprintln!(
        "usage: 06_large_object [--bytes N] [--chunk N] [--slots N] [--kind array|records]\n\
         defaults: --bytes 64M --chunk 4M --slots 2 --kind records\n\
         suffixes: K, M, G (powers of 1024)"
    );
}

fn main() -> Result<(), Box<dyn Error>> {
    let mut total = 64u64 << 20;
    let mut chunk = 4u64 << 20;
    let mut slots = 2u64;
    let mut kind = KIND_RECORDS;
    let mut args = std::env::args().skip(1);
    while let Some(arg) = args.next() {
        match arg.as_str() {
            "--bytes" => total = parse_size(&args.next().ok_or("missing --bytes value")?)?,
            "--chunk" => chunk = parse_size(&args.next().ok_or("missing --chunk value")?)?,
            "--slots" => slots = args.next().ok_or("missing --slots value")?.parse()?,
            "--kind" => {
                kind = match args.next().as_deref() {
                    Some("array") => KIND_ARRAY,
                    Some("records") => KIND_RECORDS,
                    _ => return Err("invalid --kind".into()),
                }
            }
            "--help" => {
                usage();
                return Ok(());
            }
            _ => {
                usage();
                return Err("unknown argument".into());
            }
        }
    }

    let width = if kind == KIND_ARRAY { 8 } else { 32 };
    if total % width != 0
        || chunk % width != 0
        || chunk < HEADER_BYTES
        || chunk > (1u64 << 30) - HEADER_BYTES
        || slots < 2
        || slots > (1u64 << 24)
        || !slots.is_power_of_two()
    {
        return Err("invalid geometry or object width".into());
    }
    if total / chunk > u32::MAX as u64 {
        return Err("object needs too many chunks".into());
    }
    let chunk_count = total.div_ceil(chunk);
    if chunk_count == 0 || chunk_count > u32::MAX as u64 {
        return Err("object needs too many chunks".into());
    }
    let slot_size = chunk + HEADER_BYTES;
    if slots > (64u64 << 30) / slot_size {
        return Err("channel geometry exceeds the mapping limit".into());
    }

    let stream_id = (u64::from(std::process::id()) << 32)
        ^ std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)?
            .as_nanos() as u64;
    let name = format!("mpmc-large-{}-{stream_id:x}", std::process::id());
    eprintln!("06_large_object: channel={name}");
    let config = Config::new(slots, slot_size)?.trust_peers(Peers::SameUid);
    let channel = Arc::new(Channel::connect(&name, config)?);
    let run = Arc::new(Run {
        channel: Arc::clone(&channel),
        total,
        chunk,
        chunk_count,
        stream_id,
        kind,
        failed: AtomicBool::new(false),
        error: Mutex::new(String::new()),
    });

    let consumer = {
        let run = Arc::clone(&run);
        match std::thread::Builder::new().spawn(move || consume(&run)) {
            Ok(handle) => handle,
            Err(error) => {
                drop(channel);
                if let Err(cleanup) = Channel::remove(&name) {
                    eprintln!("06_large_object: remove {name} failed: {cleanup}");
                }
                return Err(error.into());
            }
        }
    };
    let produced = produce(&run);
    if produced.is_err() {
        run.failed.store(true, Ordering::Relaxed);
    }
    let consumer_failed = consumer.join().is_err();
    if consumer_failed {
        run.failed.store(true, Ordering::Relaxed);
    }

    if let Err(error) = produced {
        let message = run.error.lock().expect("error lock").clone();
        eprintln!(
            "06_large_object failed: {}",
            if message.is_empty() {
                error.to_string()
            } else {
                message
            }
        );
        drop(run);
        drop(channel);
        if let Err(cleanup) = Channel::remove(&name) {
            eprintln!("06_large_object: remove {name} failed: {cleanup}");
        }
        return Err(error);
    }
    if consumer_failed {
        drop(run);
        drop(channel);
        if let Err(cleanup) = Channel::remove(&name) {
            eprintln!("06_large_object: remove {name} failed: {cleanup}");
        }
        return Err("consumer thread panicked".into());
    }
    if run.failed.load(Ordering::Relaxed) {
        let message = run.error.lock().expect("error lock").clone();
        drop(run);
        drop(channel);
        if let Err(cleanup) = Channel::remove(&name) {
            eprintln!("06_large_object: remove {name} failed: {cleanup}");
        }
        return Err(message.into());
    }

    println!(
        "06_large_object: kind={} bytes={total} chunks={chunk_count} chunk={chunk} slots={slots} stream={stream_id:x}",
        if kind == KIND_ARRAY { "array" } else { "records" }
    );
    drop(run);
    drop(channel);
    if let Err(cleanup) = Channel::remove(&name) {
        eprintln!("06_large_object: remove {name} failed: {cleanup}");
    }
    Ok(())
}
