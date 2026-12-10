<!--
SPDX-FileCopyrightText: 2026 Mohammad Mahdi Abdollahpour
SPDX-License-Identifier: CPAL-1.0
-->

# Proof

Theorem inventory, model scope, and the trusted base for the queue and channel;
read the [verification boundary](../concepts/verification-boundary.md) first if
you only need the claim.

## At a glance

| Claim                                                                                                               | Lean theorem/name                                                                                                                                                          | File                                              | Scope/hypotheses                                                                                                                                                        |
| ------------------------------------------------------------------------------------------------------------------- | -------------------------------------------------------------------------------------------------------------------------------------------------------------------------- | ------------------------------------------------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| FIFO: consecutive push/pop positions and values in order                                                            | `trace_fifo`; `GPath.fifo`, `initial_fifo`                                                                                                                                 | `Mpmc/Linearizable.lean`; `Mpmc/KernelTrace.lean` | Finite abstract trace from `Inv`, or finite sequentially consistent (SC) kernel schedule under the bounds below; `initial_fifo` starts from the concrete initial state. |
| Linearizability with real-time order, legal failure observations, and caller-visible outputs                        | `trace_linearizable`, `initial_linearizable`                                                                                                                               | `Mpmc/KernelBuild.lean`                           | Finite SC kernel schedule from the concrete initial state; §§8.3–8.5 give status, coverage, and return provenance.                                                      |
| Cell refinement: exact marker and payload, abstract CAS guards, one abstract action per successful CAS              | `Ref`, `push_ref`, `pop_ref`, `helpW_ref`, `helpR_ref`                                                                                                                     | `Mpmc/Protocol.lean`                              | Invariant abstract state and matching concrete memory.                                                                                                                  |
| Executable kernel refinement: success, failure, help, and simulation under interference                             | `KRef`, `push_success`, `pop_success`; `push_local_step`, `pop_local_step`, `gstep_sim`                                                                                    | `Mpmc/KernelRef.lean`; `Mpmc/KernelSim.lean`      | Fixed-fuel, no-interference runs in §5; arbitrary SC interference in §8.                                                                                                |
| Shared-memory layout: alignment, non-overlap, signed-64-bit size bound, and payload and descriptor containment      | `LayoutOK`, `layoutOK`, `totalBytes_lt_two_pow_63`, `cap_can_reject_valid`                                                                                                 | `Mpmc/ShmLayout.lean`                             | `Valid` geometry; descriptor containment uses an in-range decoded slot and length. The cap can reject valid geometry.                                                   |
| Abstract shared-memory slot ownership and data FIFO                                                                 | `Step.inv`, `Steps.inv`, `counts_partition`, `Inv.ids_duplicate_free`, `publishOk_appends`, `receive_pops_head`                                                            | `Mpmc/Shm.lean`                                   | One SC channel; assumes queue effects and per-queue horizons.                                                                                                           |
| Requeue consumes one message, preserves payload/length, appends one publication event, and leaks on horizon failure | `requeueOk_inv`, `requeueOk_appends`, `requeueOk_consumes_message`, `requeue_payload_stable`, `requeue_freeq_unchanged`, `requeue_nonok_status`, `requeue_full_impossible` | `Mpmc/Shm.lean`                                   | One SC channel; abstract CAS effect; data-queue horizon failure modeled as a leak.                                                                                      |

### Not claimed

- Correctness of the C printer, compiler or 16-byte atomic lowering, or a
  C11/C++ weak-memory refinement.
- Verification of the C/Rust/C# wrappers, the shared-memory C channel and its
  two-kernel composition, the C requeue/remove/backend entry points, or the
  POSIX lifecycle.
- Kernel or channel lock-freedom, wait-freedom, or liveness; §7 proves finite
  bounds and a conditional retry charge.

### Model scope

The Lean kernel indexes logical workers by `kind : Fin n → Kind`, fixing each
worker's push or pop role.

- The C API allows any OS thread to call either function; a real thread that
  switches roles is represented by a fresh logical worker for each call.
- Each invocation starts from the fresh start local, and logical workers share
  only queue state: this is not a one-to-one model of OS threads.

### Public limits

- The C API accepts capacity `2..2^24`, a power of two.
- The Lean theorems use `C = 2^k`, `0 < C`, and `C <= 2^24`. The public minimum
  of 2 is a separate constructor check.
- Both use `limit < 2^63`, `limit + C <= 2^63`, and a finite trace.

### Fixed-fuel rows

The §5 success, full, empty, and exhausted rows assume the stated hint relation,
`W < limit` for success, and the occupancy guard for full/empty as listed. They
are not global-schedule theorems.

### Global-run rows

- `GPath.fifo` assumes `Inv C limit s`, `GRef C limit kind s g`, and the
  configuration bounds.
- `Exec.exists_obs_history` assumes a nonempty logical-worker set (`0 < n`).
- `trace_linearizable` takes the move list as a parameter;
  `initial_linearizable` produces one existentially.

The theorem inventory below is in `Mpmc/` and is checked by `lake build` with no
`sorry`.

## 1. Abstract machine (`Mpmc/Abstract.lean`)

`AbsState V` has ghost counters `W` (published) and `R` (consumed), their hints
`w` and `r` (all `Nat`), and `val : Nat → Option V`.

| `Inv C limit s` field | Meaning                                  |
| --------------------- | ---------------------------------------- |
| `hR_le_W`             | `R <= W`                                 |
| `hocc`                | `W - R <= C`                             |
| `hw_le`, `hW_le_w`    | `w <= W <= w + 1`                        |
| `hr_le`, `hR_le_r`    | `r <= R <= r + 1`                        |
| `hlimit`              | `W <= limit`                             |
| `hval_some`           | Every position below `W` has a value.    |
| `hval_none`           | Every position at or above `W` has none. |

| `Step C limit s a s' r` action | Guard                              | Effect                                              |
| ------------------------------ | ---------------------------------- | --------------------------------------------------- |
| `push v`                       | `w = W`, `W - R < C`, `W < limit`  | Append `v` at `W`, advance `W`, return `.pushed W`. |
| `pop`                          | `r = R`, `R < W`, `val R = some v` | Advance `R`, return `.popped R v`.                  |
| `helpW`                        | `W = w + 1`                        | Advance `w`.                                        |
| `helpR`                        | `R = r + 1`                        | Advance `r`.                                        |

- `initial_inv` establishes the invariant for the empty queue.
- `Inv.step` preserves it on every transition, and `Steps.inv` lifts
  preservation to finite runs.
- Push uses `w = W` for `W+1 <= w+1` and `W-R < C` for occupancy; pop uses
  `R < W` for `R+1 <= W`.

### FIFO labels

`Steps C limit s0 as sf rs` is a finite run with results `rs`; `pushLabels` and
`popLabels` filter those results to their sequence numbers.

- `pushLabels_eq_range'`: `pushLabels rs = List.range' s0.W (sf.W - s0.W)`.
- `popLabels_eq_range'`: `popLabels rs = List.range' s0.R (sf.R - s0.R)`.

From the initial state the labels are `0, 1, ..., W-1` for successful pushes and
`0, 1, ..., R-1` for successful pops, in trace order. Section 4 adds the value
half of FIFO.

## 2. Slot view (`Mpmc/View.lean`)

```lean
def slotQ (R j C : Nat) : Nat := (R + C - 1 - j) / C
def slotPos (R j C : Nat) : Nat := j + slotQ R j C * C
```

`slotPos R j C` is the first position `>= R` in slot `j`. The ceiling form uses
`Nat` truncating subtraction to handle `R <= j`.

| Lemma            | Result                                                               |
| ---------------- | -------------------------------------------------------------------- |
| `slotPos_mod`    | `slotPos R j C % C = j` for `j < C`.                                 |
| `slotPos_ge`     | `R <= slotPos R j C`.                                                |
| `slotPos_lt`     | `slotPos R j C < R + C`.                                             |
| `slotPos_unique` | If `R <= p`, `p < R + C`, and `p % C = j`, then `p = slotPos R j C`. |

The window `[R, R+C)` has exactly one representative of each slot. Its position
depends only on `R`, `j`, and `C`, and all guard equivalences reduce to this
uniqueness.

## 3. Cell protocol (`Mpmc/Protocol.lean`)

```lean
structure Cell (V) where
  marker : Nat
  payload : V

def emptyCell z p := ⟨2*p, z⟩
def fullCell p v  := ⟨2*p + 1, v⟩
```

`viewCell z C s j` uses position `p = slotPos s.R j C`: the cell is full (odd
marker) iff `p < s.W`, with payload from `s.val p` when full and `z` otherwise.
Thus `(W, R, C)` determines each slot's position and marker, and the abstract
value map supplies its exact payload.

`Mem` has two hints and `cells : Nat -> Cell V`. `Ref z C s m` requires
`m.w = s.w`, `m.r = s.r`, and `m.cells j = viewCell z C s j` for each `j < C`.

| Theorem                  | Effect                                                                                                 |
| ------------------------ | ------------------------------------------------------------------------------------------------------ |
| `push_ref`               | Successful push CAS at `s.W % C` writes `fullCell s.W v` and establishes `Ref` for `pushState s v`.    |
| `pop_ref`                | Successful pop CAS at `s.R % C` writes `emptyCell z (s.R + C)` and establishes `Ref` for `popState s`. |
| `helpW_ref`, `helpR_ref` | Advancing the corresponding hint is exactly the `helpW` or `helpR` transition.                         |

| Guard lemma                         | Cell at the hint                                                                                    |
| ----------------------------------- | --------------------------------------------------------------------------------------------------- |
| `slotPos_push`                      | At `w = W` and `W - R < C`, slot `W % C` has position `W`.                                          |
| `slotPos_push_full`                 | At `w = W` and `W - R = C`, that slot has position `W - C` and is full, so the code returns `FULL`. |
| `slotPos_self`, `slotPos_succ_self` | At `r = R`, slot `R % C` has position `R`, then `R + C` after consumption.                          |
| `helpW_cell`                        | At `W = w + 1`, the cell at `w` is `full(w)` or `empty(w + C)`; both take the help path.            |
| `helpR_cell`                        | At `R = r + 1`, the cell at `r` is `full(r + C)` or `empty(r + C)`; both take the help path.        |

Each successful whole-cell CAS performs one abstract transition, publishing
payload and readiness together.

- `Ref` makes the expected snapshot unique: push can succeed only on the exact
  empty cell at `W` and pop only on the exact full cell at `R`.
- There is no ABA within the ring: a cell that has moved on carries a different
  marker (or lap), and the whole-cell comparison rejects it.

## 4. FIFO values (`Mpmc/Linearizable.lean`)

- `Step.val_lt_W` / `Steps.val_lt_W`: a push writes only its own position;
  already published values are stable.
- `Step.val_stable` / `Steps.val_stable`: a value below the read counter never
  changes.
- `pushValues_eq_map`: pushed values in order are the final values at
  `s0.W, s0.W+1, ...`.
- `popValues_eq_map`: popped values in order are the final values at the
  consumed positions:

  ```lean
  (popValues rs).map some =
    (List.range' s0.R (sf.R - s0.R)).map (fun i => sf.val i)
  ```

`trace_fifo` combines both label ranges and both value lists.

- From the initial state, successful pops return positions `0, 1, ..., R-1` and
  values `val 0, ..., val (R-1)` in order.
- Each push publishes at its returned position and each pop consumes at its
  returned position, giving a legal sequential FIFO history with the assigned
  responses.
- The caller-visible `out0`/`out1` stores are tied to the abstract results by
  the post-success stage invariants, `RetObs.sound`, and `trace_linearizable`
  (§§8.4–8.5).

### Real-time order

A successful push or pop linearizes at its cell CAS, where `W` or `R` increments.
If A completes before B starts, A's linearization point precedes B's.

- `TimedOp.lin_lt_of_ret_lt_inv` and `History.real_time_order` prove the index
  form `a.ret < b.inv → a.lin < b.lin` in `Mpmc/History.lean`.
- `History.Linearizes` is the trace premise for `trace_fifo`.
- In `Mpmc/ObsHistory.lean`, `ObsHistory.real_time` proves `RespectsRealTime`
  from the recorded `inv <= lin <= ret`.
- `initial_linearizable` proves `Linearizes` and `RespectsRealTime` for the
  history built from real schedule indices (§8.4).

## 5. Executable kernel (`Mpmc/Kernel.lean`, `Mpmc/KernelRef.lean`, `Mpmc/Codegen.lean`)

`Kernel.lean` defines the CFG interpreted over `MState`:

| Name                                  | Role                                                                                 |
| ------------------------------------- | ------------------------------------------------------------------------------------ |
| `Expr`                                | `u64` variables and parameters (`capacity`, `mask`, `limit`, `value`).               |
| `Op`                                  | Set, cell load/CAS, hint load/CAS, output store.                                     |
| `Term`                                | Goto, branch, return, and an unused trap term; push/pop use a `goto` retry fallback. |
| `Program`                             | Named blocks, register count, and output count.                                      |
| `execOp` / `execOps` / `step` / `run` | Executable semantics.                                                                |
| `pushProgram`, `popProgram`           | The two hot loops.                                                                   |

`KernelRef.lean` relates the kernel and abstract states:

```lean
structure KRef (C limit : Nat) (s : AbsState UInt64) (st : MState) : Prop where
  hcap   : st.params.capacity.toNat = C
  hmask  : st.params.mask.toNat = C - 1
  hlimit : st.params.limit.toNat = limit
  hw     : st.hintW.toNat = s.w
  hr     : st.hintR.toNat = s.r
  hcells : ∀ j, j < C → kcellToCell (st.cells j) = viewCell 0 C s j
```

The fixed-fuel runs below assume no interference. The fuel counts are exact for
these runs; the global composition in §8 assumes `Inv`, `GRef`, and
configuration bounds instead. `scripts/CheckAxioms.lean` audits the theorem
axioms.

| Theorem           | Hypothesis and result                                                                                                                                                                                                                                           |
| ----------------- | --------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `push_success`    | `w = W`, `W < limit`, `W - R < C`: `run 5 pushProgram` returns `OK`, publishes at `s.W`, advances the write hint, and leaves the cells of `pushState s v`. The combined post-state is the hint-advanced push state, not `KRef` for the un-advanced `pushState`. |
| `pop_success`     | `r = R`, `R < limit`, `R < W`: `run 5 popProgram` returns `OK`, outputs `val s.R`, advances the read hint, and leaves the cells of `popState s`. The combined post-state is the hint-advanced pop state.                                                        |
| `push_full`       | `w = W`, `W < limit`, `W - R = C`: `run 4 pushProgram` returns `FULL` without changing shared state.                                                                                                                                                            |
| `pop_empty`       | `r = R`, `R < limit`, `R = W`: `run 4 popProgram` returns `EMPTY` without changing shared state.                                                                                                                                                                |
| `push_exhausted`  | `w = W = limit`: `run 2 pushProgram` returns `EXHAUSTED` without changing shared state.                                                                                                                                                                         |
| `pop_exhausted`   | `r = R = limit`: `run 2 popProgram` returns `EXHAUSTED` without changing shared state.                                                                                                                                                                          |
| `push_help_full`  | Lagging write hint and slot `full w`: `run 4 pushProgram` helps `w` to `w+1` and loops, preserving `KRef`.                                                                                                                                                      |
| `push_help_empty` | Lagging write hint and slot `empty (w+C)`: `run 5 pushProgram` helps and loops, preserving `KRef`.                                                                                                                                                              |
| `pop_help`        | Lagging read hint and slot `full/empty (r+C)`: `run 4 popProgram` helps `r` to `r+1` and loops, preserving `KRef`.                                                                                                                                              |

`KRef.push_cell`, `KRef.pop_cell`, `KRef.push_cell_full`, and
`KRef.pop_cell_empty` connect loaded markers/payloads to `viewCell`; `Mem.ext'`
and `add_one_toNat` support the proof. On success the cell CAS writes the cell
of `push_ref` or `pop_ref`, and the hint CAS performs `helpW` or `helpR`.

### Generated C and trace tests

`Codegen.lean` prints the same programs with these signatures:

```c
static inline uint64_t mpmc_kernel_push(struct mpmc_queue *q, uint64_t capacity,
                                        uint64_t mask, uint64_t limit,
                                        uint64_t value, uint64_t *out0);
static inline uint64_t mpmc_kernel_pop(struct mpmc_queue *q, uint64_t capacity,
                                       uint64_t mask, uint64_t limit,
                                       uint64_t *out0, uint64_t *out1);
```

Both the C library and the header-only C/C++ API compile
`bindings/c/include/mpmc/detail/kernel.inc`. The generated algorithm calls four
hand-written hooks declared in `bindings/c/include/mpmc/detail/atomics.h`:
`mpmc_load_cell`, `mpmc_cas_cell`, `mpmc_load_u64`, and `mpmc_cas_u64`.

- The in-process API uses GCC/Clang `__atomic` wrappers, including 16-byte cell
  load/CAS.
- `bindings/c/src/mpmc_shm.c` defines `MPMC_SHM_ATOMICS=1` before including
  `impl.h` to select the audited shared-memory backend.

`KernelTest.lean` generates deterministic traces and checks the interpreter
against a simple FIFO model; `bindings/c/tests/test_kernel_trace.c` replays the
same eight checked-in traces through the generated C:

| Trace file                                    | Capacity, limit, and workload                                                 |
| --------------------------------------------- | ----------------------------------------------------------------------------- |
| `bindings/c/tests/kernel_trace.txt`           | Capacity 4, limit 100000, 5000 operations; heavy wraparound and full/empty.   |
| `bindings/c/tests/kernel_trace_exhaust.txt`   | Capacity 8, limit 12, 400 operations; hits `EXHAUSTED`.                       |
| `bindings/c/tests/kernel_trace_fuzz_1..6.txt` | Six mixed traces: capacities 2, 4, 16, 64, 256, 1024 and 300–3000 operations. |

## 6. Concurrent event composition (`Mpmc/Concurrent.lean`)

`EventStep z C limit hC s m a r s' m'` composes the per-CAS protocol at the SC
shared-memory level:

| Constructor | Shared effect                                                | Abstract action/result |
| ----------- | ------------------------------------------------------------ | ---------------------- |
| `stutter`   | None                                                         | `none`, `none`         |
| `push`      | `m.cells (h % C) = emptyCell z h` becomes `fullCell h v`     | `.push v`, `.pushed h` |
| `pop`       | `m.cells (h % C) = fullCell h p` becomes `emptyCell z (h+C)` | `.pop`, `.popped h p`  |
| `helpW`     | `m.w = h` becomes `h+1`                                      | `.helpW`, `.helped`    |
| `helpR`     | `m.r = h` becomes `h+1`                                      | `.helpR`, `.helped`    |

Push/pop carry the hint provenance `h ≤ s.w` / `h ≤ s.r`;
`viewCell_empty_self` / `viewCell_full_self` derive `h = s.W` / `h = s.R`, the
occupancy guard, and payload equality. The help constructors carry
`s.W = h+1` / `s.R = h+1` directly.

- `EventStep.step`: a non-stutter event is exactly an abstract `Step`.
- `EventStep.ref`: a non-stutter event preserves `Ref`; stutter is the identity
  on shared memory.
- `EventSteps.steps`: a finite event list with stutters yields abstract `Steps`
  with the same actions/results.
- `EventSteps.ref`: the whole list preserves `Ref`.

`trace_fifo` therefore applies to any finite admissible event list: successful
push/pop positions and pop values are FIFO, and the per-CAS linearization points
compose.

`EventStep`/`EventSteps` do not exclude spurious `FULL`, `EMPTY`, or `EXHAUSTED`
returns because they do not model those returns; §5 covers isolated runs and
§8.3 adds concurrent failure observations.

`EventStep.push_of_cellRef` and `EventStep.pop_of_cellRef` show that a successful
whole-cell CAS is a legal push/pop using only `CellRef` and a hint lower bound.
Exact hint values are irrelevant to cell safety.

## 7. Progress: finite bound and retry charge (`Mpmc/Potential.lean`, `Mpmc/Progress.lean`)

| Quantity                        | Proved bound or witness                                                                                                                                                                         |
| ------------------------------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `psi s = s.W + s.R + s.w + s.r` | Strictly increases on every non-stutter event (`EventStep.psi_lt`); weakly increases on every event and finite trace (`EventSteps.psi_mono`).                                                   |
| Event count                     | `as.length ≤ psi s' - psi s` (`EventSteps.length_le_psi`); `GPath.events_bounded` lifts the bound to any finite global kernel path.                                                             |
| `cellClock s = s.W + s.R`       | Monotone on every event (`EventStep.cellClock_mono`); strictly increases when a cell marker increases (`EventStep.cellClock_lt_of_cell_marker_lt`).                                             |
| Changed marker                  | `EventSteps.event_of_cell_change` witnesses at least one non-stutter event; `GPath.event_of_cell_change` gives a nonempty abstract event trace for a changed marker along a finite kernel path. |

### Retry charge

`Attempt` records one pending thread's cell CAS outcome and the counts of
successful cell CASes by other threads at the last load (`loaded`) and at the
attempt (`successes`).

- A `PendingChain c0 as cN` consists of failed attempts with
  `loaded < successes`, each next attempt starting at or after the previous
  `successes`.
- `CompletedChain` adds a final successful attempt.

| Lemma                                   | Conditional bound                                              |
| --------------------------------------- | -------------------------------------------------------------- |
| `pending_failures_le`                   | `countFailures as ≤ cN - c0`.                                  |
| `completed_failures_le`                 | Same bound including the final successful attempt.             |
| `pending_failures_bounded`              | If `cN - c0 ≤ k`, the pending thread has at most `k` failures. |
| `pending_failures_bounded_of_successes` | Same bound with hypothesis `cN ≤ k + c0`.                      |

If a failed whole-cell CAS means the marker changed since its load, another
thread succeeded in between; reloading after each failure charges each failure
to a distinct success. Under the chain premises, `k` failures certify at least
`k` successful cell CASes by other threads. A successful CAS is a linearization
event, not necessarily a completed call.

### Not proved

The kernel-to-progress bridge would have to extract `loaded < successes` and
reload ordering from a `GPath` and bound help iterations; neither is proved. A
thread that is never scheduled is not guaranteed to complete, and the finite
bound supplies no machine-checked fair-scheduler liveness theorem.

## 8. Kernel stage simulation and finite global runs

### 8.1 Per-thread stage invariants (`Mpmc/KernelSim.lean`)

`PushInv` and `PopInv` track the phase, loaded hint and its relation to the
abstract hint, slot and snapshot marker/position, marker lower bound under
interference, pre-CAS and pre-help register shapes, and provenance of legal
failures.

They omit the retry fallback entries (push block 10, pop block 9):
`push_step8_running` / `pop_step5_running` prove the only edges to those entries
untaken, so all reachable states are covered.

`push_local_step` and `pop_local_step` case-split on the stage invariant: every
reachable operation-level step is one `EventStep` or a stutter that leaves
abstract state and shared memory unchanged.

- `PushInv.mono` / `PopInv.mono` preserve the local facts under arbitrary
  interference; the simulation preserves `SharedRef`.
- `Mpmc/KernelClassify.lean` contains the four `*_of_success` lemmas and
  `push_load_dec` / `pop_load_dec`, which classify a loaded cell.
- `SharedRef` and `initShared_ref` in `Mpmc/KernelConcurrent.lean` give the
  shared invariant and its initial state.

| Kernel step                                              | Classification                                                                        |
| -------------------------------------------------------- | ------------------------------------------------------------------------------------- |
| Cell/hint load, register operation, failed cell/hint CAS | Stutter.                                                                              |
| Successful cell CAS                                      | Exactly one push/pop via `pushCas_event_of_success` / `popCas_event_of_success`.      |
| Successful hint CAS                                      | Exactly one helpW/helpR via `pushHint_event_of_success` / `popHint_event_of_success`. |

`gstep_sim` lifts the per-thread result: given `Inv C limit s`,
`GRef C limit kind s g`, the configuration bounds, and `GStep kind g i g'`, it
produces `s'` with `GRef C limit kind s' g'` and either one abstract event or a
stutter with `s' = s` and unchanged shared memory.

- `GRef` combines `SharedRef` with each worker's `ThreadInv`.
- `ThreadInv.mono` preserves the invariant of every other worker.

### 8.2 Finite global paths (`Mpmc/KernelTrace.lean`)

`GPath kind g g'` is a finite sequence of global steps and explicit invocations
(`GInvoke`), which reset a returned worker to block 0 with a new payload.
`GPath.events` composes `gstep_sim` with `EventSteps` by induction, producing an
abstract trace from the initial abstract state to one still satisfying `GRef`.

| Theorem        | Consequence                                                                                                                                  |
| -------------- | -------------------------------------------------------------------------------------------------------------------------------------------- |
| `GPath.fifo`   | Any finite global path satisfies the `trace_fifo` equations for push/pop labels and pushed/popped values.                                    |
| `initialGRef`  | `initShared` (empty cells, zero hints, C layout parameters) refines `initial UInt64`; workers start idle and enter through `GInvoke`.        |
| `initial_fifo` | FIFO for every finite schedule from the concrete initial state used by `mpmc_create`, with arbitrary interleavings and repeated invocations. |

The modeled call runs from block 0 to return, and `GInvoke` models the caller's
next call. Section 7 gives the event-count and changed-marker results; the
allocator/initializer wrapper and compiler/atomic lowering are outside this
model.

### 8.3 Failure observations and history

`ObservedStep` / `ObservedSteps` (`Mpmc/Observed.lean`) add legal `FULL`,
`EMPTY`, and `EXHAUSTED` observations as stutters, preserve `Ref`, and project
to abstract `Steps`. `History` / `TimedOp` package a trace in linearization
order (§4).

`Mpmc/ObsHistory.lean` defines `ObsHistory`, `TimedObsOp`, and the `BuildHistory`
scan of the zipped `(Move, StepTag)` schedule into per-worker operation records.
The scan bounds positions by schedule length, selects only push/pop events as
successes, and proves real-time order (`BuildHistory.real_time`).

`Mpmc/KernelLinearize.lean` proves the client-level replay:

- `sync s` sets both hints to their canonical, caught-up values. Each tagged
  successful kernel push/pop induces one canonical push/pop followed by
  `helpW`/`helpR` (`Step.push_sync_help`, `Step.pop_sync_help`).
- Failure guards mention only `W` and `R`, so `ObsGuard.sync` preserves them.
  `Effect.client_step` lifts a tagged kernel effect to the client level.
- `Exec.exists_client_trace` replays any finite tagged execution as a
  `ClientTrace` from the canonical initial to the canonical final state.
  `ClientTrace.steps` produces abstract `Steps` with the inserted helps;
  dropping helps from the raw event trace would be unsound.
- `ClientTrace.toClientScan` and `ClientTrace.toHistory_linearizes` give a
  queue-level `ClientScan` and an `ObsHistory` satisfying
  `ObsHistory.Linearizes`.
- `Exec.exists_obs_history` gives a linearizable history of length at most the
  schedule length that respects real time. Its positions are event positions,
  with every operation on worker `0` and `inv = lin`; `BuildHistory` supplies
  real per-invocation positions (§8.4).

### 8.4 Real-invocation histories

`Mpmc/KernelBuild.lean` reads the computable `Stage` (`pre`, `success`,
`pushFull`, `popEmpty`, `exhausted`, `done`) from local phase and registers.
`Align` relates a `BuildState` to a `GState`.

The decision lemmas return the concrete `GRef`, `Inv`, tagged `Effect`, and post
phase, attaching each selected tag to its exact linearization point:

| Lemmas                                 | Exact decision point                                                                 |
| -------------------------------------- | ------------------------------------------------------------------------------------ |
| `push_horizon_tag` / `pop_horizon_tag` | Hint test: `EXHAUSTED` at `(9,0)` / `(8,0)`, or stutter to the next test.            |
| `push_load_tag` / `pop_load_tag`       | Cell load: `FULL` / `EMPTY` at `(1,2)`, or stutter into the ready path.              |
| `push_cas_tag` / `pop_cas_tag`         | Cell CAS: push / pop at `(3,3)` / `(7,3)` with `rOk = 1`, or stutter with `rOk = 0`. |

| Bridge theorem                                | Result                                                                                                                                                                                                                                                                                           |
| --------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------ |
| `gstep_tag`                                   | Strengthens `gstep_effect` (`Mpmc/KernelEffect.lean`) to give the canonical `StepTag`, `Effect`, and `StepClass`: stutter/help preserves stage, a selected event moves `pre` to the matching outcome stage, and a return carries that stage's canonical status.                                  |
| `buildScan_step`                              | Extends `BuildScan` by one entry, preserving `Align`, and adds exactly the tag's client events.                                                                                                                                                                                                  |
| `GPath.buildScanExec`                         | Builds `Exec`, `BuildScan`, and alignment together over a finite `GPath`, with `st.linOps.map outcomeEvent = previous ++ tags.flatMap clientEvents`.                                                                                                                                             |
| `BuildHistory.linearizes_of_clientEvents`     | A scanned history whose client events replay as a `ClientTrace` satisfies `hist.Linearizes`.                                                                                                                                                                                                     |
| `GPath.buildHistory` / `initial_linearizable` | The `ObsHistory` has `clientEvents` equal to the run's selected client events, `Linearizes` from canonical initial to canonical final state, and `RespectsRealTime`. All starting locals must be in a returned phase; `initial_linearizable` starts from the C library's concrete initial state. |

**Schedule positions and input.** `BuildHistory.lin_lt_length` and
`BuildHistory.positions` imply every `lin` is a real schedule position and
`inv ≤ lin ≤ ret`.

- The positions are the actual `Move.invoke`, event, and return indices, with a
  synthetic end position only for operations open at schedule end.
- `BuildScan.pushEvent` and alignment tie the successful push outcome to the
  invocation value (`hval`) in `BuildHistory`; there is no separate input-value
  conjunct in the headline theorem.

**Exact status and output.** `StepClass.ret_status` and
`buildScan_step_ret_status` prove the canonical mapping: `0` success, `1`
`pushFull`, `2` `popEmpty`, `3` exhausted.

- The history's `OpOutcome.acceptsStatus` distinguishes only success (`0`) from
  failure (nonzero); the exact numeral is proved at the step and return-record
  levels.
- Post-success push stages (`hintPath1..3`) carry `out0 = rHint`; post-success
  pop stages (`out1..4`) carry `out0 = rPayload` and `out1 = rHint`.
- `push_ret_outputs` and `pop_ret_outputs` prove the return-phase equations.
  `RetOutputs` is part of the return disjunct of `StepClass`, projected by
  `StepClass.ret_outputs`.
- `buildScan_step` records a `RetObs` (position, worker, status, outcome, and
  actual return `Local` in `RetObs.loc`) with `RetObs.Fits`.
- `GPath.buildScanExec` threads the records through the path with `RetObs.OK`,
  including `r.status = (stageOfOutcome r.outcome).status`; `RetObs.sound`
  gives the result equations.
- `GPath.buildHistory` / `initial_linearizable` export, for each record,
  `r.pos < ms.length`, the exact tag `(r.thread, .ret r.status)` at `r.pos`, and
  its canonical status. On success, `r.loc.out0` is the publication position
  (push) or popped value (pop), and `r.loc.out1` is the consumed position (pop).
- **Coverage:** every `.ret status` in the schedule, for every status, has a
  recorded return at that position with that status.

**Matching history operation.** `BuildScan.inv` preserves `BuildState.LinMem`
and `BuildState.ThreadOK`, so a linearized phase's record is in `linOps` and
belongs to its worker.

- `closeLin_exists_id` identifies the closed entry, and
  `exists_finalize_of_mem` carries it through `finalize`.
- Exact response-position equality uses `BuildScan.lin_exists_ret` and
  idempotent `closeLin`, which closes only an unclosed matching record and never
  overwrites a closed one.

```lean
∀ r ∈ rets, ∃ op ∈ hist.ops, op.id.thread = r.thread ∧ op.lin = r.lin ∧
  op.outcome = r.outcome ∧ op.ret = r.pos
```

The conjunct matches each record to a history operation. Id freshness makes the
matching injective, but injectivity is not a stated conjunct.

### 8.5 Trace-indexed executions and return-state authenticity

`GPathTrace kind g ms g'` indexes execution by the actual move list `ms`;
`GPathTrace.toGPath` forgets the moves.

- `GPathTrace.StateAt` names the global state at a move index, and
  `GPathTrace.buildScanExec` gives the `Exec` / `BuildScan` / `Align` package
  over that trace.
- `GPathTrace.buildHistory` and `trace_linearizable` are the stronger
  trace-indexed counterparts of `GPath.buildHistory` / `initial_linearizable`.
- They retain the history, status, output, provenance, and coverage conjuncts,
  and add `GPathTrace.TagsFor`, which authenticates each tag as the canonical
  `StepClass` tag of the actual `GStep` / `GInvoke`.
- They also identify every recorded return's `Local` with the one in the global
  state at its return position:

```lean
∀ r ∈ rets, ∃ gk, GPathTrace.StateAt hp r.pos gk ∧ r.loc = gk.locals r.thread
```

With `trace_linearizable`, the schedule is supplied; `initial_linearizable` is
the endpoint-indexed result for callers that only know the endpoints and need an
existential move list.

## 9. Shared-memory channel (`Mpmc/ShmLayout.lean`, `Mpmc/Shm.lean`)

### 9.1 Layout arithmetic

| Constant           | Value   | Meaning                               |
| ------------------ | ------- | ------------------------------------- |
| `headerBytes`      | `4096`  | Channel header/ownership-prefix page. |
| `dataAlign`        | `65536` | Data start alignment.                 |
| `slotAlign`        | `128`   | Slot stride and queue-cell alignment. |
| `guardBytes`       | `2048`  | Data/metadata guard granule.          |
| `queueHeaderBytes` | `384`   | `MPMC_HEADER_BYTES`.                  |
| `descSlotBits`     | `24`    | Descriptor slot-id field.             |
| `maxSlots`         | `2^24`  | Validated slot bound.                 |
| `maxSlotSize`      | `2^30`  | 1 GiB validated payload bound.        |
| `defaultCap`       | `2^36`  | Default 64 GiB mapping cap.           |

`Geometry` is `(slots, slotSize)`; `Valid` requires `2 <= slots <= 2^24`,
`slots` a power of two, and `1 <= slotSize <= 2^30`.

| Quantity     | Formula                           |
| ------------ | --------------------------------- |
| `dataOff`    | `align_up(4096, 65536)`           |
| `dataBytes`  | `slots * align_up(slotSize, 128)` |
| `queueBytes` | `384 + 128 * slots`               |
| `dataqOff`   | `dataOff + dataBytes + 2048`      |
| `freeqOff`   | `dataqOff + queueBytes + 2048`    |
| `totalBytes` | `freeqOff + queueBytes`           |

| Proved property                                         | Lean inventory                                                                                                                                                                                                                                                                                                                                      |
| ------------------------------------------------------- | --------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Rounding                                                | `alignUp_mod`, `le_alignUp`, `alignUp_le_add`                                                                                                                                                                                                                                                                                                       |
| Stride and offsets                                      | `slotStride_mod`, `slotStride_ge_slotSize`, `slotStride_le`, `slotStride_pos`, `dataOff_eq`, `dataOff_mod_64k`, `dataqOff_mod_128`, `freeqOff_mod_128`, `totalBytes_mod_128`                                                                                                                                                                        |
| Region non-overlap                                      | `header_le_data`, `data_end_le_dataq`, `dataq_end_le_freeq`, `freeq_end_eq_total`                                                                                                                                                                                                                                                                   |
| Payload non-overlap, containment, and alignment         | `payloadEnd_le_data_end`, `payloadEnd_le_dataqOff`, `payload_before_queues`, `payload_pairwise_disjoint`, `payload_within_mapping`, `payload_range_within_mapping`, `payloadStart_mod_128`                                                                                                                                                          |
| No signed-64-bit overflow under `Valid`; real cap check | `totalBytes_lt_two_pow_63`; `cap_can_reject_valid` exhibits valid geometry larger than `defaultCap`.                                                                                                                                                                                                                                                |
| Descriptor arithmetic                                   | `decodeSlot_encode`, `decodeLen_encode`, `descriptor_roundtrip`, `descriptor_length_within_slot`, `descriptor_payload_within`: `DescriptorValid` requires `slot < slots` and `len <= slotSize`; round-trip assumes a 24-bit slot and a 40-bit length. Validated geometry plus an in-range decoded slot places the payload range inside the mapping. |
| Bundled contract                                        | `LayoutOK` / `layoutOK`                                                                                                                                                                                                                                                                                                                             |

The C core must compute the same formulas and reject the same configurations.
Equality is a test/CBMC obligation, not a Lean result.

### 9.2 Abstract slot-ownership and FIFO model

`Mpmc/Shm.lean` fixes `slots` for one channel:

```lean
inductive SlotState (Owner : Type)
  | free | writing (owner : Owner) | published | reading (owner : Owner) | leaked
```

`State` carries `status : Fin slots -> SlotState`,
`payload : Fin slots -> Option Payload`, the queues `freeq` and `dataq`, the
`reservations` and `messages` tables, and per-queue push counters `dataPushed` /
`freePushed`.

- `dataq` holds `Descriptor = (slot, len)` in publication order.
- `Ticket` / `liveTickets` derive from the tables; there is no separate ticket
  store.

`Inv` requires:

- `freeq`, `reservations`, `dataq`, and `messages` contain exactly the Free,
  Writing, Published, and Reading ids, respectively; `dataq` is FIFO and its
  descriptors and those of `messages` satisfy `len <= slotSize`.
- `payload` is `none` for Free/Leaked, `some` for every live state.
- `dataPushed <= dataLimit` and `freePushed <= freeLimit`.

| Transition          | Modeled effect                                                                                                                                                                    |
| ------------------- | --------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `reserve`, `cancel` | Reserve a free id; cancel recycles or leaks.                                                                                                                                      |
| `publish`           | Append, recycle/leak on too-large or exhaustion, or defensive FULL.                                                                                                               |
| `receive`           | Pop the head, or defensive corrupt-descriptor leak.                                                                                                                               |
| `release`           | Recycle/leak, or defensive corrupt release.                                                                                                                                       |
| `requeue`           | Append the same descriptor to the data-queue tail, preserving payload/length; consume the message token; horizon/corrupt/full paths leak the slot.                                |
| `crash`             | `leakOwned` marks exactly the crashed owner's Writing/Reading slots Leaked and filters that owner's reservation/message tickets. Published messages and Free slots are untouched. |

Transitions model the successful-CAS effect. The invariant and disposition
theorems are:

- `initial_inv'`, `Step.inv`, `Steps.inv`: initial invariant and preservation on
  each transition and finite run.
- `counts_partition`: the F/R/D/M/L partition is
  `freeq.length + reservations.length + dataq.length + messages.length + leakedSlots.length = slots`.
- `Inv.ids_duplicate_free`, `Inv.liveTickets_nodup`: id lists are individually
  duplicate-free and pairwise disjoint; live tickets have no duplicates.
- `dataq_descriptor_valid` / `msg_descriptor_valid`: every live descriptor
  length is `<= slotSize`.
- `publish_full_impossible`, `recycle_full_impossible_reservation`,
  `recycle_full_impossible_message`: a valid reservation/message leaves queue
  room. FULL is unreachable for a valid token, and `Step.inv` excludes the FULL
  and corrupt `Step` constructors.
- `cancel_disposition` / `release_disposition`: one slot becomes Free or Leaked
  and exactly one live ticket is dropped. `cancel_recycled_of_room` /
  `release_recycled_of_room` and `cancel_leaked_of_exhausted` /
  `release_leaked_of_exhausted` split by the free-queue horizon.
- `Step.published_payload_stable`: a Published payload is never written by a
  transition; `crash_published_payload` is the crash case.
- `crash_status_eq_or_leaked`, `crash_preserves_free`, `crash_preserves_published`,
  `crash_leaked_origin`, `crash_tickets_removed`: a crash marks only the owner's
  live tokens Leaked and removes exactly those tickets.

#### Ticket linearity and data-queue discipline

- `reserve_ticket_created` and `receive_ticket_created` create exactly one
  reservation and message ticket, respectively.
- `publish_ticket_consumed`, `cancel_ticket_consumed`,
  `cancel_leaked_ticket_consumed`, `release_ticket_consumed`,
  `release_leaked_ticket_consumed` each consume one ticket.
- `publishOk_appends` appends at the data-queue tail, `receive_pops_head` pops
  the head (including the defensive corrupt case), and `publish_nonok_status`
  shows that a non-enqueuing publish recycles or leaks.
- `requeueOk_appends`, `requeueOk_consumes_message`, `requeue_payload_stable`,
  `requeue_freeq_unchanged`, and `requeue_reservations_unchanged` state the
  successful requeue effect; `requeue_nonok_status` and
  `requeue_full_impossible` cover the horizon/defensive paths.
- FIFO is by publication event, so a `(slot, len)` pair may recur across
  separate publications of one slot.

#### Free-queue refinement gaps

The model abstracts the seeded free queue as a set/list: `cancel` / `release`
prepend a recycled id, while C appends it, so `reserve` may select a different
free id.

- The model starts `freePushed` at zero, while the initializer spends `slots`
  kernel pushes.
- Concrete free selection and horizons are outside the proof; the gap does not
  change the abstract data-FIFO or partition claims.

#### Channel scope

This SC model takes one successful abstract transition at a time and assumes
queue push/pop effects and per-queue horizons.

- It does not model the kernel's `FULL`/`EMPTY`/`EXHAUSTED` codes or compose the
  two concrete kernel instances; it does not prove that the generated C
  implements the assumed effects.
- It includes the abstract requeue append but not the C `mpmc_shm_requeue`
  implementation, `remove_if_generation`, the atomic-backend query, or crash
  recovery.
- It excludes weak memory, the C and OS implementations, 16-byte lowering,
  lifecycle, and progress; dead peers, leaked capacity, and queue exhaustion are
  modeled as states, not progress guarantees.

## Trusted computing base

### Lean, C generation, and in-process bindings

- **Lean kernel and standard axioms.** No `sorryAx`; `#print axioms` reports
  `propext`, `Quot.sound`, and `Classical.choice`, Lean's standard axioms rather
  than queue assumptions. The kernel-to-event instantiation is mechanized
  through `KernelSim`, `KernelTrace`, and `KernelBuild` (§8).
- **C printer (`Mpmc/Codegen.lean`).** The printer is unverified.
  - The generated C is checked in, `lake exe mpmc-codegen` regenerates it, and
    CI rejects drift with `git status --porcelain`; CI also rejects drift in the
    checked-in traces.
  - The rendered-text digest is FNV-1a over the exact formatted body shipped in
    `kernel.inc`; the two entry points carry reviewed line-local
    `NOLINTNEXTLINE` annotations (the entry-point signature annotation and the
    packed-parameter annotation), and those annotations are outside the digested
    algorithm text.
  - That rendered-text digest is an integrity check only: it is not an input to
    the live-channel ABI fingerprint. The channel fingerprint uses the
    separately reviewed kernel compatibility digest, which changes only with a
    reviewed kernel-semantic/ABI change.
  - The code-generation changes that renamed the generated identifiers, split
    register declarations, and replaced the generated branch `else` with an
    explicit fall-through changed the rendered-text digest but not the reviewed
    compatibility digest, so the shm ABI hash stayed fixed while the fixed
    cell/slot/queue layout, slot order, and memory orders remain pinned by
    `static_assert`s and `test_layout.c`.
- **C compiler and in-process atomics.** `mpmc_cell` is 16 bytes and 16-byte
  aligned (`static_assert`s); 16-byte atomicity and lock-freedom are trusted
  from the platform and checked at creation. `mpmc_create` checks CPUID CX16 on
  x86-64 and refuses to run unless the platform lock-free check passes; Clang
  uses `__atomic_is_lock_free` on an aligned probe.
- **x86-64 lowering.** The in-process path needs `cmpxchg16b`; the Bazel build
  selects `-mcx16` and links `libatomic` if that is the only working lowering.
  GCC x86-64 with `-mcx16` is accepted after CPUID because the GNU libatomic
  used in CI dispatches 16-byte operations to CX16 even when its predicate
  returns false. Linux CI exercises GCC and Clang; runtime lowering is trusted.
- **arm64 lowering.** The in-process `__atomic` builtins use a single 16-byte
  `casp` (`caspl`/`caspa`) for cell CAS on LSE, or an `ldxp`/`stxp` loop or
  libatomic on baseline arm64. The Rust arm64 build requires Clang, whose
  baseline lowering is inline or outlined LDXP/STXP; LSE is used only by
  explicit user request. The shared-memory backend does not change the
  in-process lowering.
- **In-process LSE gate.** `HWCAP_ATOMICS` or the macOS armv8.1-atomics sysctl
  is checked before `mpmc_create` enters LSE code; `__atomic_is_lock_free` alone
  can constant-fold to true for the compiled target. The test-only
  `MPMC_TEST_LSE_UNAVAILABLE` seam can only force refusal and is covered by the
  `lse_gate` Bazel test.
- **Memory model.** The Lean proof is SC; the in-process C11/C++ implementation
  uses seq_cst cell atomics and acquire/release hints (see
  [algorithm](algorithm.md)). Refinement from those operations to the model is
  not mechanized; the cell-safety lemmas establish that stale hints cannot break
  the cell protocol.
- **C and Rust wrappers.** `bindings/c/src/mpmc.c`,
  `bindings/c/include/mpmc/detail/impl.h`, `bindings/rust/src/lib.rs`, and
  `bindings/rust/build.rs` cover allocation, header, initialization, validation
  and Rust ownership/FFI.
  - Magic checks, `aligned_alloc`, header offsets, slot stride, and
    initialization are tested; `static_assert`s pin offsets and
    `bindings/c/tests/test_layout.c` checks the 128-byte stride at runtime.
  - Outside the source-level checks below, wrapper code is tested by `tests/`
    and `tests/rust_api.rs`; Rust ownership, lifetimes and `Send`/`Sync` are
    hand-written FFI reasoning outside Lean.

### Shared-memory C core, lifecycle, and atomics

- **C core and layout (`bindings/c/src/`, shm headers).** Lean and C layout
  arithmetic are separate implementations.
  - The C channel operations, `compute_layout` / `validate_header`, seeding,
    ownership prefix, queue headers, lifecycle, and two in-place kernel
    instances are tested; the instances are generated from the checked kernel.
  - CBMC checks the production `mpmc_shm_compute_layout` for alignment,
    containment, non-overlap, and size over the full 64-bit input domain
    (`verification/cbmc/shm_layout.c`); it does not prove the two-instance
    composition or equality with Lean.
- **OS and lifecycle.** POSIX shm naming, `mmap`/`ftruncate`/`fallocate`, page
  and `SIGBUS` behavior, the anchor and `.live` nonce protocol, the
  object-bound pre-prefix recovery witness, namespace/`.live` locks,
  `flock`/`fstat` revalidation, last-close cleanup, reclaim, fork/exec epochs,
  and crash recovery are trusted or tested, not proved.
  - Removal validates owner/mode/extent, nonces, and the exact prefix;
    holder-free reclaim authenticates the frozen prefix and nonces.
  - Last close revalidates the opened `.live` fd and reopens the shm object to
    compare prefix, generation, and nonces; where shm device/inode identity is
    available it also checks them.
  - On macOS the shm descriptor's device/inode are zero, so that cross-check is
    a no-op; the `.live`, prefix, generation, and nonce checks remain.
  - A replacement made between validation and `shm_unlink` cannot be rejected;
    that window is not covered by a guarantee.
- **Filesystem and fork checks.** The anchor check uses `statfs`: macOS requires
  `MNT_LOCAL`; Linux accepts known local superblocks, rejects known
  network/cluster/FUSE superblocks, and otherwise requires `ST_LOCAL` when
  exposed by libc (unknown filesystems fail closed). This is not a general
  bind-mount detector.
  - Only the single-threaded `pthread_atfork` child handler writes the plain
    `volatile` process-global fork epoch; each process reads only its own copy,
    without outlined `__atomic_*`/`__aarch64_*` helpers.

The trusted backend in `bindings/c/include/mpmc/detail/atomics.h` is selected
only by `bindings/c/src/mpmc_shm.c` with `MPMC_SHM_ATOMICS=1`. Its IPC
sequences, compiler operands, `memory` clobbers, cross-process coherence, and
weak-memory behavior are not mechanized. The four hooks use fixed sequences,
never runtime libatomic dispatch:

| Backend                             | Whole-cell CAS and 16-byte load                                                                                                      | 64-bit hint CAS                     |
| ----------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------ | ----------------------------------- |
| x86-64                              | `lock cmpxchg16b` for strong CAS and a compare-against-zero RMW load that leaves a non-zero cell unchanged.                          | `lock cmpxchgq`                     |
| arm64 LSE (`__ARM_FEATURE_ATOMICS`) | `caspal` (acquire-release pair CAS) plus `dmb ish` for seq_cst, for both CAS and the RMW load.                                       | `casal` plus `dmb ish` for seq_cst. |
| Baseline arm64                      | `ldaxp`/`stlxp` CAS; the validated load retries on reservation loss and stores the observed pair back unchanged before accepting it. | `ldaxr`/`stlxr`                     |

- **Build and runtime gates.** GCC aarch64, unsupported architectures, and
  backends requiring outlined helpers are compile errors. Create/attach gate
  CX16 (CPUID) or LSE (`sysctl`/`getauxval`) before use.
  `tools/check_shm_atomics.sh` compiles the translation unit and checks for the
  expected instructions and no undefined
  `__atomic_*`/`__sync_*`/libatomic helper.
- **ABI gates.** The header's full 64-bit `kernel_abi64` is FNV-1a over the
  reviewed kernel compatibility digest, queue, descriptor, and layout constants,
  prefix version, and header field offsets; the rendered-text digest is not an
  ABI input. The 32-bit `kernel_abi` is a versioned coarse gate.
  - Live attach and compatible removal compare the full value; holder-free
    reclaim authenticates the frozen ownership prefix.
  - `atomic_abi` is the backend compatibility bitset. Canonical inputs and
    truncation are documented in `bindings/c/include/mpmc/shm.h` and
    `bindings/c/src/mpmc_shm.c`.
- **Whole-cell observation.** `loadCell` is one full-width RMW observation. The
  marker-only pre-check is unimplemented and its split-read lemma unproved and
  unused; non-LSE progress is experimental.

### C# binding

For `bindings/csharp/Mpmc.Lean`, P/Invoke marshalling, native-library
resolution, the packed session state machine, and callback exception cleanup
are tested and audited, not proved (see [C# design](csharp-design.md)).

- Sessions have no finalizers.
- Every native access uses the CLR's documented
  `SafeHandle.DangerousAddRef`/`DangerousRelease` contract, and each session
  strongly references its channel, so finalizer ordering is not a safety
  premise.

The public surface never requires `unsafe`. The binding trusts the CLR
implementation of the handle contract, the compiler's `scoped`-span guarantee
for callers avoiding `unsafe`/`Unsafe`/`MemoryMarshal`, and the same-UID
protocol contract.

Disposing a channel while a session holds a token may abandon it; the next
session operation fails with `ObjectDisposedException` before native access.

The LSE package's fail-closed runtime gate belongs to the shared native TCB; the
CI seam tests refusal only.

## Source-level checks

Lean proves properties of the executable model in `Mpmc/`.
[Verification operations](../operations/verify.md) gives the separate CBMC
6.11.0 checks on production C and their bounds:

| Check                                                             | Scope                                                                                                                                                            |
| ----------------------------------------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| CBMC: `mpmc_queue_bytes` and `mpmc_shm_compute_layout`            | Checks the arithmetic over the full 64-bit input domain, subject to CBMC's C semantics and solver.                                                               |
| CBMC: production public-name validator `mpmc_shm_validate_name`   | Checks the full public-name length domain.                                                                                                                       |
| CBMC: `mpmc_init_in_place` and one generated-kernel FIFO schedule | Checks capacity 2 within explicit unwind bounds. `MPMC_CBMC` models the platform probe and atomic hooks as SC contracts; it does not verify the shipped atomics. |
| Weak-memory verifier                                              | No result for the printed kernel's 16-byte CAS: GenMC 0.20 incorrectly models the pair operation as mixed-size accesses.                                         |

The source-level checks trust CBMC's C semantics and solver. POSIX lifecycle,
compiler/assembler, CPU memory model, and CLR are outside that boundary.

## Reproduce

```sh
lake build
grep_status=0
grep -rnE '\b(sorry|admit)\b' Mpmc Mpmc.lean || grep_status=$?
test "$grep_status" -eq 1  # 1 means no match; a grep error must fail
lake env lean scripts/CheckAxioms.lean
lake exe mpmc-codegen
lake exe mpmc-kernel-trace
python3 tools/check_ci_guards.py generated
bazel test -c opt //bindings/c/... //bindings/cpp/... //bindings/rust/...
# Lifecycle soak (default is 8 rounds; 10000 is the long run).
bazel test -c opt --test_env=MPMC_SHM_STRESS_ITERS=10000 //bindings/c/tests:shm_lifecycle_stress
tools/check_shm_atomics.sh cc .
tools/verify_cbmc.sh
```

The [test operations](../operations/test.md#sanitizers) page lists the sanitizer
commands. The concurrency stress test (`bindings/c/tests/test_stress.c`) detects
missing and duplicate values; TSan reports no data races on the tested
topologies.

## See also

- [Verification boundary](../concepts/verification-boundary.md)
- [Algorithm](algorithm.md)
- [Shared-memory design](shared-memory-design.md)
- [Verification operations](../operations/verify.md)
