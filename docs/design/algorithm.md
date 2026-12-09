<!--
SPDX-FileCopyrightText: 2026 Mohammad Mahdi Abdollahpour
SPDX-License-Identifier: CPAL-1.0
-->

# Algorithm

How the bounded MPMC queue in the cell/marker family works: cell layout, slot
invariant, push and pop, helping, and memory ordering.

The proof and pseudocode use a **sequentially consistent** model. The C code
uses SC cell atomics and acquire/release hints; compiler and machine lowering
are a trusted obligation, not a theorem.

## At a glance

| Item             | Value                                                  |
| ---------------- | ------------------------------------------------------ |
| Slots            | `C`, a power of two in `[2, 2^24]`                     |
| Payload          | One 64-bit word                                        |
| Publication unit | One 16-byte cell: marker and payload                   |
| Hints            | `write_index`, `read_index`; monotone, may lag by one  |
| Public horizon   | `2^63 - C`; a test constructor may use a smaller limit |

## Layout

```text
offset 0     magic, version, cell size, capacity, mask, limit, ...
offset 128   write_index   (atomic uint64, own 128-byte line)
offset 256   read_index    (atomic uint64, own 128-byte line)
offset 384   slot 0 cell   (16 bytes used, 128-byte stride)
             slot 1 cell
             ...
```

A slot holds:

```c
typedef struct {
  alignas(16) uint64_t marker;
  uint64_t payload;
} mpmc_cell;
```

The whole 16-byte object is loaded and stored atomically with GCC/Clang
`__atomic` builtins.

- A compare-exchange compares and replaces both words, so publishing a value
  and publishing its readiness are one operation.
- A reader can never see a marker for position `p` with a payload from another
  position.

### Marker

A marker is:

```text
marker = 2 * position + ready     ready in {0, 1}
```

| Marker | Meaning                                                        |
| ------ | -------------------------------------------------------------- |
| even   | Empty for that position: not published, or consumed and reset. |
| odd    | Published at that position; the payload is the value.          |

### Slot mapping

Position `p` uses slot `p & (C - 1)`. Each slot has a 128-byte stride, so
adjacent slots do not share a cache line.

The slot array starts at offset 384.
`bindings/c/tests/test_layout.c` checks stride and alignment.

## Slot invariant

Let `W` be the next position to publish and `R` the next to consume. Both are
ghost counters in the proof; the implementation stores only the two hints.

For slot `j`:

```text
slotPos(R, j, C) = the unique p in [R, R+C) with p % C = j
                 = j + ceil((R - j) / C) * C
```

The protocol invariant is:

> Slot `j` always describes the first position at or after `R` that maps to
> `j`. It is ready exactly when that position is below `W`.

`slotPos` is unique because `[R, R+C)` contains exactly one representative of
each residue mod `C`. That uniqueness is the load-bearing lemma; the rest is
arithmetic.

### Consequences

- At `w = W`, slot `W & (C-1)` is empty at `W` when `W - R < C`, and full at
  `W - C` when `W - R = C`. A push publishes or reports full.
- At `r = R`, slot `R & (C-1)` is full at `R` when `R < W`, and empty at `R`
  when `R = W`. A pop consumes or reports empty.
- A consumed cell resets to `position + C` with a zero payload. The next
  publication at that slot is exactly `position + C`.

## Push

```text
loop:
  w = load(write_index, acquire)
  if w >= limit: return EXHAUSTED
  cell = load(slot[w & mask], seq_cst)
  p = cell.marker >> 1

  if p == w:
    if cell is empty:
      CAS(cell, cell, { marker: 2*w+1, payload: value },
          seq_cst, seq_cst)
      on success:
        CAS(write_index, w, w+1, release)   # may fail; another thread helped
        return OK
    else:
      # w is already published; the hint is stale
      CAS(write_index, w, w+1, release)
      continue

  behind = w - p                    # unsigned 64-bit subtraction
  if behind == capacity: return FULL
  if behind > 2^63:
    # marker is ahead of the hint: the slot was already consumed
    CAS(write_index, w, w+1, release)
    continue
  # stale snapshot; the SC invariant proves this unreachable
```

- The cell CAS is the publication point. It expects the whole empty cell, so it
  succeeds only if the cell has not moved on. The payload is written in the same
  CAS.
- The hint advance is a compare-exchange from `w` to `w+1`, not a store. A
  producer descheduled after its cell CAS cannot move the hint backwards after
  another producer advanced it. Hints are monotone.

## Pop

```text
loop:
  r = load(read_index, acquire)
  if r >= limit: return EXHAUSTED
  cell = load(slot[r & mask], seq_cst)
  p = cell.marker >> 1

  if p == r:
    if cell is ready:
      CAS(cell, cell, { marker: 2*(r+C), payload: 0 },
          seq_cst, seq_cst)
      on success:
        value = cell.payload          # from the local snapshot
        CAS(read_index, r, r+1, release)
        return OK
    else:
      return EMPTY

  ahead = p - r
  if ahead < 2^63:
    # another consumer took r; help the hint forward
    CAS(read_index, r, r+1, release)
    continue
  # stale snapshot; the SC invariant proves this unreachable
```

- The pop cell CAS is sequentially consistent, matching the load that classified
  the cell. After a successful CAS, the payload is read from the local snapshot;
  the CAS compared the whole cell, so that snapshot is the published payload.
- The acquire hint load and release hint CAS order hint advancement around the
  cell update.
- The pop resets the cell to empty at `r + C` with zero payload. The next
  producer must CAS against that exact empty cell, so a stale producer cannot
  publish into a cell that has moved on.

## Hints and helping

`write_index` and `read_index` are hints, not authoritative counters.

- They are monotone, advance by at most one, and may lag by at most one.
- Any thread that sees a published-but-unadvanced write, or a
  consumed-but-unadvanced read, may advance the hint with a release
  compare-exchange.
- A cell CAS winner may be descheduled before advancing the hint. Another
  participant sees the new cell state and helps. No thread waits for a
  particular thread, which is why the queue is non-blocking.
- The queue is not wait-free: a thread can lose races indefinitely, and no
  finite retry bound is mechanized.
- There is at most one pending advance per cursor: `W - w <= 1` and `R - r <= 1`.
  A cell CAS publishes at most one position and the hint advances by exactly one.
  The helping guards are `W = w + 1` and `R = r + 1`.

## False returns

### FULL and EMPTY

- A push returns `FULL` only when slot `w` holds the full cell at decoded
  position `w - C` (the raw marker is `2*(w-C)+1`, ready bit set), which happens
  exactly when `W - R = C` and `w = W`.
- A pop returns `EMPTY` only when slot `r` holds position `r` with the ready bit
  clear; the raw marker is `2*r`, and this happens exactly when `R = W` and
  `r = R`.
- A stale hint causes helping and a reload, so a merely late thread cannot cause
  a false `FULL` or `EMPTY` in the SC model.

### EXHAUSTED

`EXHAUSTED` is permanent. Positions at or above `limit` are never published. A
push at `W = limit` or a pop at `R = limit` returns `EXHAUSTED`; published
values can still be drained.

The default limit is `2^63 - C`: the reset of position `limit - 1` writes
`2*(limit - 1 + C)`, which must fit an unsigned 64-bit word. A smaller limit is
useful in tests.

## Memory ordering

| Operation            | Order             | Why                                                 |
| -------------------- | ----------------- | --------------------------------------------------- |
| Cell load            | seq_cst           | SC snapshot; aligns C with the SC proof             |
| Push cell CAS        | seq_cst / seq_cst | Publishes payload and readiness as one unit         |
| Pop cell CAS         | seq_cst / seq_cst | Consumes and resets; latest reset visible           |
| Hint load            | acquire           | Acquires the cell state ordered before the hint CAS |
| Hint CAS             | release           | Publishes the preceding cell state                  |
| Creation / cell init | relaxed           | No concurrent access before handle publication      |

Only the cell carries a payload. Hints say where to look; a stale hint costs
work but cannot cause a wrong result, because a successful cell CAS validates
the whole cell.

The no-false-`FULL`/`EMPTY` argument applies to the SC kernel model; those
returns do not perform a cell CAS, and the C lowering and weak-memory refinement
remain trusted.

## Capacity, alignment, horizon

- `C` is a power of two in `[2, 2^24]`; the mask `p & (C - 1)` equals `p % C`.
- The allocation is 128-byte aligned. Each cell is at offset 0 of its
  128-byte slot; each hint owns a 128-byte line.
- `limit` is in `[1, 2^63 - C]`; the default is `2^63 - C`. A smaller limit is
  useful in tests because it makes `EXHAUSTED` reachable.

## Not provided

- The queue itself has no `peek`, `clear`, replace/conflation, blocking
  backpressure, dynamic growth, SPSC specialization, or arbitrary payloads.
- The shared-memory channel is a separate layer built from two queue kernels;
  see [the shared-memory design](shared-memory-design.md).
- `clear` would need quiescence and a new generation/epoch argument; leaving it
  out keeps the checked state machine small.

## See also

- [Queue concept](../concepts/queue.md)
- [Proof design](proof.md)
- [Shared-memory design](shared-memory-design.md)
- [Verification boundary](../concepts/verification-boundary.md)
- [C API](../bindings/c.md)
