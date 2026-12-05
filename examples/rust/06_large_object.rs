// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0
//
// Scenario: stream a 4 GiB or 8 GiB logical object through a dedicated
// shared-memory channel without materializing the object.
//
// Usage:
//   bazel run -c opt //examples/rust:06_large_object -- \
//     --bytes 64M --chunk 4M --slots 8 --kind document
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
const KIND_DOCUMENT: u16 = 3;
const HASH_OFFSET: u64 = 0xcbf2_9ce4_8422_2325;
const HASH_PRIME: u64 = 0x100_0000_01b3;
const VALUE_PRIME: u64 = 0x9e37_79b9_7f4a_7c15;
const WAIT: Duration = Duration::from_secs(120);
const DOC_BYTES: u64 = 4096;
const DOC_BYTES_USIZE: usize = 4096;
const HEADER_BYTES_USIZE: usize = 64;
const HEADER_BYTES_U32: u32 = 64;
const FLAG_LAST_U8: u8 = 1;
const DOC_MAGIC: u64 = 0x3143_4f44_434d_504d;
const BYTE_HASH_OFFSET: u64 = 0x8422_2325_cbf2_9ce4;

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

fn hash_byte(mut hash: u64, data: &[u8]) -> u64 {
    for byte in data {
        hash = (hash ^ u64::from(*byte)).wrapping_mul(HASH_PRIME);
    }
    hash
}

// This function writes the documented little-endian wire format. Every
// narrowing cast below is an intentional fixed-width field or byte-offset
// conversion dictated by that format; a per-field checked conversion would
// not change the serialization contract.
#[allow(clippy::cast_possible_truncation)]
fn document_fill(stream_id: u64, record: u64, out: &mut [u8; DOC_BYTES_USIZE]) {
    out.fill(0);
    let string_len = 32 + record.wrapping_rem(193);
    let map_count = 8 + record.wrapping_rem(25);
    let tree_nodes = 8u64 << (record.wrapping_rem(3) as u32);
    let graph_edges = 16 + record.wrapping_rem(49);
    put_u64(&mut out[0..], DOC_MAGIC);
    put_u64(&mut out[8..], record);
    put_u64(&mut out[16..], stream_id);
    put_u32(&mut out[24..], DOC_BYTES as u32);
    put_u32(&mut out[28..], 0x1f);
    put_u32(&mut out[32..], string_len as u32);
    put_u32(&mut out[36..], map_count as u32);
    put_u32(&mut out[40..], tree_nodes as u32);
    put_u32(&mut out[44..], graph_edges as u32);
    put_u32(&mut out[48..], 1);
    put_u32(&mut out[52..], 0);
    put_u64(&mut out[56..], 0);
    for j in 0..string_len {
        let byte = (stream_id >> ((j % 8) * 8)) & 0xff;
        let value = record
            .wrapping_mul(37)
            .wrapping_add(j.wrapping_mul(11))
            .wrapping_add(byte)
            % 95;
        out[64 + j as usize] = (0x20 + value) as u8;
    }
    for k in 0..map_count {
        let key = record.wrapping_mul(VALUE_PRIME) ^ k.wrapping_mul(HASH_PRIME);
        let value = key ^ stream_id.wrapping_add(k);
        put_u64(&mut out[320 + (k * 16) as usize..], key);
        put_u64(&mut out[320 + (k * 16) as usize + 8..], value);
    }
    for n in 0..tree_nodes {
        let parent = if n == 0 { u64::MAX } else { (n - 1) / 2 };
        let value = record.wrapping_mul(VALUE_PRIME).wrapping_add(n);
        let mut child_mask = 0u64;
        if 2 * n + 1 < tree_nodes {
            child_mask |= 1;
        }
        if 2 * n + 2 < tree_nodes {
            child_mask |= 2;
        }
        put_u64(&mut out[832 + (n * 24) as usize..], parent);
        put_u64(&mut out[832 + (n * 24) as usize + 8..], value);
        put_u64(&mut out[832 + (n * 24) as usize + 16..], child_mask);
    }
    let mask = tree_nodes - 1;
    for e in 0..graph_edges {
        let source = record.wrapping_add(e.wrapping_mul(7)) & mask;
        let target = record.wrapping_add(e.wrapping_mul(13)).wrapping_add(1) & mask;
        let weight = stream_id ^ record.wrapping_mul(VALUE_PRIME) ^ e;
        put_u64(&mut out[1600 + (e * 24) as usize..], source);
        put_u64(&mut out[1600 + (e * 24) as usize + 8..], target);
        put_u64(&mut out[1600 + (e * 24) as usize + 16..], weight);
    }
    for i in 0..960u64 {
        out[3136 + i as usize] = (0x5au64
            .wrapping_add(record.wrapping_mul(31))
            .wrapping_add(i.wrapping_mul(17))) as u8;
    }
}

fn document_fill_range(stream_id: u64, offset: u64, out: &mut [u8]) {
    let mut scratch = [0u8; DOC_BYTES_USIZE];
    let mut done = 0usize;
    while done < out.len() {
        let global = offset + done as u64;
        let record = global / DOC_BYTES;
        let within = (global % DOC_BYTES) as usize;
        let take = (out.len() - done).min(DOC_BYTES_USIZE - within);
        document_fill(stream_id, record, &mut scratch);
        out[done..done + take].copy_from_slice(&scratch[within..within + take]);
        done += take;
    }
}

fn document_check_range(stream_id: u64, offset: u64, data: &[u8]) -> bool {
    let mut scratch = [0u8; DOC_BYTES_USIZE];
    let mut done = 0usize;
    while done < data.len() {
        let global = offset + done as u64;
        let record = global / DOC_BYTES;
        let within = (global % DOC_BYTES) as usize;
        let take = (data.len() - done).min(DOC_BYTES_USIZE - within);
        document_fill(stream_id, record, &mut scratch);
        if scratch[within..within + take] != data[done..done + take] {
            return false;
        }
        done += take;
    }
    true
}

fn document_conformance() -> bool {
    let cases: [(u64, u64, usize, usize, u64, bool); 11] = [
        (0x0123_4567_89ab_cdef, 0, 0, DOC_BYTES_USIZE, 0, false),
        (0x0123_4567_89ab_cdef, 1, 0, DOC_BYTES_USIZE, 0, false),
        (0x0123_4567_89ab_cdef, 2, 0, DOC_BYTES_USIZE, 0, false),
        (
            0x0123_4567_89ab_cdef,
            (1u64 << 32) + 3,
            0,
            DOC_BYTES_USIZE,
            0,
            false,
        ),
        (
            0xfedc_ba98_7654_3210,
            u64::MAX,
            0,
            DOC_BYTES_USIZE,
            0,
            false,
        ),
        (0x0123_4567_89ab_cdef, 709_274, 0, DOC_BYTES_USIZE, 0, false),
        (0xffff_ffff_ffff_fffd, 0, 0, DOC_BYTES_USIZE, 0, false),
        (0x0123_4567_89ab_cdef, 1, 1000, 1000, 0, false),
        (0x0123_4567_89ab_cdef, 2, 0, 32, 0, false),
        (0xfedc_ba98_7654_3210, 3, 0, 13, 0, false),
        (0x0123_4567_89ab_cdef, 0, 0, 5000, 4_294_996_091, true),
    ];
    let mut record = [0u8; DOC_BYTES_USIZE];
    let mut slice = [0u8; 5000];
    let mut wire = HASH_OFFSET;
    let mut byte = BYTE_HASH_OFFSET;
    for (stream, index, begin, len, offset, global) in cases {
        let data: &[u8] = if global {
            document_fill_range(stream, offset, &mut slice[..len]);
            &slice[..len]
        } else {
            document_fill(stream, index, &mut record);
            &record[begin..begin + len]
        };
        wire = hash_update(wire, data);
        byte = hash_byte(byte, data);
    }
    let mut first = [0u8; DOC_BYTES_USIZE];
    document_fill(0x0123_4567_89ab_cdef, 0, &mut first);
    let mut chunked = hash_update(HASH_OFFSET, &first[..13]);
    chunked = hash_update(chunked, &first[13..]);
    let mut range = [0u8; 1000];
    document_fill_range(0x0123_4567_89ab_cdef, 4096 + 1000, &mut range);
    if chunked != 0x327c_c9a6_152a_f18d
        || !document_check_range(0x0123_4567_89ab_cdef, 4096 + 1000, &range)
    {
        return false;
    }
    range[0] ^= 1;
    if document_check_range(0x0123_4567_89ab_cdef, 4096 + 1000, &range) {
        return false;
    }
    wire == 0x34f3_b4e5_2e57_f20b && byte == 0x238f_b2d7_7ea8_c547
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
    p[..HEADER_BYTES_USIZE].fill(0);
    put_u64(&mut p[0..], MAGIC);
    put_u32(&mut p[8..], VERSION);
    put_u32(&mut p[12..], HEADER_BYTES_U32);
    put_u64(&mut p[16..], run.stream_id);
    put_u64(&mut p[24..], run.total);
    put_u64(&mut p[32..], offset);
    put_u32(
        &mut p[40..],
        u32::try_from(payload).expect("payload length fits u32"),
    );
    put_u32(&mut p[44..], index);
    put_u32(
        &mut p[48..],
        u32::try_from(run.chunk_count).expect("chunk count fits u32"),
    );
    p[52] = u8::try_from(run.kind).expect("kind fits u8");
    p[54] = if last { FLAG_LAST_U8 } else { 0 };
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
        || get_u32(&p[12..]) != HEADER_BYTES_U32
        || get_u64(&p[16..]) != run.stream_id
        || get_u64(&p[24..]) != run.total
        || get_u32(&p[48..]) != u32::try_from(run.chunk_count).expect("chunk count fits u32")
        || u16::from(p[52]) != run.kind
        || p[53] != 0
        || p[55] != 0
        || p[54] & !FLAG_LAST_U8 != 0
    {
        return false;
    }
    *offset = get_u64(&p[32..]);
    *payload = u64::from(get_u32(&p[40..]));
    *index = get_u32(&p[44..]);
    *last = p[54] & FLAG_LAST_U8 != 0;
    *checksum = get_u64(&p[56..]);
    if *index >= u32::try_from(run.chunk_count).expect("chunk count fits u32")
        || *offset != u64::from(*index) * run.chunk
        || *offset >= run.total
        || *payload != (run.total - *offset).min(run.chunk)
    {
        return false;
    }
    *last == (*index + 1 == u32::try_from(run.chunk_count).expect("chunk count fits u32"))
}

fn array_value(stream_id: u64, index: u64) -> u64 {
    stream_id ^ index.wrapping_mul(VALUE_PRIME)
}

fn fill_payload(run: &Run, data: &mut [u8], offset: u64) {
    if run.kind == KIND_DOCUMENT {
        document_fill_range(run.stream_id, offset, data);
        return;
    }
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
    if run.kind == KIND_DOCUMENT {
        return document_check_range(run.stream_id, offset, data);
    }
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
                let valid = if message.len() >= HEADER_BYTES_USIZE {
                    let mut offset = 0;
                    let mut payload = 0;
                    let mut index = 0;
                    let mut last = false;
                    let mut checksum = 0;
                    if read_header(
                        &message[..HEADER_BYTES_USIZE],
                        run,
                        &mut offset,
                        &mut payload,
                        &mut index,
                        &mut last,
                        &mut checksum,
                    ) && u64::try_from(message.len()).expect("message length fits u64")
                        == HEADER_BYTES + payload
                        && index == u32::try_from(received).expect("received count fits u32")
                    {
                        hash = hash_update(hash, &message[HEADER_BYTES_USIZE..]);
                        hash == checksum
                            && check_payload(run, &message[HEADER_BYTES_USIZE..], offset)
                            && last
                                == (index + 1
                                    == u32::try_from(run.chunk_count)
                                        .expect("chunk count fits u32"))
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
                if let Err(error) = message.release() {
                    fail(run, format!("release failed for chunk {received}: {error}"));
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
                let data = &mut buffer[HEADER_BYTES_USIZE
                    ..HEADER_BYTES_USIZE + usize::try_from(payload).expect("payload fits usize")];
                fill_payload(run, data, offset);
                checksum = hash_update(hash, data);
                write_header(
                    &mut buffer[..HEADER_BYTES_USIZE],
                    run,
                    offset,
                    payload,
                    u32::try_from(index).expect("chunk index fits u32"),
                    index + 1 == run.chunk_count,
                    checksum,
                );
                (
                    HEADER_BYTES_USIZE + usize::try_from(payload).expect("payload fits usize"),
                    (),
                )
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
        "usage: 06_large_object [--bytes N] [--chunk N] [--slots N] [--kind array|records|document]\n\
         defaults: --bytes 64M --chunk 4M --slots 2 --kind document\n\
         suffixes: K, M, G (powers of 1024)"
    );
}

struct Options {
    total: u64,
    chunk: u64,
    slots: u64,
    kind: u16,
}

fn parse_kind(value: Option<&str>) -> Result<u16, Box<dyn Error>> {
    match value {
        Some("array") => Ok(KIND_ARRAY),
        Some("records") => Ok(KIND_RECORDS),
        Some("document") => Ok(KIND_DOCUMENT),
        _ => Err("invalid --kind".into()),
    }
}

fn parse_options(
    mut args: impl Iterator<Item = String>,
) -> Result<Option<Options>, Box<dyn Error>> {
    let mut options = Options {
        total: 64u64 << 20,
        chunk: 4u64 << 20,
        slots: 2,
        kind: KIND_DOCUMENT,
    };
    while let Some(arg) = args.next() {
        match arg.as_str() {
            "--bytes" => options.total = parse_size(&args.next().ok_or("missing --bytes value")?)?,
            "--chunk" => options.chunk = parse_size(&args.next().ok_or("missing --chunk value")?)?,
            "--slots" => options.slots = args.next().ok_or("missing --slots value")?.parse()?,
            "--kind" => options.kind = parse_kind(args.next().as_deref())?,
            "--help" => {
                usage();
                return Ok(None);
            }
            _ => {
                usage();
                return Err("unknown argument".into());
            }
        }
    }
    Ok(Some(options))
}

fn object_width(kind: u16) -> u64 {
    match kind {
        KIND_ARRAY => 8,
        KIND_RECORDS => 32,
        _ => 1,
    }
}

fn kind_name(kind: u16) -> &'static str {
    match kind {
        KIND_ARRAY => "array",
        KIND_RECORDS => "records",
        _ => "document",
    }
}

fn chunk_layout(options: &Options) -> Result<u64, Box<dyn Error>> {
    let width = object_width(options.kind);
    if (width > 1 && (options.total % width != 0 || options.chunk % width != 0))
        || options.chunk == 0
        || options.chunk > (1u64 << 30) - HEADER_BYTES
        || !(2..=(1u64 << 24)).contains(&options.slots)
        || !options.slots.is_power_of_two()
    {
        return Err("invalid geometry or object width".into());
    }
    if options.total / options.chunk > u64::from(u32::MAX) {
        return Err("object needs too many chunks".into());
    }
    let count = options.total.div_ceil(options.chunk);
    if count == 0 || count > u64::from(u32::MAX) {
        return Err("object needs too many chunks".into());
    }
    let slot_size = options.chunk + HEADER_BYTES;
    if options.slots > (64u64 << 30) / slot_size {
        return Err("channel geometry exceeds the mapping limit".into());
    }
    Ok(count)
}

fn make_stream_id() -> Result<u64, Box<dyn Error>> {
    Ok((u64::from(std::process::id()) << 32)
        ^ u64::try_from(
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)?
                .as_nanos(),
        )
        .expect("nanoseconds fit u64"))
}

fn remove_channel(name: &str) {
    if let Err(cleanup) = Channel::remove(name) {
        eprintln!("06_large_object: remove {name} failed: {cleanup}");
    }
}

fn completion_result(
    run: &Run,
    produced: Result<(), Box<dyn Error>>,
    consumer_failed: bool,
) -> Result<(), Box<dyn Error>> {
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
        return Err(error);
    }
    if consumer_failed {
        return Err("consumer thread panicked".into());
    }
    if run.failed.load(Ordering::Relaxed) {
        let message = run.error.lock().expect("error lock").clone();
        return Err(message.into());
    }
    Ok(())
}

fn run_scenario(options: &Options) -> Result<(), Box<dyn Error>> {
    let chunk_count = chunk_layout(options)?;
    let stream_id = make_stream_id()?;
    let name = format!("mpmc-large-{}-{stream_id:x}", std::process::id());
    eprintln!("06_large_object: channel={name}");
    let config =
        Config::new(options.slots, options.chunk + HEADER_BYTES)?.trust_peers(Peers::SameUid);
    let channel = Arc::new(Channel::connect(&name, config)?);
    let run = Arc::new(Run {
        channel: Arc::clone(&channel),
        total: options.total,
        chunk: options.chunk,
        chunk_count,
        stream_id,
        kind: options.kind,
        failed: AtomicBool::new(false),
        error: Mutex::new(String::new()),
    });
    let consumer = {
        let run = Arc::clone(&run);
        match std::thread::Builder::new().spawn(move || consume(&run)) {
            Ok(handle) => handle,
            Err(error) => {
                drop(channel);
                remove_channel(&name);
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
    let result = completion_result(&run, produced, consumer_failed);
    if result.is_ok() {
        println!(
            "06_large_object: kind={} bytes={} chunks={chunk_count} chunk={} slots={} stream={stream_id:x}",
            kind_name(options.kind),
            options.total,
            options.chunk,
            options.slots,
        );
    }
    drop(run);
    drop(channel);
    remove_channel(&name);
    result
}

fn main() -> Result<(), Box<dyn Error>> {
    if !document_conformance() {
        return Err("document conformance failed".into());
    }
    let Some(options) = parse_options(std::env::args().skip(1))? else {
        return Ok(());
    };
    run_scenario(&options)
}
