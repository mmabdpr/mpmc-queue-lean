// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0
//
// Cross-language demo: the Rust participant.
//
// The C++ creator has already created the three named inbox channels.  This
// process attaches to all of them, sends one hello and one echo to each peer's
// inbox, and reads only its own inbox.  It exits nonzero on any protocol,
// timeout, or native failure.
//
// Usage: rust_node --base NAME

use std::env;
use std::error::Error;
use std::thread;
use std::time::{Duration, Instant};

use mpmc_lean::shm::{Channel, Config, ConnectError, Peers, TrySendError};

const SLOTS: u64 = 16;
const SLOT_SIZE: u64 = 128;
const POLL: Duration = Duration::from_millis(1);
const TIMEOUT: Duration = Duration::from_secs(20);
const SELF: usize = 2;
const TOTAL: u64 = 6;
const PARTICIPANTS: [(&str, u64); 3] = [("cpp", 1), ("csharp", 2), ("rust", 3)];

fn config() -> Config {
    Config::new(SLOTS, SLOT_SIZE)
        .expect("16 slots of 128 bytes is a valid geometry")
        .trust_peers(Peers::SameUid)
}

fn channel_name(base: &str, language: &str) -> String {
    format!("{base}-to-{language}")
}

fn message(source: &str, destination: &str, phase: &str, step: u64, value: u64) -> String {
    format!("mpmc-xlang/1 {source} {destination} {phase} {step} {value}")
}

fn connect(name: &str, deadline: Instant) -> Result<Channel, Box<dyn Error>> {
    loop {
        match Channel::connect(name, config()) {
            Ok(channel) => return Ok(channel),
            Err(ConnectError::Busy | ConnectError::Timeout) => {
                if Instant::now() >= deadline {
                    return Err(format!("timed out connecting to {name:?}").into());
                }
                thread::sleep(POLL);
            }
            Err(error) => return Err(error.into()),
        }
    }
}

fn send(channel: &Channel, payload: &str, deadline: Instant) -> Result<(), Box<dyn Error>> {
    loop {
        match channel.try_send(payload.as_bytes()) {
            Ok(()) => return Ok(()),
            Err(TrySendError::NoBuffer) => {
                if Instant::now() >= deadline {
                    return Err("timed out waiting for send capacity".into());
                }
                thread::sleep(POLL);
            }
            Err(error) => return Err(error.into()),
        }
    }
}

fn receive(channel: &Channel, deadline: Instant) -> Result<String, Box<dyn Error>> {
    loop {
        if let Some(message) = channel.try_recv()? {
            return Ok(String::from_utf8(message.to_vec())?);
        }
        if Instant::now() >= deadline {
            return Err("timed out waiting for a message".into());
        }
        thread::sleep(POLL);
    }
}

fn expect_phase(
    channel: &Channel,
    phase: &str,
    step: u64,
    deadline: Instant,
) -> Result<(), Box<dyn Error>> {
    let mut seen = [false; PARTICIPANTS.len()];
    let mut remaining = PARTICIPANTS.len() - 1;
    while remaining > 0 {
        let received = receive(channel, deadline)?;
        let mut matched = false;
        for index in 0..PARTICIPANTS.len() {
            if index == SELF || seen[index] {
                continue;
            }
            let (name, id) = PARTICIPANTS[index];
            let value = if phase == "hello" { id } else { TOTAL };
            let expected = message(name, PARTICIPANTS[SELF].0, phase, step, value);
            if received == expected {
                seen[index] = true;
                remaining -= 1;
                matched = true;
                break;
            }
        }
        if !matched {
            return Err(format!("unexpected {phase} payload: {received:?}").into());
        }
    }
    Ok(())
}

fn run(base: &str) -> Result<(), Box<dyn Error>> {
    let deadline = Instant::now() + TIMEOUT;
    let channels: Vec<Channel> = PARTICIPANTS
        .iter()
        .map(|(name, _)| connect(&channel_name(base, name), deadline))
        .collect::<Result<_, _>>()?;

    for index in 0..PARTICIPANTS.len() {
        if index == SELF {
            continue;
        }
        let (peer, _) = PARTICIPANTS[index];
        let hello = message(PARTICIPANTS[SELF].0, peer, "hello", 0, PARTICIPANTS[SELF].1);
        send(&channels[index], &hello, deadline)?;
    }
    expect_phase(&channels[SELF], "hello", 0, deadline)?;

    for index in 0..PARTICIPANTS.len() {
        if index == SELF {
            continue;
        }
        let (peer, _) = PARTICIPANTS[index];
        let echo = message(PARTICIPANTS[SELF].0, peer, "echo", 1, TOTAL);
        send(&channels[index], &echo, deadline)?;
    }
    expect_phase(&channels[SELF], "echo", 1, deadline)?;

    println!("cross_language: rust sent=4 received=4 peers=cpp:2,csharp:2,rust:0");
    Ok(())
}

fn main() -> Result<(), Box<dyn Error>> {
    let mut base = None;
    let mut args = env::args().skip(1);
    while let Some(argument) = args.next() {
        match argument.as_str() {
            "--base" => base = Some(args.next().ok_or("--base needs a value")?),
            other => return Err(format!("unknown argument {other:?}").into()),
        }
    }
    run(&base.ok_or("--base is required")?)
}
