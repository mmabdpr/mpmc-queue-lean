// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0
//
// 03 - Cross-process ping-pong.
//
// The parent creates two named shared-memory channels, `...-request` (parent
// to child) and `...-response` (child to parent), and re-executes its own
// binary with `--role child --name <base>`; the child attaches to both.  They
// exchange `ping N` / `pong N` messages for a fixed number of rounds.  Two
// directional queues are used because one shared FIFO would let either peer
// pop the message it just sent.
//
// Every send and receive is bounded by a deadline, an empty receive is
// retried with a bounded backoff, and the child is reaped and both channels
// removed on both the success and the error path.
//
// The base name embeds the PID, the wall clock, and a process-local counter,
// so concurrent runs cannot collide.  Both peers declare the same-UID trust
// contract with `Peers::SameUid`.
//
// Usage: run the binary with no arguments
// (`bazel run //examples/rust:03_ping_pong`).  `--role child --name BASE` is
// the internal child entry point.

use std::env;
use std::error::Error;
use std::process::{Child, Command, Stdio};
use std::sync::atomic::{AtomicU64, Ordering};
use std::thread;
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

use mpmc_lean::shm::{Channel, Config, ConnectError, Peers, TryRecvError, TrySendError};

const ROUNDS: u64 = 8;
const SLOTS: u64 = 8;
const SLOT_SIZE: u64 = 64;
const TIMEOUT: Duration = Duration::from_secs(30);
const BACKOFF_LIMIT: u32 = 1_024;

static NAME_COUNTER: AtomicU64 = AtomicU64::new(0);

fn unique_base_name() -> String {
    let nanos = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .expect("system clock is after the epoch")
        .as_nanos();
    let counter = NAME_COUNTER.fetch_add(1, Ordering::Relaxed);
    format!(
        "mpmc-example-pingpong-{}-{nanos}-{counter}",
        std::process::id()
    )
}

fn request_name(base: &str) -> String {
    format!("{base}-request")
}

fn response_name(base: &str) -> String {
    format!("{base}-response")
}

fn config() -> Config {
    Config::new(SLOTS, SLOT_SIZE)
        .expect("8 slots of 64 bytes is a valid geometry")
        .trust_peers(Peers::SameUid)
}

/// Waits out the short window in which the other peer is creating or
/// initializing the channel.
fn connect(name: &str) -> Result<Channel, Box<dyn Error>> {
    let deadline = Instant::now() + TIMEOUT;
    let mut spins = 0;
    loop {
        match Channel::connect(name, config()) {
            Ok(channel) => return Ok(channel),
            Err(ConnectError::Busy | ConnectError::Timeout) => {
                if Instant::now() >= deadline {
                    return Err(format!("timed out connecting to {name:?}").into());
                }
                idle(&mut spins);
            }
            Err(error) => return Err(error.into()),
        }
    }
}

fn idle(spins: &mut u32) {
    if *spins > BACKOFF_LIMIT {
        thread::sleep(Duration::from_millis(1));
    } else {
        std::hint::spin_loop();
    }
    *spins = spins.wrapping_add(1);
}

fn send_with_deadline(
    channel: &Channel,
    payload: &[u8],
    deadline: Instant,
) -> Result<(), Box<dyn Error>> {
    let mut spins = 0;
    loop {
        match channel.try_send(payload) {
            Ok(()) => return Ok(()),
            Err(TrySendError::NoBuffer) => {
                if Instant::now() >= deadline {
                    return Err("timed out waiting for channel space".into());
                }
                idle(&mut spins);
            }
            Err(error) => return Err(error.into()),
        }
    }
}

/// An empty receive is not an error; it is retried until the deadline.
fn receive_with_deadline(channel: &Channel, deadline: Instant) -> Result<Vec<u8>, Box<dyn Error>> {
    let mut spins = 0;
    loop {
        match channel.try_recv() {
            Ok(Some(message)) => return Ok(message.to_vec()),
            Ok(None) => {
                if Instant::now() >= deadline {
                    return Err("timed out waiting for a message".into());
                }
                idle(&mut spins);
            }
            Err(TryRecvError::Removed) => return Err("channel was retired while waiting".into()),
            Err(error) => return Err(error.into()),
        }
    }
}

fn child(base: &str) -> Result<(), Box<dyn Error>> {
    let deadline = Instant::now() + TIMEOUT;
    let requests = connect(&request_name(base))?;
    let responses = connect(&response_name(base))?;

    for round in 0..ROUNDS {
        let ping = receive_with_deadline(&requests, deadline)?;
        let expected = format!("ping {round}");
        if ping != expected.as_bytes() {
            return Err(format!(
                "child expected {expected:?}, received {:?}",
                String::from_utf8_lossy(&ping)
            )
            .into());
        }
        send_with_deadline(&responses, format!("pong {round}").as_bytes(), deadline)?;
    }

    println!("03_ping_pong: child served {ROUNDS} rounds");
    Ok(())
}

/// Owns the child handle and the channel names so both are cleaned up when the
/// parent returns early, including through `?`.
struct Session<'a> {
    base: &'a str,
    child: Option<Child>,
}

impl<'a> Session<'a> {
    fn spawn(base: &'a str) -> Result<Self, Box<dyn Error>> {
        let executable = env::current_exe()?;
        let child = Command::new(executable)
            .arg("--role")
            .arg("child")
            .arg("--name")
            .arg(base)
            .stdout(Stdio::inherit())
            .stderr(Stdio::inherit())
            .spawn()?;
        Ok(Self {
            base,
            child: Some(child),
        })
    }

    fn wait(&mut self, deadline: Instant) -> Result<(), Box<dyn Error>> {
        let status = {
            let child = self
                .child
                .as_mut()
                .ok_or("the child has already been reaped")?;
            loop {
                if let Some(status) = child.try_wait()? {
                    break status;
                }
                if Instant::now() >= deadline {
                    let _ = child.kill();
                    let _ = child.wait();
                    return Err("timed out waiting for the child process".into());
                }
                thread::sleep(Duration::from_millis(5));
            }
        };
        self.child = None;
        if status.success() {
            Ok(())
        } else {
            Err(format!("child process failed: {status}").into())
        }
    }
}

impl Drop for Session<'_> {
    fn drop(&mut self) {
        if let Some(mut child) = self.child.take() {
            let _ = child.kill();
            let _ = child.wait();
        }
        // Idempotent: a missing object or an already unlinked name is success.
        let _ = Channel::remove(&request_name(self.base));
        let _ = Channel::remove(&response_name(self.base));
    }
}

fn parent() -> Result<(), Box<dyn Error>> {
    let deadline = Instant::now() + TIMEOUT;
    let base = unique_base_name();
    let requests = connect(&request_name(&base))?;
    let responses = connect(&response_name(&base))?;
    let mut session = Session::spawn(&base)?;

    for round in 0..ROUNDS {
        send_with_deadline(&requests, format!("ping {round}").as_bytes(), deadline)?;
        let pong = receive_with_deadline(&responses, deadline)?;
        let expected = format!("pong {round}");
        if pong != expected.as_bytes() {
            return Err(format!(
                "parent expected {expected:?}, received {:?}",
                String::from_utf8_lossy(&pong)
            )
            .into());
        }
    }

    drop(requests);
    drop(responses);
    session.wait(deadline)?;
    Channel::remove(&request_name(&base))?;
    Channel::remove(&response_name(&base))?;
    println!("03_ping_pong: parent exchanged {ROUNDS} ping/pong rounds with a child process");
    Ok(())
}

enum Role {
    Parent,
    Child,
}

fn parse_args() -> Result<(Role, Option<String>), Box<dyn Error>> {
    let mut role = None;
    let mut name = None;
    let mut args = env::args().skip(1);

    while let Some(argument) = args.next() {
        let (flag, inline) = match argument.split_once('=') {
            Some((flag, value)) => (flag.to_owned(), Some(value.to_owned())),
            None => (argument, None),
        };
        let value = match inline {
            Some(value) => value,
            None => match args.next() {
                Some(value) => value,
                None => return Err(format!("{flag} needs a value").into()),
            },
        };
        match flag.as_str() {
            "--role" => role = Some(value),
            "--name" => name = Some(value),
            other => return Err(format!("unknown argument {other:?}").into()),
        }
    }

    let role = match role.as_deref() {
        None | Some("parent") => Role::Parent,
        Some("child") => Role::Child,
        Some(other) => return Err(format!("unknown role {other:?}").into()),
    };
    if matches!(role, Role::Child) && name.is_none() {
        return Err("child role requires --name".into());
    }
    Ok((role, name))
}

fn main() -> Result<(), Box<dyn Error>> {
    let (role, name) = parse_args()?;
    match role {
        Role::Parent => parent(),
        Role::Child => child(name.as_deref().ok_or("child role requires --name")?),
    }
}
