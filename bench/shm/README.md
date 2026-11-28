# Shared-memory benchmark harness

This directory contains the multi-process benchmark for `mpmc_shm` and the
in-process kernel ablation. The broker comparators live in
`bench/comparators/`; the runner is `tools/bench_shm.sh`.

## What is measured

- **Throughput**: `P` producer processes and `C` consumer processes on one
  named channel. Each producer sends exactly `messages_per_producer` messages;
  each consumer stops after its fixed quota (quotas sum to the total). Every
  message carries a `(sequence, producer)` header and a deterministic body.
  Consumers compare every body byte and set a per-producer sequence bit. The
  orchestrator ORs the consumer bitmaps and requires every sequence exactly
  once. A run with a lost, duplicated, or corrupted message fails; it is
  recorded, not replaced.
- **Latency**: closed-loop ping-pong over two unidirectional channels (a single
  bidirectional FIFO would let a process receive its own message). The serial
  endpoint uses batch 1 and times a whole run; the batched endpoint uses a
  fixed batch (32 for 64 B/4 KiB, 4 for 1 MiB) to expose pipelined half-RTT.
  Half-RTT is `round-trip / 2` per message.
- **Control plane**: payload length 0, so only the free/data queue operations
  run. No payload bytes are credited.
- **Descriptor-only ablation**: only the 16-byte header is written; the body is
  neither filled nor checked. It is never credited with delivered bytes and is
  not a win.
- **Kernel ablation**: `kernel_bench.cpp` runs the same queue kernel in one
  process with threads and no shared-memory object. This is the floor, not a
  competitor.

## Placement and timing

`clock_gettime(CLOCK_MONOTONIC)` is used everywhere in the C++ harness.
On the macOS arm64 machine used for the pilot, that clock reports steps of
1000 ns even though the hardware timebase is ~41.7 ns. Per-operation latency
differences are therefore quantized; serial half-RTT is computed over the
whole run, and per-batch tails are only diagnostic. On Linux the clock is
usually nanosecond-resolution.

macOS has no public hard affinity on Apple Silicon. With `--pin 1` each
participant requests `QOS_CLASS_USER_INTERACTIVE` (best effort) and the
placement string is reported. Linux uses `sched_setaffinity` with one CPU per
participant index. Process count is reported in the JSON.

## Build

Standalone, without CMake integration:

```sh
cmake -S . -B .bench/build/cmake -DMPMC_BUILD_TESTS=OFF \
  -DMPMC_BUILD_BENCH=OFF -DMPMC_ENABLE_LTO=OFF -DCMAKE_BUILD_TYPE=Release
cmake --build .bench/build/cmake --target mpmc -j 8
clang++ -O3 -std=c++17 -I include bench/shm/shm_bench.cpp \
  .bench/build/cmake/libmpmc.a -lpthread -o .bench/build/shm_bench
clang++ -O3 -std=c++17 -I include bench/shm/kernel_bench.cpp \
  .bench/build/cmake/libmpmc.a -lpthread -o .bench/build/kernel_bench
```

Run one endpoint:

```sh
./.bench/build/shm_bench --mode throughput --producers 1 --consumers 1 \
  --payload 64 --slots 4096 --reps 5 --warmup 1 --pin 1 \
  --work-dir .bench/work --json result.json
```

`--payload 0` selects the control plane; `--verify descriptor` selects the
ablation; `--api send` measures the copying send path instead of
`try_reserve`/`publish`.

## Full runner

```sh
tools/bench_shm.sh                 # pilot: 2 warmups, 7 measured (5 brokers)
REPS=30 WARMUP=7 tools/bench_shm.sh
SKIP_REDIS=1 SKIP_NATS=1 SKIP_IOX2=1 tools/bench_shm.sh
```

Results, logs, commands, manifest, and a summary land under
`.bench/results/<UTC timestamp>/`. The runner never installs anything
system-wide: Redis and iceoryx2 are built under `.bench/deps/`, and the pinned
NATS binary is unpacked there. Broker sockets are unique per run and listeners
are loopback-only.

## Comparators

- `bench/comparators/iceoryx2/`: Rust, `iceoryx2 = "=0.10.1"`, loan API,
  pub/sub 1P1C only, `RetryUntilDelivered`, safe overflow disabled. It has no
  competing-consumer mode, so there is no 4P4C iceoryx2 row.
- `bench/comparators/resp_bench.cpp`: hand-written RESP client; Redis
  `LPUSH`/`RPOP`/`BRPOP`, pipelined, bounded in-flight window. 1P1C and 4P4C.
- `bench/comparators/nats_bench.cpp`: hand-written NATS text client; core NATS
  queue group, loopback TCP, 1P1C and 4P4C. `max_payload` is raised to 8 MiB
  in the runner's server config. A shared counter bounds in-flight messages.

Redis and NATS cross a socket and a broker thread; their results are a
separate family, not the shared-memory headline.

## Verification and failure handling

`read_bitmaps()` requires: total count equals `P * per_producer`, every
per-producer count equals `per_producer`, every sequence bit is set, no
duplicate bits, and no worker error. Timeouts kill the process group and
record a failed run. Warmup runs are executed and verified but excluded from
the summary.
