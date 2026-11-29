# API

The in-process queue uses one header: `#include "mpmc.h"`. Its implementation
is header-only for C and C++; the same four queue symbols are also exported by
the static or shared library for FFI.

The shared-memory channel is a separate API with two headers:
`#include "mpmc/shm.h"` for C and `#include "mpmc/shm.hpp"` for C++. Its
implementation is compiled into `libmpmc`, so link the library even when you
use the C++ wrapper. See [`shared-memory.md`](shared-memory.md) for the user
guide, lifecycle, trust contract, and platform rules.

## C

```c
#include <stdbool.h>
#include <stdint.h>

typedef struct mpmc_queue mpmc_queue;

mpmc_queue *mpmc_create(uint64_t capacity);
void        mpmc_destroy(mpmc_queue *q);
bool        mpmc_push(mpmc_queue *q, uint64_t value);
bool        mpmc_pop(mpmc_queue *q, uint64_t *value);
```

### `mpmc_create`

```c
mpmc_queue *q = mpmc_create(4096);
```

Allocates and initializes a queue. `capacity` must be a power of two in
`[2, 2^24]`. Returns `NULL` if the capacity is invalid, if allocation fails,
or if the target cannot perform a lock-free 16-byte compare-exchange. The
queue is ready for concurrent use when the call returns. It allocates
`384 + 128 * capacity` bytes (up to 2 GiB at the maximum capacity) and touches
every slot during initialization.

The publication horizon is `2^63 - capacity`; no configuration is exposed.
Exhaustion is therefore unreachable in a practical program, but the internal
constructor used by `tests/test_kernel_trace.c` can create a small horizon for
testing.

### `mpmc_destroy`

```c
mpmc_destroy(q);
```

Frees the queue. `mpmc_destroy(NULL)` is a no-op. The caller must ensure that
no other thread is inside `mpmc_push`/`mpmc_pop` and that no later operation
uses the handle. Destroying a queue in use is undefined behavior.

### `mpmc_push`

```c
bool ok = mpmc_push(q, value);
```

Attempts to append `value`. Returns `true` if it was published, `false` if the
queue is full (or the horizon is reached) or `q` is `NULL`. Successful calls
are totally ordered; the values are consumed in that order.

### `mpmc_pop`

```c
uint64_t value;
bool ok = mpmc_pop(q, &value);
```

Attempts to remove the oldest value. Returns `true` and writes `*value` on
success; returns `false` if the queue is empty, `q` is `NULL`, or `value` is
`NULL`. `*value` is untouched on failure.

## C++

The same header defines one RAII type:

```cpp
namespace mpmc {
class queue {
 public:
  explicit queue(std::uint64_t capacity);
  ~queue();

  queue(queue&&) noexcept;
  queue& operator=(queue&&) noexcept;
  queue(const queue&) = delete;
  queue& operator=(const queue&) = delete;

  bool push(std::uint64_t value) noexcept;
  bool pop(std::uint64_t& value) noexcept;
};
}
```

The constructor throws `std::invalid_argument` for a non-power-of-two or
out-of-range capacity, and `std::runtime_error` if allocation fails or the
target cannot provide lock-free 16-byte compare-exchange. Moved-from queues return
`false` from `push`/`pop`. The C++ wrapper uses exceptions and requires a C++
compiler with exceptions enabled; the C API does not.

```cpp
#include "mpmc.h"

mpmc::queue q(4096);
q.push(1);
std::uint64_t v;
if (q.pop(v)) { /* v == 1 */ }
```

## Concurrency contract

- Any number of threads may call `mpmc_push` and `mpmc_pop` concurrently, in
  any mix. No external lock is needed.
- A queue handle must outlive every operation on it. `mpmc_destroy` requires
  quiescence. Publish a newly created handle to other threads with a
  happens-before edge (for example, create the threads after `mpmc_create`
  returns); do not share a partially initialized handle.
- Moving a `mpmc::queue` is not thread-safe and must not race with another
  thread using either object.
- `mpmc_push`/`mpmc_pop` are non-blocking: they contain no locks, no
  allocation, no syscalls, and no blocking on another thread. They are not
  wait-free; a thread may retry while another thread is descheduled.
- Values are 64-bit words. Ownership of a popped value transfers to the
  caller; the queue never dereferences it.

## Memory ordering and portability

- A 16-byte cell is the atomic publication unit. Cell loads and successful
  cell CAS operations are sequentially consistent; a push is one 16-byte
  compare-exchange and a pop is one 16-byte compare-exchange. The payload and
  its readiness marker are in the same cell, so a consumer cannot observe a
  value without its marker.
- Index hints are acquire-load/release-CAS 64-bit atomics. They are monotone and may lag the
  authoritative cell state; helping closes the gap.
- The cell must be 16-byte aligned and lock-free. The header asserts the
  layout; `mpmc_create` returns `NULL` if the platform-specific lock-free
  check on an aligned 16-byte probe fails. This is a runtime check, so a
  compiler that needs `-mcx16`/`-latomic` or an LSE-capable `-march` must
  provide them.
- On x86-64, compiling 16-byte atomics may require `-mcx16` and/or
  `-latomic` depending on the compiler and target. The binary also requires a
  CPU with `cmpxchg16b` (CX16); `mpmc_create` performs a CPUID check in
  addition to the atomic predicate, but you must deploy on a CX16-capable
  machine. GCC's libatomic reports 16-byte objects as not lock-free even with
  `-mcx16`; on that path the runtime check uses CPUID, and the 16-byte
  operations rely on GNU libatomic's CX16 runtime dispatch. The CMake package
  probes the build and publishes the needed flags through `mpmc::mpmc` and
  `mpmc.pc`.
  If you compile the header by hand on x86-64, pass `-mcx16` (and link
  `-latomic` if your toolchain asks for it); without CX16 support the link
  may fail, or `mpmc_create` returns `NULL` because the 16-byte CAS is not
  lock-free. GCC builds on arm64 may also need an LSE-capable `-march` and
  `-latomic`. Apple silicon is native. Linux arm64 uses the same source path
  and is covered by CI with LSE enabled. An LSE-enabled C/C++ build must run
  on an LSE-capable CPU; the C constructor's atomic predicate is compile-time.
  The Rust crate builds baseline arm64 with Clang, so it also runs on non-LSE
  hardware. GCC arm64 is rejected by the Rust build because libatomic
  lock-freedom depends on the runtime version.
- The queue uses 128-byte slots and separates the write and read hints by
  128 bytes to avoid false sharing. `tests/test_layout.c` checks the layout.

## Rust

The repository also contains the safe `mpmc-lean` Rust crate. It compiles the
same C ABI and generated kernel and exposes `mpmc_lean::Queue` with safe,
non-blocking `push`/`pop` methods. The raw FFI pointer is private. See
`docs/rust.md` for the API, platform support, and the proof/TCB boundary.

## Shared memory

A named, same-machine, multi-process channel. A channel is a bounded MPMC FIFO
of fixed-size slots; receive reads in place, and a reservation sends without
the intermediate copy. There is no broker or daemon. The hot path does not
allocate, lock, block, or make an explicit syscall. The complete user guide,
including lifecycle, crash recovery, security, and platform caveats, is
[`shared-memory.md`](shared-memory.md).

The shared-memory layer is tested and audited, not proved. See
[`proof.md`](proof.md) section 9 and
[`verification.md`](verification.md) for the source-level layout/name checks
and their bounds. It uses its own inline 16-byte atomic backend; the
in-process `__atomic` and libatomic notes above do not apply to the channel.

### C

```c
#define MPMC_SHM_NAME_MAX 200u

typedef struct mpmc_shm_config {
  uint32_t size;      /* versioned: sizeof(mpmc_shm_config) */
  uint32_t peers;     /* MPMC_SHM_PEERS_SAME_UID */
  uint64_t slots;     /* power of two, 2 .. 2^24 */
  uint64_t slot_size; /* 1 .. 1 GiB */
} mpmc_shm_config;

typedef struct mpmc_shm_ticket {
  mpmc_shm *owner;
  uint64_t slot;
} mpmc_shm_ticket;

typedef struct mpmc_shm_message {
  mpmc_shm *owner;
  uint64_t slot;
  uint64_t len;
  const uint8_t *data;
} mpmc_shm_message;

typedef struct mpmc_shm_nonce { uint64_t lo, hi; } mpmc_shm_nonce;

mpmc_shm *mpmc_shm_connect(const char *name, const mpmc_shm_config *config,
                           mpmc_shm_status *error);
void      mpmc_shm_close(mpmc_shm *channel);
mpmc_shm_status mpmc_shm_remove(const char *name, mpmc_shm_status *error);
mpmc_shm_status mpmc_shm_recover(const char *name, mpmc_shm_status *error);

mpmc_shm_status mpmc_shm_send(mpmc_shm *channel, const void *data,
                              uint64_t len);
mpmc_shm_status mpmc_shm_try_reserve(mpmc_shm *channel, void **buffer,
                                     uint64_t *capacity,
                                     mpmc_shm_ticket *ticket);
mpmc_shm_status mpmc_shm_publish(mpmc_shm *channel, mpmc_shm_ticket *ticket,
                                 uint64_t len);
mpmc_shm_status mpmc_shm_cancel(mpmc_shm *channel, mpmc_shm_ticket *ticket);
mpmc_shm_status mpmc_shm_try_recv(mpmc_shm *channel, mpmc_shm_message *message);
mpmc_shm_status mpmc_shm_release(mpmc_shm *channel, mpmc_shm_message *message);

uint64_t      mpmc_shm_capacity(const mpmc_shm *channel);
uint64_t      mpmc_shm_slot_size(const mpmc_shm *channel);
mpmc_shm_nonce mpmc_shm_generation(const mpmc_shm *channel);
uint32_t      mpmc_shm_kernel_abi(void);
uint64_t      mpmc_shm_kernel_abi64(void);
uint64_t      mpmc_shm_atomic_abi(void);
const char   *mpmc_shm_strerror(mpmc_shm_status status);
```

```c
mpmc_shm_config cfg = {
  .size = sizeof(cfg), .slots = 4096, .slot_size = 64,
  .peers = MPMC_SHM_PEERS_SAME_UID
};
mpmc_shm_status err;
mpmc_shm *ch = mpmc_shm_connect("feed", &cfg, &err);
if (!ch) { fprintf(stderr, "%s\n", mpmc_shm_strerror(err)); return 1; }

if (mpmc_shm_send(ch, "hello", 5) != MPMC_SHM_OK) { /* ... */ }

mpmc_shm_message msg;
while (mpmc_shm_try_recv(ch, &msg) == MPMC_SHM_OK) {
  consume(msg.data, msg.len); /* read in place; data is non-NULL */
  mpmc_shm_release(ch, &msg); /* consumes the token */
}
mpmc_shm_close(ch);
(void)mpmc_shm_remove("feed", NULL);
```

`MPMC_SHM_PEERS_SAME_UID` is required; `MPMC_SHM_PEERS_NONE` returns
`TRUST_NOT_DECLARED`. `mpmc_shm_send` with `NULL`/`0` is a valid empty
message; `NULL` with a nonzero length is `INVALID`. `mpmc_shm_try_recv`
leaves the message untouched on failure. The C getters and
`mpmc_shm_kernel_abi()`/`mpmc_shm_kernel_abi64()`/`mpmc_shm_atomic_abi()` are informational and
deterministic for a build.

### C++

```cpp
namespace mpmc::shm {
enum class status : int;  // mirrors mpmc_shm_status
enum class peers : std::uint32_t { none, same_uid };

struct config { std::uint64_t slots; std::uint64_t slot_size; peers trust; };
struct nonce { std::uint64_t lo; std::uint64_t hi; };

class error : public std::runtime_error { status code() const noexcept; };

class channel {
 public:
  static channel connect(std::string_view name, config cfg); // throws error
  static status remove(std::string_view name) noexcept;
  static status recover(std::string_view name) noexcept;

  status try_send(const void *data, std::uint64_t len) noexcept;
  status try_send(std::string_view data) noexcept;
  template <typename F> status send_with(F &&fn);
  status try_recv(message &out) noexcept;

  std::uint64_t capacity() const noexcept;
  std::uint64_t slot_size() const noexcept;
  nonce generation() const noexcept;
};

class message { /* move-only; data(), size(), empty(); releases on Drop */ };
}
```

```cpp
auto ch = mpmc::shm::channel::connect(
    "feed", {4096, 64, mpmc::shm::peers::same_uid});
ch.try_send("hello", 5);

for (;;) {
  mpmc::shm::message msg;
  mpmc::shm::status st = ch.try_recv(msg);
  if (st == mpmc::shm::status::empty ||
      st == mpmc::shm::status::removed) break;
  if (st != mpmc::shm::status::ok) break;
  consume(msg.data(), msg.size());
}
```

`connect` throws `error` for connection failures. `try_send`, `send_with`,
and `try_recv` return `status` and do not throw; `send_with` cancels on an
exception and throws `std::length_error` if the callback returns more than the
capacity. The callback must not close or destroy the channel, but it may move
the wrapper; the reservation remains bound to its originating handle. A channel must outlive its messages. Calling `try_recv(out)` while
`out` already owns a message returns `invalid` without modifying `out`. An
outstanding-message counter aborts on close with a live message in every build;
the C++ wrapper therefore enforces a stricter contract than the C API, which
permits abandoning an outstanding token with a slot leak. `recover` is the explicit
post-witness, pre-prefix creator-death escape hatch: it requires the exact
object-bound witness and never removes an authenticated generation.

### Rust

The safe wrapper is `mpmc_lean::shm`: `Config::new(slots, slot_size)` plus
`trust_peers(Peers::SameUid)`, `Channel::connect`, `try_send`, `send_with`,
`try_recv`, `Channel::remove`, and `Channel::recover`. `Message` dereferences to `[u8]` and
releases its slot on `Drop`; `send_with` takes
`FnOnce(&mut [u8]) -> (usize, T)` and returns `Result<T, TrySendError>`. See
[`rust.md`](rust.md) for the Rust API and [`shared-memory.md`](shared-memory.md)
for the cross-language rules.

### Status and errors

C and C++ use the same numeric statuses (`mpmc_shm_status` /
`mpmc::shm::status`). Rust maps them to operation-specific error enums.

| Status | Rust equivalent | Meaning |
|---|---|---|
| `OK` | `Ok` | Success. |
| `EMPTY` | `try_recv` `Ok(None)` | No message is available now; retry. |
| `NO_BUFFER` | `TrySendError::NoBuffer` | No free slot now; transient, retry. |
| `TOO_LARGE` | `TrySendError::TooLarge` | Payload exceeds `slot_size`; a reservation is consumed and recycled. |
| `EXHAUSTED` | `TrySendError`/`TryRecvError::Exhausted` | A queue publication/consumption horizon is reached; unreachable in practice. |
| `REMOVED` | `TrySendError`/`TryRecvError::Removed` | Retirement observed; sends stop, receives may still drain. |
| `CORRUPT` | `Corrupt` | Channel state, descriptor, object, or ownership prefix is inconsistent. |
| `FORKED` | `Forked` | Handle or token was inherited across `fork`; unusable in the child. |
| `INVALID` | prevented by the safe API | Invalid argument, null handle, wrong-owner token, or token re-entry (C precondition violation). |
| `INVALID_NAME` | `ConnectError`/`RemoveError::InvalidName` | Name is empty, too long, contains `/`/NUL, or is `.`/`..`. |
| `INVALID_CONFIG` | `ConnectError::InvalidConfig` | Config layout, geometry, or peers value is invalid. |
| `TRUST_NOT_DECLARED` | `ConnectError::TrustNotDeclared` | `MPMC_SHM_PEERS_SAME_UID`/`trust_peers` was not declared. |
| `TIMEOUT` | `Timeout` | Namespace or `.live` lock wait timed out. |
| `BUSY` | `Busy` | A holder or initializer is busy; retry. |
| `MISMATCH` | `Mismatch` | Existing channel has a different geometry or identity. |
| `VERSION_MISMATCH` | `VersionMismatch` | Existing channel uses an incompatible version or ABI. |
| `PERMISSION` | `Permission` | Object or sidecar has the wrong owner or mode. |
| `IO` | `Io` | I/O or mapping failure. |
| `UNSUPPORTED` | `Unsupported` | Required lock-free 16-byte atomics are unavailable. |
| `NO_SPACE` | `NoSpace` | Backing store is full. |
| `NOT_FOUND` | `remove` returns `Ok(())` | No object exists for the name; removal is idempotent. |
| `NAME_COLLISION` | `NameCollision` | The hashed shm name belongs to a different channel scope. |

### Token rules

- A `mpmc_shm_ticket` is a single-use writable reservation. `publish` consumes
  a valid current-process ticket on every accepted outcome, including
  `TOO_LARGE` and `EXHAUSTED`; `INVALID`/`FORKED` preserve it. `cancel`
  consumes it before recycling.
- A `mpmc_shm_message` is a single-use received message with immutable data.
  `release` consumes it
  and nulls `owner`/`data`. `message.data` is non-NULL even when `len == 0`.
- A wrong-owner or out-of-range token returns `INVALID` and does not consume
  the legitimate token. A stale in-range token cannot be detected; exactly-once
  disposition is a C/C++ precondition.
- C permits closing a handle with an outstanding token: the token is
  abandoned, its slot leaks for that generation, and the token must never be
  used again. C++ is stricter and aborts on close with a live message. Do not
  call another operation on the handle concurrently with `close`.
- `REMOVED` is nonterminal. A reservation admitted before retirement may still
  publish; a later receive may still deliver it. A final drain requires
  producer quiescence.
- A failed recycle (an exhausted free queue or a corrupt descriptor) leaks
  the slot. `publish` never makes partial data visible.

## C# binding

The safe `Mpmc.Lean` package wraps the in-process queue as `MpmcQueue` and the
shared-memory channel as `ShmChannel`. Shared-memory payloads use scoped
`Span<byte>` callbacks for zero-copy send/receive, with a copy-out receive
overload for asynchronous consumers. Retained reservation/receive tokens are
available through reusable session classes; the native ticket/message structs
are never exposed. Closing a C# channel with a Held session token abandons it
unless a session `Dispose`, failed acquisition, or callback exception triggers
cleanup while an operation holds a lease; an in-flight callback that returns
normally recycles the token only if a session `Dispose` request is pending.
See [`csharp.md`](csharp.md).

## FFI

The library exports the four queue symbols with C linkage: `libmpmc.a` by
default, or a shared library with `-DBUILD_SHARED_LIBS=ON`. It is ordinary C
with no Lean runtime dependency; the only allocation is the queue storage in
`mpmc_create`. The shared-memory API (`mpmc_shm_*`) is exported by the same
library and requires `-pthread` on Linux and macOS (the CMake and pkg-config
packages add it). The installed headers include `mpmc.h`, `mpmc/shm.h`, and
`mpmc/shm.hpp`; `pkg-config --cflags --libs mpmc` supplies the include and
link flags for either API.

```python
# Build with -DBUILD_SHARED_LIBS=ON; the default is a static archive.
import ctypes
lib = ctypes.CDLL("./libmpmc.so")  # or libmpmc.dylib on macOS
lib.mpmc_create.restype = ctypes.c_void_p
lib.mpmc_create.argtypes = [ctypes.c_uint64]
q = lib.mpmc_create(4096)
lib.mpmc_push.argtypes = [ctypes.c_void_p, ctypes.c_uint64]
lib.mpmc_push.restype = ctypes.c_bool
lib.mpmc_push(q, 42)
lib.mpmc_destroy.argtypes = [ctypes.c_void_p]
lib.mpmc_destroy(q)
```

## Limits

- Capacity: power of two, 2 … 2²⁴.
- Payload: one `uint64_t`.
- No `size`, `peek`, `clear`, `replace`, or SPSC mode in the in-process public
  API. The internal kernel and tests retain an approximate size and a
  small-horizon constructor for verification.
- The shared-memory channel is a separate API with fixed-size byte slots,
  `2 … 2²⁴` slots, and payloads up to 1 GiB. It is not a general allocator;
  use separate channels for different size classes. See
  [`shared-memory.md`](shared-memory.md).
