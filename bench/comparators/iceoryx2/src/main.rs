// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0
// The contents of this file are subject to the Common Public Attribution
// License Version 1.0 (the "License"); you may not use this file except in
// compliance with the License. You may obtain a copy of the License at
// https://opensource.org/license/cpal-1-0.
// The Original Code is mpmc-lean. The Initial Developer is Mohammad Mahdi
// Abdollahpour. See LICENSE and NOTICE.
//
// iceoryx2 0.10.1 comparator.
//
// This deliberately uses only the loan / publish-subscribe API: 1P1C,
// lossless (BackpressureStrategy::RetryUntilDelivered), one subscriber.
// iceoryx2 is fan-out/SPSC at 1P1C and has no competing-consumer mode, so
// there is no 4P4C iceoryx2 row in the results.
//
// The orchestrator re-executes this binary for each participant so the
// publisher and subscriber are separate processes, matching the channel
// benchmark.  Payloads are written through `payload_mut()` (no extra copy)
// and every body byte is compared on receive.

use iceoryx2::prelude::*;
use std::env;
use std::error::Error;
use std::io::Write;
use std::os::fd::AsRawFd;
use std::process::{Child, ChildStdout, Command, Stdio};
use std::time::{Duration, Instant};

const HEADER: usize = 16;
const TAG: u32 = 0x4d50_4d43;

/* Match the mpmc harness's best-effort macOS placement so the comparison
 * does not depend on which side happened to land on a performance core. */
fn apply_placement() {
    #[cfg(target_os = "macos")]
    // SAFETY: the call only changes the calling thread's QoS class; both
    // arguments are valid by-value enum and integer arguments, and no memory
    // is accessed.
    unsafe {
        libc::pthread_set_qos_class_self_np(libc::qos_class_t::QOS_CLASS_USER_INTERACTIVE, 0);
    }
}

struct Options {
    mode: String,
    role: String,
    payload: usize,
    count: u64,
    batch: u64,
    batches: u64,
    warmup_batches: u64,
    service: String,
    ack_service: String,
    buffer: usize,
}

fn parse_options() -> Result<Options, Box<dyn Error>> {
    let mut opts = Options {
        mode: "throughput".into(),
        role: String::new(),
        payload: 64,
        count: 100_000,
        batch: 1,
        batches: 10_000,
        warmup_batches: 100,
        service: String::new(),
        ack_service: String::new(),
        buffer: 64,
    };
    let args: Vec<String> = env::args().collect();
    let mut i = 1;
    while i < args.len() {
        let mut key = args[i].clone();
        let mut value = String::new();
        if let Some(eq) = key.find('=') {
            value = key[eq + 1..].to_string();
            key.truncate(eq);
        } else if i + 1 < args.len() {
            i += 1;
            value.clone_from(&args[i]);
        }
        match key.as_str() {
            "--mode" => opts.mode = value,
            "--role" => opts.role = value,
            "--payload" => opts.payload = value.parse()?,
            "--count" | "--messages" => opts.count = value.parse()?,
            "--batch" => opts.batch = value.parse()?,
            "--batches" => opts.batches = value.parse()?,
            "--warmup-batches" => opts.warmup_batches = value.parse()?,
            "--service" => opts.service = value,
            "--ack-service" => opts.ack_service = value,
            "--buffer" => opts.buffer = value.parse()?,
            "--help" | "-h" => {
                println!(
                    "usage: iox2_bench [--mode throughput|latency] [--payload N] \
                     [--count N] [--batch N] [--batches N] [--buffer N]\n\
                     worker roles are selected by the orchestrator"
                );
                std::process::exit(0);
            }
            other => {
                return Err(format!("unknown argument {other}").into());
            }
        }
        i += 1;
    }
    Ok(opts)
}

/// Converts a benchmark count for reporting.
///
/// Every `u32` converts to `f64` exactly, so reject a count above that range
/// instead of rounding a completed run or suppressing the lossy cast lint.
/// The bound is the `u32` range, not `f64`'s `2^53` exact-integer limit, so
/// the diagnostic names the reporting range rather than the `f64` range.
fn count_to_f64(value: u64) -> Result<f64, Box<dyn Error>> {
    let exact = u32::try_from(value)
        .map_err(|_| format!("benchmark count {value} exceeds the exact reporting range"))?;
    Ok(f64::from(exact))
}

/// Converts a benchmark buffer size for reporting.
///
/// Every `u32` converts to `f64` exactly; a larger payload is rejected rather
/// than silently rounded.  As with the count, the supported reporting range is
/// the `u32` range rather than `f64`'s exact-integer limit.
fn size_to_f64(value: usize) -> Result<f64, Box<dyn Error>> {
    let exact = u32::try_from(value)
        .map_err(|_| format!("benchmark payload {value} exceeds the exact reporting range"))?;
    Ok(f64::from(exact))
}

fn pattern_for(len: usize) -> Vec<u8> {
    let mut pattern = vec![0u8; len];
    for (i, byte) in pattern.iter_mut().enumerate() {
        *byte = u8::try_from((i.wrapping_mul(31) + (i >> 8).wrapping_mul(7) + 0x5a) & 0xff)
            .expect("masked to eight bits");
    }
    pattern
}

fn now_nanos() -> u128 {
    use std::time::{SystemTime, UNIX_EPOCH};
    // Participant timestamps only need a common source.  SystemTime is not
    // monotonic, so use Instant deltas for intervals instead; this helper is
    // used only to print a coarse completion marker.
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .unwrap_or_default()
        .as_nanos()
}

fn create_service(
    node: &Node<iceoryx2::service::ipc::Service>,
    name: &str,
    payload: usize,
    buffer: usize,
) -> Result<
    iceoryx2::service::port_factory::publish_subscribe::PortFactory<
        iceoryx2::service::ipc::Service,
        [u8],
        (),
    >,
    Box<dyn Error>,
> {
    let service_name = ServiceName::new(name)?;
    let service = node
        .service_builder(&service_name)
        .publish_subscribe::<[u8]>()
        .max_publishers(1)
        .max_subscribers(1)
        .subscriber_max_buffer_size(buffer)
        .history_size(0)
        .enable_safe_overflow(false)
        .open_or_create()?;
    // Touch the payload size so the type metadata is not the only use.
    let _ = payload;
    Ok(service)
}

fn publisher_for(
    service: &iceoryx2::service::port_factory::publish_subscribe::PortFactory<
        iceoryx2::service::ipc::Service,
        [u8],
        (),
    >,
    payload: usize,
) -> Result<
    iceoryx2::port::publisher::Publisher<iceoryx2::service::ipc::Service, [u8], ()>,
    Box<dyn Error>,
> {
    let publisher = service
        .publisher_builder()
        .initial_max_slice_len(payload)
        .max_loaned_samples(8)
        .backpressure_strategy(BackpressureStrategy::RetryUntilDelivered)
        .create()?;
    Ok(publisher)
}

fn write_message(
    publisher: &iceoryx2::port::publisher::Publisher<iceoryx2::service::ipc::Service, [u8], ()>,
    payload: usize,
    producer: u32,
    sequence: u64,
    pattern: &[u8],
) -> Result<(), Box<dyn Error>> {
    if payload < HEADER {
        return Err(format!("payload {payload} is smaller than the {HEADER}-byte header").into());
    }
    let body = payload - HEADER;
    if pattern.len() < body {
        return Err("pattern is shorter than the payload body".into());
    }
    let mut sample = loop {
        match publisher.loan_slice_uninit(payload) {
            Ok(sample) => break sample,
            Err(_) => std::hint::spin_loop(),
        }
    };
    let dst = sample.payload_mut().as_mut_ptr().cast::<u8>();
    let mut header = [0u8; HEADER];
    header[0..8].copy_from_slice(&sequence.to_le_bytes());
    header[8..12].copy_from_slice(&producer.to_le_bytes());
    header[12..16].copy_from_slice(&TAG.to_le_bytes());
    // SAFETY: `loan_slice_uninit(payload)` returned a writable payload of
    // exactly `payload` bytes.  The checks above guarantee
    // `HEADER + body == payload` and `pattern.len() >= body`, so both copies
    // stay inside the loan and read initialized source slices.
    unsafe {
        std::ptr::copy_nonoverlapping(header.as_ptr(), dst, HEADER);
        std::ptr::copy_nonoverlapping(pattern.as_ptr(), dst.add(HEADER), body);
    }
    // SAFETY: the copies above initialized every byte of the `payload`-byte
    // loan.
    let sample = unsafe { sample.assume_init() };
    sample.send()?;
    Ok(())
}

fn verify_message(
    payload: &[u8],
    expected_producer: u32,
    expected_sequence: u64,
    pattern: &[u8],
) -> bool {
    if payload.len() < HEADER {
        return false;
    }
    let sequence = u64::from_le_bytes(payload[0..8].try_into().unwrap());
    let producer = u32::from_le_bytes(payload[8..12].try_into().unwrap());
    let tag = u32::from_le_bytes(payload[12..16].try_into().unwrap());
    if sequence != expected_sequence || producer != expected_producer || tag != TAG {
        return false;
    }
    &payload[HEADER..] == pattern
}

fn receive_verified(
    subscriber: &iceoryx2::port::subscriber::Subscriber<iceoryx2::service::ipc::Service, [u8], ()>,
    expected_producer: u32,
    expected_sequence: u64,
    pattern: &[u8],
) -> Result<(), Box<dyn Error>> {
    loop {
        if let Some(sample) = subscriber.receive()? {
            if !verify_message(
                sample.payload(),
                expected_producer,
                expected_sequence,
                pattern,
            ) {
                return Err(format!("payload mismatch at {expected_sequence}").into());
            }
            return Ok(());
        }
        std::hint::spin_loop();
    }
}

fn run_throughput_publisher(opts: &Options) -> Result<(), Box<dyn Error>> {
    apply_placement();
    let node = NodeBuilder::new().create::<iceoryx2::service::ipc::Service>()?;
    let service = create_service(&node, &opts.service, opts.payload, opts.buffer)?;
    let publisher = publisher_for(&service, opts.payload)?;
    let pattern = pattern_for(opts.payload.saturating_sub(HEADER));
    println!("READY");
    std::io::stdout().flush()?;
    let mut line = String::new();
    std::io::stdin().read_line(&mut line)?;
    let start = Instant::now();
    for sequence in 0..opts.count {
        write_message(&publisher, opts.payload, 0, sequence, &pattern)?;
    }
    println!("SENT {} {}", now_nanos(), start.elapsed().as_nanos());
    std::io::stdout().flush()?;
    Ok(())
}

fn run_throughput_subscriber(opts: &Options) -> Result<(), Box<dyn Error>> {
    apply_placement();
    let node = NodeBuilder::new().create::<iceoryx2::service::ipc::Service>()?;
    let service = create_service(&node, &opts.service, opts.payload, opts.buffer)?;
    let subscriber = service
        .subscriber_builder()
        .buffer_size(opts.buffer)
        .create()?;
    let pattern = pattern_for(opts.payload.saturating_sub(HEADER));
    println!("READY");
    std::io::stdout().flush()?;
    let mut line = String::new();
    std::io::stdin().read_line(&mut line)?;
    println!("ARMED");
    std::io::stdout().flush()?;
    let mut start = None;
    let mut count = 0u64;
    while count < opts.count {
        match subscriber.receive()? {
            Some(sample) => {
                if !verify_message(sample.payload(), 0, count, &pattern) {
                    return Err(format!("payload mismatch at {count}").into());
                }
                if start.is_none() {
                    start = Some(Instant::now());
                }
                count += 1;
            }
            None => std::hint::spin_loop(),
        }
    }
    let elapsed = start.map(|s| s.elapsed()).unwrap_or_default();
    println!("DONE {} {} {}", now_nanos(), elapsed.as_nanos(), count);
    std::io::stdout().flush()?;
    Ok(())
}

fn run_latency_pong(opts: &Options) -> Result<(), Box<dyn Error>> {
    apply_placement();
    let node = NodeBuilder::new().create::<iceoryx2::service::ipc::Service>()?;
    let request = create_service(&node, &opts.service, opts.payload, opts.buffer)?;
    let ack = create_service(&node, &opts.ack_service, opts.payload, opts.buffer)?;
    let request_subscriber = request
        .subscriber_builder()
        .buffer_size(opts.buffer)
        .create()?;
    let ack_publisher = publisher_for(&ack, opts.payload)?;
    let pattern = pattern_for(opts.payload.saturating_sub(HEADER));
    println!("READY");
    std::io::stdout().flush()?;
    let mut line = String::new();
    std::io::stdin().read_line(&mut line)?;
    println!("ARMED");
    std::io::stdout().flush()?;
    let total = (opts.warmup_batches + opts.batches) * opts.batch;
    for expected in 0..total {
        receive_verified(&request_subscriber, 0, expected, &pattern)?;
        write_message(&ack_publisher, opts.payload, 1, expected, &pattern)?;
    }
    Ok(())
}

fn run_latency_ping(opts: &Options) -> Result<(), Box<dyn Error>> {
    apply_placement();
    let node = NodeBuilder::new().create::<iceoryx2::service::ipc::Service>()?;
    let request = create_service(&node, &opts.service, opts.payload, opts.buffer)?;
    let ack = create_service(&node, &opts.ack_service, opts.payload, opts.buffer)?;
    let request_publisher = publisher_for(&request, opts.payload)?;
    let ack_subscriber = ack.subscriber_builder().buffer_size(opts.buffer).create()?;
    let pattern = pattern_for(opts.payload.saturating_sub(HEADER));
    println!("READY");
    std::io::stdout().flush()?;
    let mut line = String::new();
    std::io::stdin().read_line(&mut line)?;

    let total_batches = opts.warmup_batches + opts.batches;
    let mut sequence = 0u64;
    let mut measured_start = None;
    for batch_index in 0..total_batches {
        let measured = batch_index >= opts.warmup_batches;
        if measured && measured_start.is_none() {
            measured_start = Some(Instant::now());
        }
        let base = sequence;
        for _ in 0..opts.batch {
            write_message(&request_publisher, opts.payload, 0, sequence, &pattern)?;
            sequence += 1;
        }
        for i in 0..opts.batch {
            receive_verified(&ack_subscriber, 1, base + i, &pattern)?;
        }
    }
    let elapsed = measured_start
        .map(|start| start.elapsed())
        .unwrap_or_default();
    let half_rtt_ns =
        elapsed.as_secs_f64() * 1e9 / (2.0 * count_to_f64(opts.batch * opts.batches)?);
    println!(
        "RESULT {:.3} {:.9} {} {}",
        half_rtt_ns,
        elapsed.as_secs_f64(),
        opts.batch,
        opts.batches
    );
    std::io::stdout().flush()?;
    Ok(())
}

struct Worker {
    child: Child,
    out: ChildStdout,
    pending: Vec<u8>,
}

impl Worker {
    fn spawn(role: &str, opts: &Options) -> Result<Self, Box<dyn Error>> {
        let exe = env::current_exe()?;
        let mut command = Command::new(exe);
        command
            .arg("--role")
            .arg(role)
            .arg("--mode")
            .arg(&opts.mode)
            .arg("--payload")
            .arg(opts.payload.to_string())
            .arg("--count")
            .arg(opts.count.to_string())
            .arg("--batch")
            .arg(opts.batch.to_string())
            .arg("--batches")
            .arg(opts.batches.to_string())
            .arg("--warmup-batches")
            .arg(opts.warmup_batches.to_string())
            .arg("--service")
            .arg(&opts.service)
            .arg("--ack-service")
            .arg(&opts.ack_service)
            .arg("--buffer")
            .arg(opts.buffer.to_string())
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .stderr(Stdio::inherit());
        let mut child = command.spawn()?;
        let stdout = child.stdout.take().ok_or("no child stdout")?;
        Ok(Self {
            child,
            out: stdout,
            pending: Vec::new(),
        })
    }

    fn send(&mut self, line: &[u8]) -> Result<(), Box<dyn Error>> {
        let stdin = self.child.stdin.as_mut().ok_or("worker stdin")?;
        stdin.write_all(line)?;
        stdin.flush()?;
        Ok(())
    }

    fn read_line(&mut self, deadline: Duration, what: &str) -> Result<String, Box<dyn Error>> {
        let start = Instant::now();
        loop {
            if let Some(pos) = self.pending.iter().position(|&b| b == b'\n') {
                let line: Vec<u8> = self.pending.drain(..=pos).collect();
                return Ok(String::from_utf8_lossy(&line).into_owned());
            }
            let remaining = deadline.saturating_sub(start.elapsed());
            if remaining.is_zero() {
                return Err(format!("{what} timed out after {deadline:?}").into());
            }
            let fd = self.out.as_raw_fd();
            let timeout_ms = i32::try_from(remaining.as_millis()).unwrap_or(i32::MAX);
            let mut pfd = libc::pollfd {
                fd,
                events: libc::POLLIN,
                revents: 0,
            };
            // SAFETY: `pfd` is a live `pollfd` whose `fd` is the borrowed
            // child-stdout descriptor; `nfds` is 1 and matches the single
            // element, so `poll` accesses only `pfd`.
            let rc = unsafe { libc::poll(&mut pfd, 1, timeout_ms) };
            if rc == 0 {
                return Err(format!("{what} timed out after {deadline:?}").into());
            }
            if rc < 0 {
                let err = std::io::Error::last_os_error();
                if err.kind() == std::io::ErrorKind::Interrupted {
                    continue;
                }
                return Err(format!("{what} poll failed: {err}").into());
            }
            let mut chunk = [0u8; 4096];
            // SAFETY: `fd` is the live child-stdout descriptor and `chunk` is
            // a writable 4096-byte buffer.  `read` writes at most
            // `chunk.len()` bytes and returns that count for the slice above.
            let n =
                unsafe { libc::read(fd, chunk.as_mut_ptr().cast::<libc::c_void>(), chunk.len()) };
            if n > 0 {
                self.pending.extend_from_slice(
                    &chunk[..usize::try_from(n).expect("read returned a length")],
                );
                continue;
            }
            if n == 0 {
                return Err(format!("{what} closed its stdout").into());
            }
            let err = std::io::Error::last_os_error();
            if err.kind() == std::io::ErrorKind::Interrupted
                || err.kind() == std::io::ErrorKind::WouldBlock
            {
                continue;
            }
            return Err(format!("{what} read failed: {err}").into());
        }
    }

    fn expect_ready(&mut self, deadline: Duration) -> Result<(), Box<dyn Error>> {
        let line = self.read_line(deadline, "worker READY")?;
        if !line.starts_with("READY") {
            return Err(format!("unexpected worker output: {line:?}").into());
        }
        Ok(())
    }

    fn wait_ok(&mut self, deadline: Duration) -> Result<(), Box<dyn Error>> {
        let start = Instant::now();
        loop {
            if let Some(status) = self.child.try_wait()? {
                if status.success() {
                    return Ok(());
                }
                return Err(format!("iceoryx2 worker exited with {status}").into());
            }
            if start.elapsed() >= deadline {
                let _ = self.child.kill();
                let _ = self.child.wait();
                return Err(format!("iceoryx2 worker timed out after {deadline:?}").into());
            }
            std::thread::sleep(Duration::from_millis(10));
        }
    }
}

impl Drop for Worker {
    fn drop(&mut self) {
        if self.child.try_wait().ok().flatten().is_none() {
            let _ = self.child.kill();
        }
        let _ = self.child.wait();
    }
}

const WORKER_DEADLINE: Duration = Duration::from_secs(120);

fn run_throughput_orchestrator(opts: &Options) -> Result<(), Box<dyn Error>> {
    let mut subscriber = Worker::spawn("sub", opts)?;
    subscriber.expect_ready(WORKER_DEADLINE)?;
    let mut publisher = Worker::spawn("pub", opts)?;
    publisher.expect_ready(WORKER_DEADLINE)?;

    subscriber.send(b"GO\n")?;
    let armed_line = subscriber.read_line(WORKER_DEADLINE, "subscriber ARMED")?;
    if !armed_line.starts_with("ARMED") {
        return Err(format!("subscriber did not arm: {armed_line:?}").into());
    }
    // Allow iceoryx2 discovery to establish the publisher/subscriber
    // connection before the first message; otherwise early samples are lost
    // before the port is connected.
    std::thread::sleep(std::time::Duration::from_millis(300));
    publisher.send(b"GO\n")?;

    let _sent_line = publisher.read_line(WORKER_DEADLINE, "publisher SENT")?;
    let done_line = subscriber.read_line(WORKER_DEADLINE, "subscriber DONE")?;

    publisher.wait_ok(WORKER_DEADLINE)?;
    subscriber.wait_ok(WORKER_DEADLINE)?;
    // DONE <wall_nanos> <elapsed_nanos> <count>
    let fields: Vec<&str> = done_line.split_whitespace().collect();
    if fields.len() != 4 || fields[0] != "DONE" {
        return Err(format!("bad subscriber output: {done_line:?}").into());
    }
    let elapsed_ns: u128 = fields[2].parse()?;
    let count: u64 = fields[3].parse()?;
    let seconds =
        Duration::from_nanos(u64::try_from(elapsed_ns).expect("elapsed fits u64")).as_secs_f64();
    // elapsed spans count-1 delivery intervals (first to last sample)
    let rate = count_to_f64(count.saturating_sub(1))? / seconds;
    println!(
        "summary iceoryx2 1P/1C payload {} B: {:.6} M msg/s, {:.6} GiB/s, {:.6} ns/msg",
        opts.payload,
        rate / 1e6,
        rate * size_to_f64(opts.payload)? / 1_073_741_824.0,
        1e9 / rate
    );
    Ok(())
}

fn run_latency_orchestrator(opts: &Options) -> Result<(), Box<dyn Error>> {
    let mut responder = Worker::spawn("pong", opts)?;
    responder.expect_ready(WORKER_DEADLINE)?;
    let mut requester = Worker::spawn("ping", opts)?;
    requester.expect_ready(WORKER_DEADLINE)?;
    responder.send(b"GO\n")?;
    let armed_line = responder.read_line(WORKER_DEADLINE, "pong ARMED")?;
    if !armed_line.starts_with("ARMED") {
        return Err(format!("pong did not arm: {armed_line:?}").into());
    }
    std::thread::sleep(std::time::Duration::from_millis(300));
    requester.send(b"GO\n")?;

    let result_line = requester.read_line(WORKER_DEADLINE, "ping RESULT")?;
    requester.wait_ok(WORKER_DEADLINE)?;
    responder.wait_ok(WORKER_DEADLINE)?;
    let fields: Vec<&str> = result_line.split_whitespace().collect();
    if fields.len() != 5 || fields[0] != "RESULT" {
        return Err(format!("bad ping output: {result_line:?}").into());
    }
    let half_rtt: f64 = fields[1].parse()?;
    println!(
        "summary iceoryx2 1P/1C payload {} B: half-RTT {:.1} ns (batch {})",
        opts.payload, half_rtt, opts.batch
    );
    Ok(())
}

fn main() -> Result<(), Box<dyn Error>> {
    let opts = parse_options()?;
    match opts.role.as_str() {
        "pub" => run_throughput_publisher(&opts),
        "sub" => run_throughput_subscriber(&opts),
        "ping" => run_latency_ping(&opts),
        "pong" => run_latency_pong(&opts),
        "" => {
            if opts.mode == "latency" {
                run_latency_orchestrator(&opts)
            } else {
                run_throughput_orchestrator(&opts)
            }
        }
        other => Err(format!("unknown role {other}").into()),
    }
}

#[cfg(test)]
mod tests {
    use super::count_to_f64;

    #[test]
    fn count_reporting_accepts_u32_max() {
        let exact = count_to_f64(u64::from(u32::MAX)).expect("u32::MAX converts exactly");
        assert_eq!(exact.to_bits(), f64::from(u32::MAX).to_bits());
    }

    #[test]
    fn count_reporting_rejects_the_next_count() {
        let next = u64::from(u32::MAX) + 1;
        let error = count_to_f64(next).expect_err("the next count must be rejected");
        assert_eq!(
            error.to_string(),
            format!("benchmark count {next} exceeds the exact reporting range")
        );
    }
}
