// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0
//
// iceoryx2 adapter for the large-object comparison harness.
//
// The parent harness writes a key=value worker config, forks this binary as a
// producer or consumer, and maps the same POSIX shared-memory control region
// used by the C++ workers. The data and ack services are 1P1C publish/subscribe
// services; history and safe overflow are disabled.

// iceoryx2 0.10.1's build graph pins duplicate embedded-io, shlex, syn, and
// winnow versions. They are transitive dependencies, not selected by us, so
// this crate cannot deduplicate them; keep multiple_crate_versions allowed
// even when the command line re-enables clippy::cargo.
#![allow(clippy::multiple_crate_versions)]

use iceoryx2::port::publisher::Publisher;
use iceoryx2::port::subscriber::Subscriber;
use iceoryx2::port::{LoanError, SendError};
use iceoryx2::prelude::*;
use iceoryx2::sample::Sample;
use iceoryx2::service::port_factory::publish_subscribe::PortFactory;
/* Bring static_config() from the service port-factory trait into scope. */
use iceoryx2::service::port_factory::PortFactory as _;
use std::collections::HashMap;
use std::ffi::CString;
use std::fmt::Write as _;
use std::fs;
use std::io::Error as IoError;
use std::ptr;
use std::sync::atomic::{fence, AtomicU64, Ordering};

type Ipc = iceoryx2::service::ipc::Service;
type DataService = PortFactory<Ipc, [u8], ()>;
type DataPublisher = Publisher<Ipc, [u8], ()>;
type DataSubscriber = Subscriber<Ipc, [u8], ()>;
type DataSample = Sample<Ipc, [u8], ()>;

const HEADER_BYTES: usize = 64;
const HEADER_BYTES_U32: u32 = 64;
const MAGIC: u64 = 0x4d50_4d43_4c41_5247;
const VERSION: u32 = 1;
const KIND_ARRAY: u16 = 1;
const KIND_RECORDS: u16 = 2;
const KIND_DOCUMENT: u16 = 3;
const FLAG_LAST: u16 = 1;
const HASH_OFFSET: u64 = 0xcbf2_9ce4_8422_2325;
const HASH_PRIME: u64 = 0x100_0000_01b3;
const VALUE_PRIME: u64 = 0x9e37_79b9_7f4a_7c15;
const BYTE_HASH_OFFSET: u64 = 0x8422_2325_cbf2_9ce4;
const DOC_BYTES: usize = 4096;
const DOC_BYTES_U32: u32 = 4096;
const DOC_MAGIC: u64 = 0x3143_4f44_434d_504d;
const MAX_CHUNK: u64 = 1 << 30;
const MAX_CHUNKS: u64 = 1 << 24;

/* ----------------------------- config ----------------------------- */

struct Config {
    producer: bool,
    control_name: String,
    data_name: String,
    ack_name: String,
    bytes: u64,
    chunk: u64,
    stream_id: u64,
    window: u64,
    _slots: u64,
    warmup_bytes: u64,
    warmup_stream_id: u64,
    deadline_ms: u64,
    kind: u16,
    track: String,
    first_touch: String,
    stats_path: String,
}

fn read_config(path: &str) -> Result<Config, String> {
    let text = fs::read_to_string(path).map_err(|error| format!("read config: {error}"))?;
    let mut fields = HashMap::new();
    for line in text.lines() {
        if line.is_empty() || line.starts_with('#') {
            continue;
        }
        if let Some((key, value)) = line.split_once('=') {
            fields.insert(key.to_string(), value.to_string());
        }
    }
    let text = |key: &str| -> Result<String, String> {
        fields
            .get(key)
            .cloned()
            .ok_or_else(|| format!("missing config field: {key}"))
    };
    let number = |key: &str| -> Result<u64, String> {
        let raw = text(key)?;
        raw.parse::<u64>()
            .map_err(|_| format!("invalid config field: {key}"))
    };
    let role = text("role")?;
    let kind_text = text("kind")?;
    let kind = match kind_text.as_str() {
        "array" => KIND_ARRAY,
        "records" => KIND_RECORDS,
        "document" => KIND_DOCUMENT,
        _ => return Err("invalid payload kind".into()),
    };
    let adapter = text("adapter")?;
    if adapter != "iceoryx2" {
        return Err(format!("wrong adapter in config: {adapter}"));
    }
    Ok(Config {
        producer: role == "producer",
        control_name: text("control_name")?,
        data_name: text("data_name")?,
        ack_name: text("ack_name")?,
        bytes: number("bytes")?,
        chunk: number("chunk")?,
        stream_id: number("stream_id")?,
        window: number("window")?,
        _slots: number("slots")?,
        warmup_bytes: number("warmup_bytes")?,
        warmup_stream_id: number("warmup_stream_id")?,
        deadline_ms: number("deadline_ms")?,
        kind,
        track: text("track")?,
        first_touch: fields
            .get("first_touch")
            .cloned()
            .unwrap_or_else(|| "unknown".to_string()),
        stats_path: text("stats_path")?,
    })
}

/// Narrow a validated size or count; panic instead of silently truncating if
/// an internal invariant is ever violated.
fn as_usize(value: u64) -> usize {
    usize::try_from(value).expect("value fits usize")
}

/// Narrow a validated count to the 32-bit frame field.
fn as_u32(value: u64) -> u32 {
    u32::try_from(value).expect("value fits u32")
}

/// Narrow a document byte; the byte is defined modulo 256, so wrapping is
/// intentional.
#[allow(clippy::cast_possible_truncation)]
fn as_u8(value: u64) -> u8 {
    value as u8
}

/* ----------------------------- control ---------------------------- */

const CTL_MAGIC: usize = 0;
const CTL_VERSION: usize = 1;
const CTL_PRODUCER_READY: usize = 2;
const CTL_CONSUMER_READY: usize = 3;
const CTL_START: usize = 4;
const CTL_PRODUCER_DONE_NS: usize = 6;
const CTL_CONSUMER_DONE_NS: usize = 7;
const CTL_COMPLETED_CHUNKS: usize = 8;
const CTL_VALIDATED_BYTES: usize = 9;
const CTL_PRODUCER_ERROR: usize = 10;
const CTL_CONSUMER_ERROR: usize = 11;
const CTL_PRODUCER_ERROR_TEXT: usize = 12;
const CTL_CONSUMER_ERROR_TEXT: usize = 20;
const CTL_PRODUCER_ACKS: usize = 28;
const CTL_CONSUMER_ACKS: usize = 29;
const CTL_CHUNK_COUNT: usize = 30;
const CTL_SIZE_WORDS: usize = 31;
const CTL_ABORT: usize = 32;
const CTL_PRODUCER_START_NS: usize = 33;
const CTL_CONSUMER_START_NS: usize = 34;
const CTL_WINDOW: usize = 35;
const CTL_TOUCH: usize = 36;
const CTL_SUPERVISOR_PID: usize = 37;
const CTL_PRODUCER_ENDPOINT: usize = 38;
const CTL_CONSUMER_ENDPOINT: usize = 39;
const CTL_FIXED: usize = 64;
const CTL_VERSION_VALUE: u64 = 1;
const ERROR_TEXT_BYTES: usize = 64;

fn bitmap_words(chunk_count: u64) -> u64 {
    chunk_count.div_ceil(64)
}

fn control_words(chunk_count: u64, window: u64) -> u64 {
    CTL_FIXED as u64 + bitmap_words(chunk_count) + window
}

struct Control {
    base: *mut u64,
    bytes: usize,
    chunk_count: u64,
    window: u64,
}

impl Control {
    fn open(name: &str, chunk_count: u64, window: u64) -> Result<Self, String> {
        let expected_words = control_words(chunk_count, window);
        let bytes = expected_words
            .checked_mul(8)
            .ok_or_else(|| "control size overflow".to_string())?;
        let name_c = CString::new(name).map_err(|_| "control name has NUL".to_string())?;
        // SAFETY: `name_c` is a NUL-terminated owned C string.  `O_RDWR`
        // without `O_CREAT` ignores the mode argument, and the call retains
        // no pointer.
        let fd = unsafe { libc::shm_open(name_c.as_ptr(), libc::O_RDWR, 0) };
        if fd < 0 {
            return Err(format!("shm_open: {}", IoError::last_os_error()));
        }
        // SAFETY: `libc::stat` is a plain C struct; an all-zero bit pattern is
        // a valid value.
        let mut stat: libc::stat = unsafe { std::mem::zeroed() };
        // SAFETY: `fd` is an open descriptor and `stat` is a live, writable
        // `libc::stat` for the duration of the call.
        if unsafe { libc::fstat(fd, &mut stat) } != 0 {
            let error = IoError::last_os_error();
            // SAFETY: `fd` is still open on this path and is closed exactly
            // once.
            unsafe { libc::close(fd) };
            return Err(format!("fstat: {error}"));
        }
        let file_bytes = u64::try_from(stat.st_size).unwrap_or(0);
        if file_bytes < bytes {
            // SAFETY: `fd` has not been closed on this path.
            unsafe { libc::close(fd) };
            return Err("control region is too small".into());
        }
        // SAFETY: `bytes` is non-zero and derived from `control_words`; `fd`
        // is open, the offset is zero, and read/write protection is requested
        // for a shared mapping.  Failure returns `MAP_FAILED`, which is
        // checked below.
        let mapped = unsafe {
            libc::mmap(
                ptr::null_mut(),
                as_usize(bytes),
                libc::PROT_READ | libc::PROT_WRITE,
                libc::MAP_SHARED,
                fd,
                0,
            )
        };
        // SAFETY: `fd` is still open and the mapping above keeps the object
        // mapped after the descriptor is closed.
        unsafe { libc::close(fd) };
        if mapped == libc::MAP_FAILED {
            return Err(format!("mmap: {}", IoError::last_os_error()));
        }
        let control = Self {
            base: mapped.cast::<u64>(),
            bytes: as_usize(bytes),
            chunk_count,
            window,
        };
        if control.load(CTL_MAGIC) != 0x4c43_4354_524c_3031
            || control.load(CTL_VERSION) != CTL_VERSION_VALUE
            || control.load(CTL_CHUNK_COUNT) != chunk_count
            || control.load(CTL_WINDOW) != window
            || control.load(CTL_SIZE_WORDS) != expected_words
        {
            return Err("control region header mismatch".into());
        }
        Ok(control)
    }

    fn atom(&self, index: usize) -> &AtomicU64 {
        // SAFETY: `base` is the page-aligned `mmap` result for `bytes` bytes,
        // so `index` stays inside the mapping for every fixed control word
        // and published-window slot used here.  Control words are accessed
        // through `AtomicU64`; frame/error-text bytes are accessed outside
        // this method by the single writer or after the release/acquire
        // publication protocol, so forming this shared reference does not
        // create a mutable alias.
        unsafe { &*(self.base.add(index) as *const AtomicU64) }
    }

    fn load(&self, index: usize) -> u64 {
        self.atom(index).load(Ordering::Acquire)
    }

    fn store(&self, index: usize, value: u64, order: Ordering) {
        self.atom(index).store(value, order);
    }

    fn published_slot(&self, index: u64) -> &AtomicU64 {
        let base = CTL_FIXED as u64 + bitmap_words(self.chunk_count);
        self.atom(as_usize(base + index % self.window))
    }

    fn store_published(&self, index: u64, value: u64) {
        self.published_slot(index).store(value, Ordering::Release);
    }

    fn load_published(&self, index: u64) -> u64 {
        self.published_slot(index).load(Ordering::Acquire)
    }

    fn mark_endpoint_ready(&self, producer: bool) {
        self.store(
            if producer {
                CTL_PRODUCER_ENDPOINT
            } else {
                CTL_CONSUMER_ENDPOINT
            },
            1,
            Ordering::Release,
        );
    }

    fn endpoint_ready(&self, producer: bool) -> bool {
        self.load(if producer {
            CTL_PRODUCER_ENDPOINT
        } else {
            CTL_CONSUMER_ENDPOINT
        }) != 0
    }

    fn wait_endpoint_ready(&self, producer: bool, deadline_ns: u64) -> Result<(), String> {
        while !self.endpoint_ready(producer) {
            if self.abort() {
                return Err("supervisor requested abort".into());
            }
            if now_ns() > deadline_ns {
                return Err("peer endpoint did not become ready".into());
            }
            std::thread::yield_now();
        }
        Ok(())
    }

    fn mark_ready(&self, producer: bool) {
        self.store(
            if producer {
                CTL_PRODUCER_READY
            } else {
                CTL_CONSUMER_READY
            },
            1,
            Ordering::Release,
        );
    }

    fn wait_start(&self, deadline_ns: u64) -> Result<(), String> {
        let mut checks = 0u32;
        while self.load(CTL_START) == 0 {
            wait_spin(self, deadline_ns, "start barrier", &mut checks)?;
        }
        Ok(())
    }

    fn mark_worker_start(&self, producer: bool, value: u64) {
        self.store(
            if producer {
                CTL_PRODUCER_START_NS
            } else {
                CTL_CONSUMER_START_NS
            },
            value,
            Ordering::Release,
        );
    }

    fn mark_done(&self, producer: bool, value: u64) {
        self.store(
            if producer {
                CTL_PRODUCER_DONE_NS
            } else {
                CTL_CONSUMER_DONE_NS
            },
            value,
            Ordering::Release,
        );
    }

    fn set_error(&self, producer: bool, message: &str) {
        let text_base = if producer {
            CTL_PRODUCER_ERROR_TEXT
        } else {
            CTL_CONSUMER_ERROR_TEXT
        };
        // SAFETY: `text_base` names one of the two fixed eight-word
        // error-text areas inside the mapped control header, so the 64-byte
        // range stays inside the mapping.  Each endpoint has exactly one
        // writer, so the mutable slice does not alias another live reference.
        let text = unsafe {
            std::slice::from_raw_parts_mut(self.base.add(text_base).cast::<u8>(), ERROR_TEXT_BYTES)
        };
        text.fill(0);
        let bytes = message.as_bytes();
        let length = bytes.len().min(ERROR_TEXT_BYTES - 1);
        text[..length].copy_from_slice(&bytes[..length]);
        fence(Ordering::SeqCst);
        self.store(
            if producer {
                CTL_PRODUCER_ERROR
            } else {
                CTL_CONSUMER_ERROR
            },
            1,
            Ordering::Release,
        );
    }

    fn abort(&self) -> bool {
        self.load(CTL_ABORT) != 0
    }

    fn supervisor_pid(&self) -> u64 {
        self.load(CTL_SUPERVISOR_PID)
    }
}

impl Drop for Control {
    fn drop(&mut self) {
        if !self.base.is_null() {
            // SAFETY: `base` is the non-null pointer returned by `mmap` for
            // exactly `bytes` bytes, and `Drop` runs once, so the mapping is
            // still live and is unmapped at most once.
            unsafe { libc::munmap(self.base.cast::<libc::c_void>(), self.bytes) };
            self.base = ptr::null_mut();
        }
    }
}

// Benchmark codegen: the timed loop was measured with this forced inlining,
// and a heuristic hint changes the generated code under test.
#[allow(clippy::inline_always)]
#[inline(always)]
fn spin_pause() {
    #[cfg(target_arch = "aarch64")]
    // SAFETY: `yield` has no operands, reads and writes no memory, and is
    // valid on every AArch64 target.
    unsafe {
        core::arch::asm!("yield", options(nostack, preserves_flags));
    }
    #[cfg(target_arch = "x86_64")]
    // SAFETY: `pause` has no operands, reads and writes no memory, and is
    // valid on every x86-64 target.
    unsafe {
        core::arch::asm!("pause", options(nostack, preserves_flags));
    }
    #[cfg(not(any(target_arch = "aarch64", target_arch = "x86_64")))]
    std::hint::spin_loop();
}

fn now_ns() -> u64 {
    // SAFETY: `libc::timespec` is a plain C struct; an all-zero bit pattern is
    // a valid value.
    let mut ts: libc::timespec = unsafe { std::mem::zeroed() };
    // SAFETY: `CLOCK_MONOTONIC` is a valid clock id and `ts` is a live,
    // writable `timespec` for the duration of the call.
    if unsafe { libc::clock_gettime(libc::CLOCK_MONOTONIC, &mut ts) } != 0 {
        return 0;
    }
    u64::try_from(ts.tv_sec).expect("monotonic seconds are non-negative") * 1_000_000_000
        + u64::try_from(ts.tv_nsec).expect("monotonic nanoseconds are non-negative")
}

/*
 * Liveness sampling cadence, matched with the C++ worker. Abort is checked on
 * every call; the clock and getppid syscalls run every 256th call. Both
 * measured send loops make one sampled check per chunk attempt, so neither
 * side pays a syscall per chunk on its own. At the runner's deadlines this
 * still notices a killed supervisor or an expired deadline well before the
 * transfer deadline.
 */
const LIVENESS_CHECK_INTERVAL: u32 = 256;

fn worker_alive(
    control: &Control,
    deadline_ns: u64,
    what: &str,
    checks: &mut u32,
) -> Result<(), String> {
    let sampled = *checks % LIVENESS_CHECK_INTERVAL == 0;
    *checks = checks.wrapping_add(1);
    if control.abort() {
        return Err("supervisor requested abort".into());
    }
    if !sampled {
        return Ok(());
    }
    if now_ns() > deadline_ns {
        return Err(format!("{what} deadline exceeded"));
    }
    let expected = control.supervisor_pid();
    // SAFETY: `getppid` takes no arguments and cannot violate memory safety.
    let parent = u64::try_from(unsafe { libc::getppid() }).expect("parent pid is non-negative");
    if (expected != 0 && parent != expected) || (expected == 0 && parent == 1) {
        return Err("supervisor exited".into());
    }
    Ok(())
}

fn wait_spin(
    control: &Control,
    deadline_ns: u64,
    what: &str,
    checks: &mut u32,
) -> Result<(), String> {
    worker_alive(control, deadline_ns, what, checks)?;
    spin_pause();
    Ok(())
}

/* ----------------------------- stats ------------------------------ */

struct Histogram {
    samples: Vec<u64>,
    observed: u64,
    maximum: u64,
    rng: u64,
    max_samples: usize,
}

impl Histogram {
    fn new() -> Self {
        Self {
            samples: Vec::new(),
            observed: 0,
            maximum: 0,
            rng: 0x9e37_79b9_7f4a_7c15,
            max_samples: 4_000_000,
        }
    }

    fn add(&mut self, value: u64) {
        self.observed += 1;
        self.maximum = self.maximum.max(value);
        if self.samples.len() < self.max_samples {
            self.samples.push(value);
            return;
        }
        self.rng ^= self.rng << 13;
        self.rng ^= self.rng >> 7;
        self.rng ^= self.rng << 17;
        let index = self.rng % self.observed;
        if index < self.max_samples as u64 {
            self.samples[as_usize(index)] = value;
        }
    }

    fn max(&self) -> u64 {
        self.maximum
    }

    // `samples` is capped at 4,000,000, so the length-to-f64 conversion is
    // exact.  `fraction` is in [0, 1]; multiplying it by the last index can
    // produce a fractional value, and the cast intentionally floors the rank
    // rather than claiming an exact conversion.
    #[allow(
        clippy::cast_precision_loss,
        clippy::cast_possible_truncation,
        clippy::cast_sign_loss
    )]
    fn percentile(&self, fraction: f64) -> u64 {
        if self.samples.is_empty() {
            return 0;
        }
        let mut sorted = self.samples.clone();
        sorted.sort_unstable();
        let index = (fraction * (sorted.len() - 1) as f64) as usize;
        sorted[index.min(sorted.len() - 1)]
    }

    fn reported_p99(&self) -> u64 {
        if self.observed >= 1000 {
            self.percentile(0.99)
        } else {
            self.max()
        }
    }
}

struct Stats {
    measured: bool,
    start_ns: u64,
    done_ns: u64,
    sent: u64,
    received: u64,
    acked: u64,
    payload_bytes: u64,
    touch: u64,
    missing_timestamps: u64,
    cpu_ns: u64,
    rss_bytes: u64,
    fill: Histogram,
    hash: Histogram,
    send: Histogram,
    receive: Histogram,
    validate: Histogram,
    payload_check: Histogram,
    latency: Histogram,
    validated_latency: Histogram,
    transport_config: String,
    error: String,
}

impl Stats {
    fn new() -> Self {
        Self {
            measured: false,
            start_ns: 0,
            done_ns: 0,
            sent: 0,
            received: 0,
            acked: 0,
            payload_bytes: 0,
            touch: 0,
            missing_timestamps: 0,
            cpu_ns: 0,
            rss_bytes: 0,
            fill: Histogram::new(),
            hash: Histogram::new(),
            send: Histogram::new(),
            receive: Histogram::new(),
            validate: Histogram::new(),
            payload_check: Histogram::new(),
            latency: Histogram::new(),
            validated_latency: Histogram::new(),
            transport_config: String::new(),
            error: String::new(),
        }
    }

    fn write(&self, path: &str, producer: bool) -> Result<(), String> {
        let mut out = String::new();
        let role = if producer { "producer" } else { "consumer" };
        writeln!(out, "role={role}").unwrap();
        writeln!(out, "measured={}", i32::from(self.measured)).unwrap();
        writeln!(out, "start_ns={}", self.start_ns).unwrap();
        writeln!(out, "done_ns={}", self.done_ns).unwrap();
        writeln!(out, "sent={}", self.sent).unwrap();
        writeln!(out, "received={}", self.received).unwrap();
        writeln!(out, "acked={}", self.acked).unwrap();
        writeln!(out, "payload_bytes={}", self.payload_bytes).unwrap();
        writeln!(out, "touch={}", self.touch).unwrap();
        writeln!(out, "missing_timestamps={}", self.missing_timestamps).unwrap();
        writeln!(out, "cpu_ns={}", self.cpu_ns).unwrap();
        writeln!(out, "rss_bytes={}", self.rss_bytes).unwrap();
        writeln!(out, "transport_config={}", self.transport_config).unwrap();
        writeln!(out, "error={}", escape(&self.error)).unwrap();
        let mut summary = |name: &str, values: &Histogram| {
            writeln!(out, "{name}_p50_ns={}", values.percentile(0.50)).unwrap();
            writeln!(out, "{name}_p99_ns={}", values.reported_p99()).unwrap();
            writeln!(out, "{name}_max_ns={}", values.max()).unwrap();
            writeln!(out, "{name}_samples={}", values.observed).unwrap();
            writeln!(out, "{name}_retained={}", values.samples.len()).unwrap();
        };
        summary("fill", &self.fill);
        summary("hash", &self.hash);
        summary("send", &self.send);
        summary("receive", &self.receive);
        summary("validate", &self.validate);
        summary("payload_check", &self.payload_check);
        summary("latency", &self.latency);
        summary("validated_latency", &self.validated_latency);
        fs::write(path, out).map_err(|error| format!("write stats: {error}"))?;

        let mut samples = String::new();
        let mut section = |name: &str, values: &Histogram| {
            writeln!(samples, "[{name}_ns]").unwrap();
            for value in &values.samples {
                writeln!(samples, "{value}").unwrap();
            }
        };
        section("fill", &self.fill);
        section("hash", &self.hash);
        section("send", &self.send);
        section("receive", &self.receive);
        section("validate", &self.validate);
        section("payload_check", &self.payload_check);
        section("latency", &self.latency);
        section("validated_latency", &self.validated_latency);
        fs::write(format!("{path}.samples"), samples)
            .map_err(|error| format!("write samples: {error}"))?;
        Ok(())
    }
}

fn escape(text: &str) -> String {
    let mut out = String::new();
    for byte in text.bytes() {
        match byte {
            b'\\' => out.push_str("\\\\"),
            b'\n' => out.push_str("\\n"),
            b'\r' => out.push_str("\\r"),
            b'\t' => out.push_str("\\t"),
            b'"' => out.push_str("\\\""),
            0x20..=0x7e => out.push(byte as char),
            _ => out.push('?'),
        }
    }
    out
}

fn usage() -> (u64, u64) {
    // SAFETY: `libc::rusage` is a plain C struct; an all-zero bit pattern is a
    // valid value.
    let mut info: libc::rusage = unsafe { std::mem::zeroed() };
    // SAFETY: `RUSAGE_SELF` is a valid `who` value and `info` is a live,
    // writable `rusage` for the duration of the call.
    if unsafe { libc::getrusage(libc::RUSAGE_SELF, &mut info) } != 0 {
        return (0, 0);
    }
    let time = |value: libc::timeval| {
        u64::try_from(value.tv_sec).expect("cpu seconds are non-negative") * 1_000_000_000
            + u64::try_from(value.tv_usec).expect("cpu microseconds are non-negative") * 1000
    };
    let cpu = time(info.ru_utime) + time(info.ru_stime);
    let max_rss = u64::try_from(info.ru_maxrss).expect("max rss is non-negative");
    let rss = if cfg!(target_os = "macos") {
        max_rss
    } else {
        max_rss * 1024
    };
    (cpu, rss)
}

/* ----------------------------- payload ---------------------------- */

fn put_u32(buf: &mut [u8], offset: usize, value: u32) {
    buf[offset..offset + 4].copy_from_slice(&value.to_le_bytes());
}

fn put_u64(buf: &mut [u8], offset: usize, value: u64) {
    buf[offset..offset + 8].copy_from_slice(&value.to_le_bytes());
}

fn get_u32(buf: &[u8], offset: usize) -> u32 {
    u32::from_le_bytes(buf[offset..offset + 4].try_into().unwrap())
}

fn get_u64(buf: &[u8], offset: usize) -> u64 {
    u64::from_le_bytes(buf[offset..offset + 8].try_into().unwrap())
}

fn hash_update(mut hash: u64, data: &[u8]) -> u64 {
    let mut i = 0;
    while i + 8 <= data.len() {
        hash = (hash ^ get_u64(data, i)).wrapping_mul(HASH_PRIME);
        i += 8;
    }
    while i < data.len() {
        hash = (hash ^ u64::from(data[i])).wrapping_mul(HASH_PRIME);
        i += 1;
    }
    hash
}

fn hash_byte(mut hash: u64, data: &[u8]) -> u64 {
    for value in data {
        hash = (hash ^ u64::from(*value)).wrapping_mul(HASH_PRIME);
    }
    hash
}

// Benchmark codegen: the document path was measured with this forced
// inlining, and a heuristic hint changes the generated code under test.
#[allow(clippy::inline_always)]
#[inline(always)]
fn document_fill(stream_id: u64, record: u64, out: &mut [u8; DOC_BYTES]) {
    let string_len = 32 + record.wrapping_rem(193);
    let map_count = 8 + record.wrapping_rem(25);
    let tree_nodes = 8u64 << as_u32(record.wrapping_rem(3));
    let graph_edges = 16 + record.wrapping_rem(49);

    /* Zero only the unused tails; every other byte is a field write below. */
    out[64 + as_usize(string_len)..320].fill(0);
    out[320 + as_usize(map_count * 16)..832].fill(0);
    out[832 + as_usize(tree_nodes * 24)..1600].fill(0);
    out[1600 + as_usize(graph_edges * 24)..3136].fill(0);

    put_u64(out, 0, DOC_MAGIC);
    put_u64(out, 8, record);
    put_u64(out, 16, stream_id);
    put_u32(out, 24, DOC_BYTES_U32);
    put_u32(out, 28, 0x1f);
    put_u32(out, 32, as_u32(string_len));
    put_u32(out, 36, as_u32(map_count));
    put_u32(out, 40, as_u32(tree_nodes));
    put_u32(out, 44, as_u32(graph_edges));
    put_u32(out, 48, 1);
    put_u32(out, 52, 0);
    put_u64(out, 56, 0);
    for j in 0..string_len {
        let byte = (stream_id >> ((j % 8) * 8)) & 0xff;
        let value = record
            .wrapping_mul(37)
            .wrapping_add(j.wrapping_mul(11))
            .wrapping_add(byte)
            % 95;
        out[64 + as_usize(j)] = as_u8(0x20 + value);
    }
    for k in 0..map_count {
        let key = record.wrapping_mul(VALUE_PRIME) ^ k.wrapping_mul(HASH_PRIME);
        let value = key ^ stream_id.wrapping_add(k);
        put_u64(out, 320 + as_usize(k * 16), key);
        put_u64(out, 320 + as_usize(k * 16) + 8, value);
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
        put_u64(out, 832 + as_usize(n * 24), parent);
        put_u64(out, 832 + as_usize(n * 24) + 8, value);
        put_u64(out, 832 + as_usize(n * 24) + 16, child_mask);
    }
    let mask = tree_nodes - 1;
    for e in 0..graph_edges {
        let source = record.wrapping_add(e.wrapping_mul(7)) & mask;
        let target = record.wrapping_add(e.wrapping_mul(13)).wrapping_add(1) & mask;
        let weight = stream_id ^ record.wrapping_mul(VALUE_PRIME) ^ e;
        put_u64(out, 1600 + as_usize(e * 24), source);
        put_u64(out, 1600 + as_usize(e * 24) + 8, target);
        put_u64(out, 1600 + as_usize(e * 24) + 16, weight);
    }
    for i in 0..960u64 {
        out[3136 + as_usize(i)] = as_u8(
            0x5au64
                .wrapping_add(record.wrapping_mul(31))
                .wrapping_add(i.wrapping_mul(17)),
        );
    }
}

fn document_fill_range(stream_id: u64, offset: u64, out: &mut [u8]) {
    let mut scratch = [0u8; DOC_BYTES];
    let mut done = 0usize;
    while done < out.len() {
        let global = offset + done as u64;
        let record = global / DOC_BYTES as u64;
        let within = as_usize(global % DOC_BYTES as u64);
        let take = (out.len() - done).min(DOC_BYTES - within);
        if within == 0 && take == DOC_BYTES {
            let full: &mut [u8; DOC_BYTES] = (&mut out[done..done + DOC_BYTES]).try_into().unwrap();
            document_fill(stream_id, record, full);
        } else {
            document_fill(stream_id, record, &mut scratch);
            out[done..done + take].copy_from_slice(&scratch[within..within + take]);
        }
        done += take;
    }
}

fn document_check_range(stream_id: u64, offset: u64, data: &[u8]) -> bool {
    let mut scratch = [0u8; DOC_BYTES];
    let mut done = 0usize;
    while done < data.len() {
        let global = offset + done as u64;
        let record = global / DOC_BYTES as u64;
        let within = as_usize(global % DOC_BYTES as u64);
        let take = (data.len() - done).min(DOC_BYTES - within);
        document_fill(stream_id, record, &mut scratch);
        if within == 0 && take == DOC_BYTES {
            if scratch[..] != data[done..done + DOC_BYTES] {
                return false;
            }
        } else if scratch[within..within + take] != data[done..done + take] {
            return false;
        }
        done += take;
    }
    true
}

#[derive(Clone, Copy)]
struct Geometry {
    total: u64,
    chunk: u64,
    count: u64,
    kind: u16,
}

fn make_geometry(total: u64, chunk: u64, kind: u16) -> Result<Geometry, String> {
    let width = match kind {
        KIND_ARRAY => 8,
        KIND_RECORDS => 32,
        KIND_DOCUMENT => 1,
        _ => return Err("unknown payload kind".into()),
    };
    if total == 0 {
        return Err("object size must be positive".into());
    }
    if chunk == 0 || chunk > MAX_CHUNK - HEADER_BYTES as u64 {
        return Err("invalid chunk size".into());
    }
    if width > 1 && (total % width != 0 || chunk % width != 0) {
        return Err("object or chunk is not aligned to the payload width".into());
    }
    let count = total / chunk + u64::from(total % chunk != 0);
    if count == 0 || count > MAX_CHUNKS {
        return Err("object needs too many chunks".into());
    }
    Ok(Geometry {
        total,
        chunk,
        count,
        kind,
    })
}

fn chunk_payload(geo: &Geometry, index: u64) -> u64 {
    let offset = index * geo.chunk;
    (geo.total - offset).min(geo.chunk)
}

fn fill_payload(kind: u16, stream_id: u64, offset: u64, data: &mut [u8]) -> bool {
    match kind {
        KIND_ARRAY => {
            if data.len() % 8 != 0 {
                return false;
            }
            for (i, word) in data.chunks_exact_mut(8).enumerate() {
                let index = (offset + (i * 8) as u64) / 8;
                put_u64(word, 0, stream_id ^ index.wrapping_mul(VALUE_PRIME));
            }
            true
        }
        KIND_RECORDS => {
            if data.len() % 32 != 0 {
                return false;
            }
            for (i, record) in data.chunks_exact_mut(32).enumerate() {
                let index = (offset + (i * 32) as u64) / 32;
                let value = index.wrapping_mul(VALUE_PRIME);
                put_u64(record, 0, index);
                put_u64(record, 8, value);
                put_u64(record, 16, stream_id);
                put_u64(record, 24, index ^ value);
            }
            true
        }
        KIND_DOCUMENT => {
            document_fill_range(stream_id, offset, data);
            true
        }
        _ => false,
    }
}

fn check_payload(kind: u16, stream_id: u64, offset: u64, data: &[u8]) -> bool {
    match kind {
        KIND_ARRAY => {
            if data.len() % 8 != 0 {
                return false;
            }
            let base = offset / 8;
            let mut diff = 0u64;
            let mut i = 0usize;
            while i + 32 <= data.len() {
                let index = base + (i as u64) / 8;
                diff |= get_u64(data, i) ^ (stream_id ^ index.wrapping_mul(VALUE_PRIME));
                diff |= get_u64(data, i + 8) ^ (stream_id ^ (index + 1).wrapping_mul(VALUE_PRIME));
                diff |= get_u64(data, i + 16) ^ (stream_id ^ (index + 2).wrapping_mul(VALUE_PRIME));
                diff |= get_u64(data, i + 24) ^ (stream_id ^ (index + 3).wrapping_mul(VALUE_PRIME));
                i += 32;
            }
            while i < data.len() {
                let index = base + (i as u64) / 8;
                diff |= get_u64(data, i) ^ (stream_id ^ index.wrapping_mul(VALUE_PRIME));
                i += 8;
            }
            diff == 0
        }
        KIND_RECORDS => {
            if data.len() % 32 != 0 {
                return false;
            }
            for (i, record) in data.chunks_exact(32).enumerate() {
                let index = (offset + (i * 32) as u64) / 32;
                let value = index.wrapping_mul(VALUE_PRIME);
                if get_u64(record, 0) != index
                    || get_u64(record, 8) != value
                    || get_u64(record, 16) != stream_id
                    || get_u64(record, 24) != (index ^ value)
                {
                    return false;
                }
            }
            true
        }
        KIND_DOCUMENT => document_check_range(stream_id, offset, data),
        _ => false,
    }
}

fn touch_payload(data: &[u8]) -> u64 {
    let mut sink = 0u64;
    let mut i = 0;
    while i + 8 <= data.len() {
        sink ^= get_u64(data, i);
        i += 8;
    }
    while i < data.len() {
        sink ^= u64::from(data[i]) << ((i % 8) * 8);
        i += 1;
    }
    sink
}

/* ----------------------------- frame ------------------------------ */

#[derive(Clone, Copy)]
struct Header {
    offset: u64,
    payload: u64,
    index: u32,
    checksum: u64,
}

fn write_header(
    buf: &mut [u8],
    stream_id: u64,
    total: u64,
    count: u64,
    kind: u16,
    last: bool,
    header: Header,
) {
    buf[..HEADER_BYTES].fill(0);
    put_u64(buf, 0, MAGIC);
    put_u32(buf, 8, VERSION);
    put_u32(buf, 12, HEADER_BYTES_U32);
    put_u64(buf, 16, stream_id);
    put_u64(buf, 24, total);
    put_u64(buf, 32, header.offset);
    put_u32(buf, 40, as_u32(header.payload));
    put_u32(buf, 44, header.index);
    put_u32(buf, 48, as_u32(count));
    buf[52] = as_u8(u64::from(kind));
    buf[54] = if last { as_u8(u64::from(FLAG_LAST)) } else { 0 };
    put_u64(buf, 56, header.checksum);
}

fn decode_header(buf: &[u8], stream_id: u64, geo: &Geometry) -> Option<Header> {
    if buf.len() < HEADER_BYTES
        || get_u64(buf, 0) != MAGIC
        || get_u32(buf, 8) != VERSION
        || get_u32(buf, 12) != HEADER_BYTES_U32
        || get_u64(buf, 16) != stream_id
        || get_u64(buf, 24) != geo.total
        || u64::from(get_u32(buf, 48)) != geo.count
        || u16::from(buf[52]) != geo.kind
        || buf[53] != 0
        || buf[55] != 0
        || buf[54] & !as_u8(u64::from(FLAG_LAST)) != 0
    {
        return None;
    }
    let offset = get_u64(buf, 32);
    let payload = u64::from(get_u32(buf, 40));
    let index = get_u32(buf, 44);
    let last = buf[54] & as_u8(u64::from(FLAG_LAST)) != 0;
    let checksum = get_u64(buf, 56);
    if u64::from(index) >= geo.count
        || offset != u64::from(index) * geo.chunk
        || offset >= geo.total
        || payload != chunk_payload(geo, u64::from(index))
        || last != (u64::from(index) + 1 == geo.count)
    {
        return None;
    }
    Some(Header {
        offset,
        payload,
        index,
        checksum,
    })
}

/* ---------------------------- transport --------------------------- */

fn create_service(node: &Node<Ipc>, name: &str, buffer: usize) -> Result<DataService, String> {
    let service_name = ServiceName::new(name).map_err(|error| format!("service name: {error}"))?;
    node.service_builder(&service_name)
        .publish_subscribe::<[u8]>()
        .max_publishers(1)
        .max_subscribers(1)
        .subscriber_max_buffer_size(buffer.max(2))
        .history_size(0)
        .enable_safe_overflow(false)
        .open_or_create()
        .map_err(|error| format!("open service {name}: {error}"))
}

struct Iceoryx {
    _node: Node<Ipc>,
    data: DataService,
    ack: DataService,
    publisher: Option<DataPublisher>,
    subscriber: Option<DataSubscriber>,
    ack_publisher: Option<DataPublisher>,
    ack_subscriber: Option<DataSubscriber>,
    geometry: IceoryxGeometry,
}

/* Data-service values from the opened service and the publisher settings, not
 * inferred from the mpmc ring formula. */
struct IceoryxGeometry {
    loan_capacity: usize,
    subscriber_slots: usize,
    pool_slots: usize,
    initial_slice_bytes: usize,
}

struct SendMetrics {
    checksum: u64,
    delivered: bool,
    fill_ns: u64,
    hash_ns: u64,
    send_ns: u64,
}

struct SendRequest<'a> {
    control: &'a Control,
    config: &'a Config,
    geo: &'a Geometry,
    stream_id: u64,
    index: u64,
    hash: u64,
    deadline_ns: u64,
    checks: &'a mut u32,
}

impl Iceoryx {
    fn open(config: &Config) -> Result<Self, String> {
        let node = NodeBuilder::new()
            .create::<Ipc>()
            .map_err(|error| format!("node: {error}"))?;
        let data = create_service(&node, &config.data_name, as_usize(config.window))?;
        let ack = create_service(&node, &config.ack_name, as_usize(config.window.max(16)))?;
        let loan_capacity = as_usize(config.window + 1);
        let initial_slice_bytes = as_usize(config.chunk + HEADER_BYTES as u64);
        let static_config = data.static_config();
        let subscriber_slots = static_config.subscriber_max_buffer_size();
        let pool_slots = static_config.max_subscribers()
            * (static_config.subscriber_max_buffer_size()
                + static_config.subscriber_max_borrowed_samples())
            + static_config.history_size()
            + loan_capacity;
        let mut transport = Self {
            _node: node,
            data,
            ack,
            publisher: None,
            subscriber: None,
            ack_publisher: None,
            ack_subscriber: None,
            geometry: IceoryxGeometry {
                loan_capacity,
                subscriber_slots,
                pool_slots,
                initial_slice_bytes,
            },
        };
        if config.producer {
            let publisher = transport
                .data
                .publisher_builder()
                .initial_max_slice_len(as_usize(config.chunk + HEADER_BYTES as u64))
                .max_loaned_samples(as_usize(config.window + 1))
                .backpressure_strategy(BackpressureStrategy::RetryUntilDelivered)
                .create()
                .map_err(|error| format!("data publisher: {error}"))?;
            let subscriber = transport
                .ack
                .subscriber_builder()
                .buffer_size(as_usize(config.window.max(16)))
                .create()
                .map_err(|error| format!("ack subscriber: {error}"))?;
            transport.publisher = Some(publisher);
            transport.ack_subscriber = Some(subscriber);
        } else {
            let subscriber = transport
                .data
                .subscriber_builder()
                .buffer_size(as_usize(config.window))
                .create()
                .map_err(|error| format!("data subscriber: {error}"))?;
            let publisher = transport
                .ack
                .publisher_builder()
                .initial_max_slice_len(8)
                .max_loaned_samples(64)
                .backpressure_strategy(BackpressureStrategy::RetryUntilDelivered)
                .create()
                .map_err(|error| format!("ack publisher: {error}"))?;
            transport.subscriber = Some(subscriber);
            transport.ack_publisher = Some(publisher);
        }
        Ok(transport)
    }

    fn config_json(&self, config: &Config) -> String {
        format!(
            "{{\"service\":\"{}\",\"ack_service\":\"{}\",\"slots\":{},\
             \"subscriber_slots\":{},\"pool_slots\":{},\
             \"initial_slice_bytes\":{},\"first_touch\":\"{}\",\
             \"page_coverage\":\"not_asserted\"}}",
            escape(&config.data_name),
            escape(&config.ack_name),
            self.geometry.loan_capacity,
            self.geometry.subscriber_slots,
            self.geometry.pool_slots,
            self.geometry.initial_slice_bytes,
            escape(&config.first_touch),
        )
    }

    fn send_chunk(&self, request: SendRequest<'_>) -> Result<SendMetrics, String> {
        let SendRequest {
            control,
            config,
            geo,
            stream_id,
            index,
            hash,
            deadline_ns,
            checks,
        } = request;
        let publisher = self
            .publisher
            .as_ref()
            .ok_or_else(|| "publisher is not open".to_string())?;
        let payload = chunk_payload(geo, index);
        let framed = HEADER_BYTES + as_usize(payload);
        let offset = index * geo.chunk;
        loop {
            worker_alive(control, deadline_ns, "producer send", checks)?;
            let call_start = now_ns();
            let mut sample = match publisher.loan_slice_uninit(framed) {
                Ok(sample) => sample,
                Err(LoanError::OutOfMemory | LoanError::ExceedsMaxLoans) => {
                    spin_pause();
                    continue;
                }
                Err(error) => return Err(format!("data loan: {error}")),
            };
            let dst = sample.payload_mut().as_mut_ptr().cast::<u8>();
            /* The loan is uninitialized. Initialize every byte before forming
             * a u8 slice; otherwise from_raw_parts_mut over uninitialized
             * memory is undefined behavior. */
            // SAFETY: `dst` points to the loan's uninitialized payload, which
            // is exactly `framed` bytes (`HEADER_BYTES + payload`), so the
            // zeroing covers the whole loan.
            unsafe { std::ptr::write_bytes(dst, 0, framed) };
            // SAFETY: the write above initialized all `framed` bytes; `dst` is
            // the loan's exclusively owned payload, so the mutable slice does
            // not alias another reference while it is used.
            let buffer = unsafe { std::slice::from_raw_parts_mut(dst, framed) };
            let fill_start = now_ns();
            if !fill_payload(geo.kind, stream_id, offset, &mut buffer[HEADER_BYTES..]) {
                return Err("payload fill rejected the chunk geometry".into());
            }
            let fill_done = now_ns();
            let checksum = if config.track == "object" {
                hash_update(hash, &buffer[HEADER_BYTES..])
            } else {
                0
            };
            let hash_done = now_ns();
            write_header(
                &mut buffer[..HEADER_BYTES],
                stream_id,
                geo.total,
                geo.count,
                geo.kind,
                index + 1 == geo.count,
                Header {
                    offset,
                    payload,
                    index: as_u32(index),
                    checksum,
                },
            );
            control.store_published(index, hash_done);
            // SAFETY: every byte of the `framed`-byte loan was initialized
            // above, and `framed` is the loan's full length.
            let sample = unsafe { sample.assume_init() };
            let send_start = now_ns();
            let recipients = match sample.send() {
                Ok(recipients) => recipients,
                Err(SendError::LoanError(LoanError::OutOfMemory | LoanError::ExceedsMaxLoans)) => {
                    spin_pause();
                    continue;
                }
                Err(error) => return Err(format!("publish: {error}")),
            };
            let send_end = now_ns();
            let overhead = (fill_done - fill_start) + (hash_done - fill_done);
            let total = send_end - call_start;
            let send_ns = total.saturating_sub(overhead);
            let _ = send_start;
            if recipients == 1 {
                return Ok(SendMetrics {
                    checksum,
                    delivered: true,
                    fill_ns: fill_done - fill_start,
                    hash_ns: hash_done - fill_done,
                    send_ns,
                });
            }
            if recipients > 1 {
                return Err(format!("data publish reached {recipients} subscribers"));
            }
            /* Zero recipients means the subscriber is not connected yet. */
        }
    }

    fn receive_chunk(&self) -> Result<Option<DataSample>, String> {
        self.subscriber
            .as_ref()
            .ok_or_else(|| "subscriber is not open".to_string())?
            .receive()
            .map_err(|error| format!("receive: {error}"))
    }

    fn send_ack(
        &self,
        control: &Control,
        count: u64,
        deadline_ns: u64,
        checks: &mut u32,
    ) -> Result<(), String> {
        let publisher = self
            .ack_publisher
            .as_ref()
            .ok_or_else(|| "ack publisher is not open".to_string())?;
        loop {
            let mut sample = match publisher.loan_slice_uninit(8) {
                Ok(sample) => sample,
                Err(LoanError::OutOfMemory | LoanError::ExceedsMaxLoans) => {
                    wait_spin(control, deadline_ns, "consumer ack", checks)?;
                    continue;
                }
                Err(error) => return Err(format!("ack loan: {error}")),
            };
            let dst = sample.payload_mut().as_mut_ptr().cast::<u8>();
            // SAFETY: `dst` points to the loan's uninitialized eight-byte
            // payload and the source is an eight-byte array, so the copy
            // initializes the whole loan without overlap.
            unsafe {
                ptr::copy_nonoverlapping(count.to_le_bytes().as_ptr(), dst, 8);
            }
            // SAFETY: the copy above initialized all eight bytes of the loan.
            let sample = unsafe { sample.assume_init() };
            match sample.send() {
                Ok(1) => return Ok(()),
                Ok(0)
                | Err(SendError::LoanError(LoanError::OutOfMemory | LoanError::ExceedsMaxLoans)) => {
                    wait_spin(control, deadline_ns, "consumer ack", checks)?;
                }
                Ok(other) => return Err(format!("ack reached {other} subscribers")),
                Err(error) => return Err(format!("ack publish: {error}")),
            }
        }
    }

    fn poll_ack(&self) -> Result<Option<u64>, String> {
        let subscriber = self
            .ack_subscriber
            .as_ref()
            .ok_or_else(|| "ack subscriber is not open".to_string())?;
        match subscriber
            .receive()
            .map_err(|error| format!("ack receive: {error}"))?
        {
            Some(sample) => {
                let payload = sample.payload();
                if payload.len() != 8 {
                    return Err("ack has the wrong size".into());
                }
                Ok(Some(u64::from_le_bytes(payload.try_into().unwrap())))
            }
            None => Ok(None),
        }
    }
}

/* ----------------------------- streams ---------------------------- */

struct AckState<'a> {
    acked: &'a mut u64,
    sent: u64,
    blocking: bool,
    deadline_ns: &'a mut u64,
    timeout_ms: u64,
    checks: &'a mut u32,
}

fn poll_acks(transport: &Iceoryx, control: &Control, state: AckState<'_>) -> Result<(), String> {
    let AckState {
        acked,
        sent,
        blocking,
        deadline_ns,
        timeout_ms,
        checks,
    } = state;
    loop {
        if let Some(count) = transport.poll_ack()? {
            if count == 0 {
                return Err("zero ack".into());
            }
            if count <= *acked {
                worker_alive(control, *deadline_ns, "producer ack", checks)?;
                continue;
            }
            if count > sent {
                return Err("ack received for an unsent chunk".into());
            }
            if count != *acked + 1 {
                return Err("ack gap".into());
            }
            *acked = count;
            *deadline_ns = now_ns() + timeout_ms * 1_000_000;
            if !blocking {
                continue;
            }
            return Ok(());
        }
        if !blocking {
            return Ok(());
        }
        wait_spin(control, *deadline_ns, "producer credit wait", checks)?;
    }
}

fn run_producer(
    transport: &Iceoryx,
    control: &Control,
    config: &Config,
    geo: &Geometry,
    stream_id: u64,
    measured: bool,
    stats: &mut Stats,
) -> Result<(), String> {
    let mut sent = 0u64;
    let mut acked = 0u64;
    let mut hash = HASH_OFFSET;
    let mut checks = 0u32;
    let mut deadline = now_ns() + config.deadline_ms * 1_000_000;
    while sent < geo.count {
        while sent.saturating_sub(acked) >= config.window {
            poll_acks(
                transport,
                control,
                AckState {
                    acked: &mut acked,
                    sent,
                    blocking: true,
                    deadline_ns: &mut deadline,
                    timeout_ms: config.deadline_ms,
                    checks: &mut checks,
                },
            )?;
        }
        let metrics = transport.send_chunk(SendRequest {
            control,
            config,
            geo,
            stream_id,
            index: sent,
            hash,
            deadline_ns: deadline,
            checks: &mut checks,
        })?;
        if metrics.delivered {
            hash = if config.track == "object" {
                metrics.checksum
            } else {
                hash
            };
            sent += 1;
            if measured {
                stats.fill.add(metrics.fill_ns);
                stats.hash.add(metrics.hash_ns);
                stats.send.add(metrics.send_ns);
                stats.sent = sent;
            }
        }
        poll_acks(
            transport,
            control,
            AckState {
                acked: &mut acked,
                sent,
                blocking: false,
                deadline_ns: &mut deadline,
                timeout_ms: config.deadline_ms,
                checks: &mut checks,
            },
        )?;
    }
    while acked < geo.count {
        poll_acks(
            transport,
            control,
            AckState {
                acked: &mut acked,
                sent,
                blocking: true,
                deadline_ns: &mut deadline,
                timeout_ms: config.deadline_ms,
                checks: &mut checks,
            },
        )?;
    }
    if measured {
        stats.acked = acked;
    }
    Ok(())
}

fn run_consumer(
    transport: &Iceoryx,
    control: &Control,
    config: &Config,
    geo: &Geometry,
    stream_id: u64,
    measured: bool,
    stats: &mut Stats,
) -> Result<(), String> {
    let mut received = 0u64;
    let mut hash = HASH_OFFSET;
    let mut touch = 0u64;
    let mut checks = 0u32;
    let mut deadline = now_ns() + config.deadline_ms * 1_000_000;
    while received < geo.count {
        let receive_start = now_ns();
        let Some(sample) = transport.receive_chunk()? else {
            wait_spin(control, deadline, "consumer receive", &mut checks)?;
            continue;
        };
        let receive_ns = now_ns() - receive_start;
        let received_at = now_ns();
        let payload = sample.payload();
        let header = decode_header(payload, stream_id, geo)
            .ok_or_else(|| "invalid chunk header".to_string())?;
        if payload.len() != HEADER_BYTES + as_usize(header.payload) {
            return Err("framed chunk size mismatch".into());
        }
        if u64::from(header.index) != received {
            return Err("chunk is out of order".into());
        }
        if config.track == "transport" && header.checksum != 0 {
            return Err("transport chunk carries a nonzero checksum".into());
        }
        let validate_start = now_ns();
        let mut hash_ns = 0;
        let payload_check_ns;
        if config.track == "object" {
            let hash_start = now_ns();
            hash = hash_update(
                hash,
                &payload[HEADER_BYTES..HEADER_BYTES + as_usize(header.payload)],
            );
            hash_ns = now_ns() - hash_start;
            if hash != header.checksum {
                return Err("cumulative checksum mismatch".into());
            }
            let check_start = now_ns();
            let valid = check_payload(
                geo.kind,
                stream_id,
                header.offset,
                &payload[HEADER_BYTES..HEADER_BYTES + as_usize(header.payload)],
            );
            payload_check_ns = now_ns() - check_start;
            if !valid {
                return Err("payload validation failed".into());
            }
        } else {
            let check_start = now_ns();
            touch ^= touch_payload(&payload[HEADER_BYTES..HEADER_BYTES + as_usize(header.payload)]);
            payload_check_ns = now_ns() - check_start;
        }
        let validate_end = now_ns();
        let validate_ns = validate_end - validate_start;
        let published = control.load_published(received);
        if published != 0 && received_at >= published {
            if measured {
                stats.latency.add(received_at - published);
                if validate_end >= published {
                    stats.validated_latency.add(validate_end - published);
                }
            }
        } else if measured {
            stats.missing_timestamps += 1;
        }
        drop(sample);
        if measured && received + 1 == geo.count {
            stats.done_ns = now_ns();
        }
        transport.send_ack(control, received + 1, deadline, &mut checks)?;
        if measured {
            stats.receive.add(receive_ns);
            stats.hash.add(hash_ns);
            stats.validate.add(validate_ns);
            stats.payload_check.add(payload_check_ns);
            stats.received = received + 1;
            stats.payload_bytes += header.payload;
        }
        received += 1;
        deadline = now_ns() + config.deadline_ms * 1_000_000;
    }
    control.store(CTL_TOUCH, touch, Ordering::Relaxed);
    Ok(())
}

/* ----------------------------- worker ----------------------------- */

fn open_transport(config: &Config, control: &Control) -> Result<Iceoryx, String> {
    Iceoryx::open(config).map_err(|error| {
        control.set_error(config.producer, &error);
        error
    })
}

fn run_worker(config: &Config) -> Result<(), String> {
    let geo = make_geometry(config.bytes, config.chunk, config.kind)?;
    if config.window == 0 || config.window > 64 {
        return Err("invalid credit window".into());
    }
    let control = Control::open(&config.control_name, geo.count, config.window)?;
    let transport = open_transport(config, &control)?;
    let mut stats = Stats::new();
    stats.transport_config = transport.config_json(config);
    let deadline = now_ns() + config.deadline_ms * 1_000_000;

    control.mark_endpoint_ready(config.producer);
    if let Err(error) = control.wait_endpoint_ready(!config.producer, deadline) {
        control.set_error(config.producer, &error);
        return Err(error);
    }

    if config.warmup_bytes != 0 {
        let warm = make_geometry(config.warmup_bytes, config.chunk, config.kind)?;
        let result = if config.producer {
            run_producer(
                &transport,
                &control,
                config,
                &warm,
                config.warmup_stream_id,
                false,
                &mut stats,
            )
        } else {
            run_consumer(
                &transport,
                &control,
                config,
                &warm,
                config.warmup_stream_id,
                false,
                &mut stats,
            )
        };
        if let Err(error) = result {
            control.set_error(config.producer, &error);
            let _ = stats.write(&config.stats_path, config.producer);
            return Err(error);
        }
    }

    control.mark_ready(config.producer);
    if let Err(error) = control.wait_start(deadline) {
        control.set_error(config.producer, &error);
        return Err(error);
    }
    let start = now_ns();
    control.mark_worker_start(config.producer, start);
    let (cpu_start, _) = usage();
    stats.measured = true;
    stats.start_ns = start;

    let result = if config.producer {
        run_producer(
            &transport,
            &control,
            config,
            &geo,
            config.stream_id,
            true,
            &mut stats,
        )
    } else {
        run_consumer(
            &transport,
            &control,
            config,
            &geo,
            config.stream_id,
            true,
            &mut stats,
        )
    };
    if stats.done_ns == 0 {
        stats.done_ns = now_ns();
    }
    let (cpu_end, rss) = usage();
    stats.cpu_ns = cpu_end.saturating_sub(cpu_start);
    stats.rss_bytes = rss;

    if let Err(error) = result {
        stats.error.clone_from(&error);
        control.set_error(config.producer, &error);
        let _ = stats.write(&config.stats_path, config.producer);
        return Err(error);
    }

    if config.producer {
        control.store(CTL_PRODUCER_ACKS, stats.acked, Ordering::Release);
    } else {
        control.store(CTL_CONSUMER_ACKS, stats.received, Ordering::Release);
        control.store(CTL_COMPLETED_CHUNKS, stats.received, Ordering::Release);
        control.store(CTL_VALIDATED_BYTES, stats.payload_bytes, Ordering::Release);
    }
    control.mark_done(config.producer, stats.done_ns);
    stats.write(&config.stats_path, config.producer)?;
    Ok(())
}

fn document_conformance() -> bool {
    let cases: [(u64, u64, usize, usize, u64, bool); 11] = [
        (0x0123_4567_89ab_cdef, 0, 0, DOC_BYTES, 0, false),
        (0x0123_4567_89ab_cdef, 1, 0, DOC_BYTES, 0, false),
        (0x0123_4567_89ab_cdef, 2, 0, DOC_BYTES, 0, false),
        (
            0x0123_4567_89ab_cdef,
            (1u64 << 32) + 3,
            0,
            DOC_BYTES,
            0,
            false,
        ),
        (0xfedc_ba98_7654_3210, u64::MAX, 0, DOC_BYTES, 0, false),
        (0x0123_4567_89ab_cdef, 709_274, 0, DOC_BYTES, 0, false),
        (0xffff_ffff_ffff_fffd, 0, 0, DOC_BYTES, 0, false),
        (0x0123_4567_89ab_cdef, 1, 1000, 1000, 0, false),
        (0x0123_4567_89ab_cdef, 2, 0, 32, 0, false),
        (0xfedc_ba98_7654_3210, 3, 0, 13, 0, false),
        (0x0123_4567_89ab_cdef, 0, 0, 5000, 4_294_996_091, true),
    ];
    let mut record = [0u8; DOC_BYTES];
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
    let mut first = [0u8; DOC_BYTES];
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

fn main() {
    if !document_conformance() {
        eprintln!("large_compare_iceoryx2: document conformance failed");
        std::process::exit(1);
    }
    let args: Vec<String> = std::env::args().collect();
    let mut path = None;
    let mut index = 1;
    while index < args.len() {
        if args[index] == "--config" && index + 1 < args.len() {
            path = Some(args[index + 1].clone());
            index += 2;
        } else if args[index] == "--help" || args[index] == "-h" {
            println!("usage: large_compare_iceoryx2 --config PATH");
            return;
        } else {
            eprintln!("large_compare_iceoryx2: unknown argument {}", args[index]);
            std::process::exit(2);
        }
    }
    let Some(path) = path else {
        eprintln!("large_compare_iceoryx2: --config is required");
        std::process::exit(2);
    };
    let config = match read_config(&path) {
        Ok(config) => config,
        Err(error) => {
            eprintln!("large_compare_iceoryx2: {error}");
            std::process::exit(1);
        }
    };
    if let Err(error) = run_worker(&config) {
        eprintln!("large_compare_iceoryx2: {error}");
        std::process::exit(1);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn document_goldens_match() {
        assert!(document_conformance());
    }

    #[test]
    fn array_offsets_and_corruption() {
        for offset in [8u64, 16, 24] {
            for length in [32usize, 40, 48, 56] {
                let mut data = [0u8; 64];
                assert!(fill_payload(
                    KIND_ARRAY,
                    0x0123_4567_89ab_cdef,
                    offset,
                    &mut data[..length]
                ));
                assert!(check_payload(
                    KIND_ARRAY,
                    0x0123_4567_89ab_cdef,
                    offset,
                    &data[..length]
                ));
                for position in [0usize, (length / 2) & !7, length - 8] {
                    data[position] ^= 1;
                    assert!(!check_payload(
                        KIND_ARRAY,
                        0x0123_4567_89ab_cdef,
                        offset,
                        &data[..length]
                    ));
                    data[position] ^= 1;
                }
            }
        }
    }
}
