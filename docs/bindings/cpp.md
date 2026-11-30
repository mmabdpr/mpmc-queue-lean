# C++ bindings

## Overview

`mpmc-lean` has two C++ APIs: `mpmc::queue` in `mpmc.h` (header-only for direct
inclusion; Bazel consumers link the compiled library through `MPMC_LINKED`) for an
in-process bounded MPMC queue of `std::uint64_t`, and `mpmc::shm::channel` in
`mpmc/shm.hpp` (link `libmpmc`) for named multi-process channels of fixed-size
byte slots. Both are thin RAII layers over the C implementation and add no new kernel or
protocol. The queue wrapper lives in `mpmc.h`, not a separate C++ header, for
compatibility with code that already includes the C header; the C declarations
remain available. The binding targets C++17 and uses exceptions. See
[`c.md`](c.md), [`../concepts/queue.md`](../concepts/queue.md), and [`../concepts/shared-memory.md`](../concepts/shared-memory.md).

## Requirements and installation

Bazel builds the repository; C++17 with exceptions is required.

```sh
bazel build -c opt //bindings/cpp:mpmc_cpp
tools/install.sh "$PWD/stage"
```

`//bindings/cpp:mpmc_cpp` publishes `mpmc/shm.hpp` and depends on
`//bindings/c:mpmc`. Queue-only code can use `//bindings/c:mpmc_header`, a compiled alias.

### Bazel consumption modes

- **Compiled (recommended):** depend on `//bindings/cpp:mpmc_cpp` for the
  shared-memory wrapper, or `//bindings/c:mpmc` for the queue. `MPMC_LINKED`
  is transitive, `mpmc::queue` calls the out-of-line C functions, and no
  consumer-side `-mcx16` is needed.

```python
cc_binary(
    name = "app",
    srcs = ["app.cpp"],
    deps = ["//bindings/cpp:mpmc_cpp"],
)
```

- **Header-only C++ queue:** depend on `//bindings/c:mpmc_header_only` and add
  `copts = ["-mcx16"]` on x86-64. The implementation, including the 16-byte
  cell, is then compiled into the consumer translation unit. This is the old
  `mpmc_header` behavior; `mpmc_header` itself is now the compiled alias.

`tools/install.sh` builds with Bazel and installs the headers,
`libmpmc.a`, the versioned shared library, `pkg-config` metadata, and a CMake
package that only describes the installed artifact; CMake is not the repository
build system. The pkg-config and CMake packages use the header-only queue path
and carry `-mcx16` on x86-64; define `MPMC_LINKED` and link the installed
library if you want the compiled C ABI instead.

- **Includes:** `-Ibindings/c/include -Ibindings/cpp/include`, or installed
  `-I<prefix>/include` / `pkg-config --cflags mpmc`.
- **Link:** `-lmpmc` plus `-pthread` on POSIX; the shared-memory code uses `pthread_atfork`.
- **x86-64:** direct header-only builds need `-mcx16`; Bazel consumers of
  `//bindings/cpp:mpmc_cpp` link the compiled library and do not. Linux links
  `-latomic`; a CX16-capable CPU is required.
- **Linux arm64:** Clang only for shared memory. LSE (`-march=armv8.1-a+lse`)
  uses `caspal`; baseline (non-LSE, `-march=armv8-a`) uses `ldaxp`/`stlxp` and is
  experimental with no lock-freedom claim. GCC arm64 is rejected for the channel.
- **macOS arm64:** supported with Apple Clang; macOS x86-64 is syntax-checked,
  not CI. Windows, 32-bit, and big-endian are unsupported.

## Quick start

In-process queue:

```cpp
#include "mpmc.h"
#include <cstdint>

int main() {
  mpmc::queue q(1024);
  q.push(1);
  q.push(2);
  std::uint64_t value = 0;
  while (q.pop(value)) { /* 1, then 2 */ }
}
```

Shared-memory channel:

```cpp
#include "mpmc/shm.hpp"

int main() {
  auto ch = mpmc::shm::channel::connect(
      "demo", {64, 256, mpmc::shm::peers::same_uid});
  ch.try_send("hello", 5);
  mpmc::shm::message msg;
  if (ch.try_recv(msg) != mpmc::shm::status::ok) return 1;
  // msg.data() has msg.size() bytes, valid until msg is destroyed.
}
```

`msg` is declared after `ch`, so it is destroyed first and returns its slot before the channel closes; the last clean close attempts to unlink.

## Queue API

| Member | Signature |
|---|---|
| constructor/destructor | `explicit queue(std::uint64_t capacity)`; `~queue()` |
| move | `queue(queue&&) noexcept`; `queue& operator=(queue&&) noexcept` |
| copy | `queue(const queue&) = delete`; `queue& operator=(const queue&) = delete` |
| push | `bool push(std::uint64_t value) noexcept` |
| pop | `bool pop(std::uint64_t& value) noexcept` |

Capacity must be a power of two in `[2, 2^24]`. The constructor allocates
`384 + 128*capacity` bytes, touches every slot, and throws `std::invalid_argument`
for a bad capacity or `std::runtime_error` when allocation fails or the target
lacks a lock-free 16-byte compare-exchange; those are the only wrapper exceptions.

`push` returns `false` when full or at the publication horizon; `pop` returns `false`
when empty and leaves `value` untouched. Both are non-blocking, `noexcept`, and
never allocate, lock, or make a syscall; they are not wait-free. Successful pushes
are totally ordered and pops consume that order.

`~queue` frees the storage; no thread may be inside `push`/`pop` and the handle must not
be reused. Moving is `noexcept`, leaves the source empty, and move assignment destroys the
target's queue; self-move assignment leaves the object usable. Copying is deleted; a
moved-from queue returns `false` from `push` and `pop`.

## Shared-memory API

`mpmc/shm.hpp` calls the compiled C implementation; it adds no C++ object to shared
memory and no hot-path allocation. `connect`, `remove`, and `recover` are cold paths.

```cpp
enum class status : int;  // mirrors mpmc_shm_status
enum class peers : std::uint32_t { none, same_uid };
struct config { std::uint64_t slots; std::uint64_t slot_size; peers trust; };
struct nonce { std::uint64_t lo = 0; std::uint64_t hi = 0; };
class error : public std::runtime_error {
 public:
  explicit error(status code);
  status code() const noexcept;
};
```

| Channel member | Signature and behavior |
|---|---|
| `connect` | `static channel connect(std::string_view, config)`; creates or attaches; throws `error`. |
| `remove` | `static status remove(std::string_view) noexcept`; marks retirement without a handle. |
| `recover` | `static status recover(std::string_view) noexcept`; recovers a pre-prefix creator death. |
| destructor/move | `~channel()`; `channel(channel&&) noexcept`; `channel& operator=(channel&&) noexcept` closes the target first. Copy deleted. |
| geometry | `std::uint64_t capacity() const noexcept`; `std::uint64_t slot_size() const noexcept`. |
| generation | `nonce generation() const noexcept`; 128-bit nonce, `{0,0}` when moved from. |
| copy send | `status try_send(const void*, std::uint64_t) noexcept`; `status try_send(std::string_view) noexcept`. |
| zero-copy send | `template <typename F> status send_with(F&&)`; reserves, calls `fn(buffer, capacity)`, publishes the length. |
| receive | `status try_recv(message&) noexcept`; returns `invalid` if `out` already owns a message. |

| Message member | Signature and behavior |
|---|---|
| construct/destroy | `message() noexcept`; `~message()` releases the slot exactly once; a failed recycle leaks it. |
| move | `message(message&&) noexcept`; `message& operator=(message&&) noexcept` releases the target's message, then takes the source. Copy deleted. |
| state | `bool valid() const noexcept`; `std::uint64_t size() const noexcept`; `bool empty() const noexcept`. |
| data | `const std::uint8_t *data() const noexcept`; non-NULL for a valid message, including zero length. |
| element/range | `const std::uint8_t &operator[](std::uint64_t) const noexcept`; `const std::uint8_t *begin() const noexcept`; `end()`; `operator[]` is unchecked. |

`config` is aggregate-initialized in that order, e.g. `{4096, 64, mpmc::shm::peers::same_uid}`.
Slots are a power of two in `[2, 2^24]`, slot size `[1, 1 GiB]`, the mapping at most
64 GiB by default; `peers::same_uid` is required (`peers::none` gives `trust_not_declared`).

`connect` validates the name before C: empty, over 200 bytes, or embedded NUL throws
`invalid_name`; C also rejects `/` and the exact names `.` and `..`. `error::what()` is
`strerror(code)` and `code()` returns the status; `to_status` and `to_c_status` convert
between the C and C++ enums. `remove` returns `not_found` when no object exists; `recover`
handles only a pre-prefix creator death and never removes an authenticated generation.

`try_send` copies once; `(NULL, 0)` is valid empty and `NULL` with nonzero length is
`invalid`. `try_recv` returns `empty` and leaves `out` untouched when nothing is
available; on success `out` adopts a single-use token and its destructor releases the
slot. Bytes read in place; `memcpy` to keep them. The C++ wrapper adds no ticket type and
no public reserve/publish/cancel methods: `send_with` owns that sequence. The callback
writes only up to `capacity`, may see stale initialized bytes, and returns the length
(zero is valid). A thrown callback exception cancels and rethrows; a length above
`capacity` cancels and throws `std::length_error`; reserve failure returns a status
without invoking the callback. The callback must not close or destroy the channel, but
may move the wrapper; the reservation stays bound to the original handle.

## Lifetime and concurrency

`mpmc::queue` may be shared by any number of threads for `push`/`pop`; the handle must
outlive operations and destruction requires quiescence. Moving or destroying the wrapper
must not race with another thread.

`mpmc::shm` adds no lock and no thread-safety beyond the C handle. Each `message` is
single-threaded. A message holds the stable C handle, so moving the wrapper is fine but
destroying it is not; no operation may run concurrently with move or destruction.

Close-while-held: an atomic live-message counter, allocated on connect and shared by
received messages, aborts with a diagnostic if the channel is destroyed with a live
message, in every build. It adds two atomics per received message and no hot-path
allocation; C instead allows abandoning a token and leaks the slot.

Moved-from: channel operations return `invalid`, getters return zero, `generation` is `{0,0}`, and destruction is safe.
A moved-from message is invalid, releases nothing, and has size zero with NULL `data()`.

**Lifecycle.** `connect` creates when absent and attaches when compatible. The last
clean close attempts an unlink; otherwise the next connect reclaims an authenticated
crashed object. `remove(name)` flags retirement; if no live handle remains it also
unlinks, otherwise the last close or later connect finishes cleanup. Sends then return
`removed` at entry, but a reservation admitted earlier may publish. Receives drain
queued messages, then return `removed` after two observations; that is not a snapshot,
not terminal, and a final drain needs producer quiescence.

**Fork.** An inherited handle is unusable in the child. Operations return `forked` and an
inherited reservation leaks. After a multithreaded fork the child must `exec` or `_exit`; a
single-threaded child may close the inherited handle (unmapping and closing inherited
descriptors) and connect again.

**Same-UID trust.** The object is mode `0600`; attach checks the effective-UID owner and
rejects group/other permission bits, so other users cannot join. The API assumes a
protocol-conforming same-UID peer: every process that can attach uses this library,
never writes a published payload or live reservation, never forges a token, never
mutates channel metadata, and keeps every slot byte initialized. A malicious or
protocol-breaking same-UID process is outside the safety guarantee; it can return wrong
bytes, corrupt a queue, or trigger `SIGBUS`. Exactly-once token use is a C++ precondition, not runtime-checked.

## Errors and limits

The queue constructor throws `std::invalid_argument` or `std::runtime_error`; `push` and `pop`
never throw. Shared-memory operations return `status`, except `connect` (throws
`mpmc::shm::error`), `send_with` (throws `std::length_error` for an oversized result and
propagates callback exceptions), and the `noexcept` accessors, `remove`, and `recover`; `strerror` returns static text for every value and never NULL.

| Status | Meaning |
|---|---|
| `ok`, `empty`, `no_buffer` | Success; no message now; no free slot now (retryable). |
| `too_large`, `exhausted` | Payload exceeds `slot_size`; per-queue horizon reached (unreachable in practice). |
| `removed`, `not_found` | Retirement observed; no object exists for the name. |
| `corrupt`, `mismatch`, `version_mismatch` | Inconsistent state; different geometry/identity; incompatible version or ABI. |
| `forked`, `unsupported` | Handle/token inherited across `fork`; atomic backend or platform feature unavailable. |
| `invalid`, `invalid_name`, `invalid_config`, `trust_not_declared` | Bad argument, name, geometry, or undeclared trust. |
| `permission`, `name_collision` | Wrong owner or mode; hashed name belongs to another scope. |
| `timeout`, `busy`, `io`, `no_space` | Lock wait timed out; holder busy; I/O or mapping failure; backing store full. |

Limits: queue capacity is a power of two in `[2, 2^24]` with one `uint64_t` payload;
channel slots are a power of two in `[2, 2^24]`, slot size is `[1, 1 GiB]`, payload
length is `0..slot_size`, public names are 1..200 bytes with no `/` or NUL and are not
exactly `.` or `..`, the mapping is at most 64 GiB by default, and at most `slots` messages
may be in flight. There is no blocking send/receive and no `size`, `peek`, `clear`, or
`replace`. A dead consumer leaks its received slot; a killed process can leak capacity and
lose an in-flight message but cannot corrupt a cell or wedge the queue kernel.

## Examples

The examples are Bazel `cc_test` targets:

```sh
bazel test -c opt //examples/cpp/... --test_output=errors
```

- [`01_job_queue`](../../examples/cpp/01_job_queue.cpp): bounded FIFO, full and empty rejection.
- [`02_worker_pool`](../../examples/cpp/02_worker_pool.cpp): producers and consumers sharing one queue.
- [`03_ping_pong`](../../examples/cpp/03_ping_pong.cpp): parent and child over two unidirectional channels.
- [`04_zero_copy`](../../examples/cpp/04_zero_copy.cpp): `send_with`, in-place and copy receive, copy send.
- [`05_backpressure`](../../examples/cpp/05_backpressure.cpp): full-channel `no_buffer` rejection, ordered drain, retirement.

The shared-memory examples are tagged `no-sandbox`: the anchor and shm object live
outside Bazel's sandbox.

## Verification boundary

The in-process queue is **tested and modeled, not proved end to end**. The Lean
development proves FIFO and the cell/kernel protocol for finite, sequentially-consistent
kernel-event traces. The C printer and compiler, the 16-byte atomic lowering and
weak-memory refinement, allocation, initialization, layout, and kernel-level
lock-freedom or liveness are outside that proof. `mpmc::queue` is a thin inline wrapper
and is not separately proved.

The shared-memory channel is **tested and audited, not proved**.
`Mpmc/ShmLayout.lean` checks the layout arithmetic and `Mpmc/Shm.lean` checks an abstract
slot-ownership and FIFO protocol under sequential consistency. The C channel core, OS
mapping, cold-path lifecycle, init races, weak-memory refinement, 16-byte atomic
lowering, cross-process coherence, fork/exec, and reclaim are not proved. The C++
lifetime counter catches close-with-live-message in tests but is not a machine-checked
proof of every misuse.

Do not describe either API as verified. The exact statements and trusted computing base
are in [`../design/proof.md`](../design/proof.md); source-level checks are in
[`../operations/verify.md`](../operations/verify.md); the cross-language boundary is
[`../concepts/verification-boundary.md`](../concepts/verification-boundary.md).
