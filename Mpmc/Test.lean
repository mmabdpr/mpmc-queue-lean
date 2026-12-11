/-
  Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
  SPDX-License-Identifier: CPAL-1.0
  The contents of this file are subject to the Common Public Attribution
  License Version 1.0 (the "License"); you may not use this file except in
  compliance with the License. You may obtain a copy of the License at
  https://opensource.org/license/cpal-1-0.
  The Original Code is mpmc-lean. The Initial Developer is Mohammad Mahdi
  Abdollahpour. See LICENSE and NOTICE.
-/
/-
  Runtime checks for the executable Lean surface.

  Run with `lake exe mpmc-lean-tests`.  The checks cover the reference queue
  model (`Abstract`, `View`, `Protocol`), the shared-memory layout arithmetic,
  the kernel interpreter, the differential trace model, and the C renderer.
  A failed check makes the process exit nonzero, so the Lean CI job fails.

  The checks below call only executable definitions.  The theorem proofs in
  the imported library are checked by the elaborator and kernel, not executed
  by this target.
-/

import Mpmc
import Mpmc.Codegen
import Mpmc.KernelTest

namespace Mpmc.Test

open Mpmc
open Mpmc.Kernel
open Mpmc.KernelTest

/-! ## Harness -/

/-- Counting assertion harness.  Every check increments exactly one counter, so
the exit status is derived from the checks rather than from printed output. -/
structure Harness where
  passed : IO.Ref Nat
  failed : IO.Ref Nat

namespace Harness

def create : IO Harness := do
  pure { passed := ← IO.mkRef 0, failed := ← IO.mkRef 0 }

def ok (h : Harness) : IO Unit :=
  h.passed.modify (· + 1)

def bad (h : Harness) (name detail : String) : IO Unit := do
  h.failed.modify (· + 1)
  IO.eprintln s!"FAIL: {name}: {detail}"

def check (h : Harness) (name : String) (condition : Bool) : IO Unit :=
  if condition then h.ok else h.bad name "condition is false"

def eq [BEq α] [Repr α] (h : Harness) (name : String) (actual expected : α) : IO Unit :=
  if actual == expected then h.ok else h.bad name s!"got {repr actual}, expected {repr expected}"

def finish (h : Harness) : IO UInt32 := do
  let passed ← h.passed.get
  let failed ← h.failed.get
  if failed == 0 then
    IO.println s!"lean-tests: {passed} checks passed"
    pure 0
  else
    IO.eprintln s!"lean-tests: {failed} checks failed, {passed} passed"
    pure 1

end Harness

/-- Whether `needle` occurs in `text`.  `splitOn` is the same substring probe
the generator tests use, and it is exact for non-empty needles. -/
def hasSubstring (text needle : String) : Bool :=
  (text.splitOn needle).length > 1

/-! ## Reference queue model -/

def abstractTests (h : Harness) : IO Unit := do
  let s := initial (V := UInt64)
  h.eq "initial W" s.W 0
  h.eq "initial R" s.R 0
  h.eq "initial w" s.w 0
  h.eq "initial r" s.r 0
  h.eq "initial val" (s.val 0) none
  let results : List (Result UInt64) := [.pushed 0, .popped 1 42, .helped, .pushed 2, .popped 3 7]
  h.eq "pushLabels" (pushLabels results) [0, 2]
  h.eq "popLabels" (popLabels results) [1, 3]
  h.eq "popValues" (popValues results) [42, 7]
  h.eq "pushLabels empty" (pushLabels (V := UInt64) []) []
  h.eq "popValues empty" (popValues (V := UInt64) []) []

def viewTests (h : Harness) : IO Unit := do
  h.eq "slotQ 0 0 4" (slotQ 0 0 4) 0
  h.eq "slotQ 1 0 4" (slotQ 1 0 4) 1
  h.eq "slotQ 4 0 4" (slotQ 4 0 4) 1
  h.eq "slotPos 0 0 4" (slotPos 0 0 4) 0
  h.eq "slotPos 0 3 4" (slotPos 0 3 4) 3
  h.eq "slotPos 1 0 4" (slotPos 1 0 4) 4
  h.eq "slotPos 1 1 4" (slotPos 1 1 4) 1
  h.eq "slotPos 1 3 4" (slotPos 1 3 4) 3
  h.eq "slotPos 5 0 1" (slotPos 5 0 1) 5
  h.eq "slotPos 4 0 4" (slotPos 4 0 4) 4

def protocolTests (h : Harness) : IO Unit := do
  let empty := emptyCell (0 : UInt64) 3
  h.eq "emptyCell marker" empty.marker 6
  h.eq "emptyCell payload" empty.payload 0
  let full := fullCell 3 (42 : UInt64)
  h.eq "fullCell marker" full.marker 7
  h.eq "fullCell payload" full.payload 42
  h.eq "cellPos empty" (cellPos empty) 3
  h.eq "cellPos full" (cellPos full) 3
  h.eq "cellReady empty" (cellReady empty) false
  h.eq "cellReady full" (cellReady full) true
  let s : AbsState UInt64 :=
    { W := 1, R := 0, w := 1, r := 0, val := fun i => if i = 0 then some 42 else none }
  let c0 := viewCell (0 : UInt64) 2 s 0
  h.eq "viewCell ready marker" c0.marker 1
  h.eq "viewCell ready payload" c0.payload 42
  let c1 := viewCell (0 : UInt64) 2 s 1
  h.eq "viewCell empty marker" c1.marker 2
  h.eq "viewCell empty payload" c1.payload 0
  let m : Mem UInt64 := { w := 0, r := 0, cells := fun _ => emptyCell 0 0 }
  let m' := Mem.setCell m 2 (fullCell 5 9)
  h.eq "setCell target" (m'.cells 2).marker 11
  h.eq "setCell other" (m'.cells 1).marker 0
  let pushed := pushState s 7
  h.eq "pushState W" pushed.W 2
  h.eq "pushState value" (pushed.val 1) (some 7)
  h.eq "pushState old value" (pushed.val 0) (some 42)
  let popped := popState s
  h.eq "popState R" popped.R 1
  h.eq "popState W" popped.W 1

/-! ## Shared-memory layout -/

def geometry : ShmLayout.Geometry :=
  { slots := 4, slotSize := 100 }

def layoutTests (h : Harness) : IO Unit := do
  h.eq "alignUp 0" (ShmLayout.alignUp 0 128) 0
  h.eq "alignUp 1" (ShmLayout.alignUp 1 128) 128
  h.eq "alignUp exact" (ShmLayout.alignUp 128 128) 128
  h.eq "alignUp round" (ShmLayout.alignUp 129 128) 256
  h.eq "alignUp 1000" (ShmLayout.alignUp 1000 64) 1024
  h.eq "headerBytes" ShmLayout.headerBytes 4096
  h.eq "dataAlign" ShmLayout.dataAlign 65536
  h.eq "slotAlign" ShmLayout.slotAlign 128
  h.eq "guardBytes" ShmLayout.guardBytes 2048
  h.eq "queueHeaderBytes" ShmLayout.queueHeaderBytes 384
  h.eq "descSlotBits" ShmLayout.descSlotBits 24
  h.eq "descSlotMask" ShmLayout.descSlotMask 16777215
  h.eq "maxSlotSize" ShmLayout.maxSlotSize 1073741824
  h.eq "maxSlots" ShmLayout.maxSlots 16777216
  h.eq "defaultCap" ShmLayout.defaultCap 68719476736
  h.eq "dataOff" ShmLayout.dataOff 65536
  h.eq "slotStride" (ShmLayout.slotStride geometry) 128
  h.eq "slotStride round" (ShmLayout.slotStride { slots := 4, slotSize := 129 }) 256
  h.eq "dataBytes" (ShmLayout.dataBytes geometry) 512
  h.eq "queueBytes" (ShmLayout.queueBytes geometry.slots) 896
  h.eq "dataqOff" (ShmLayout.dataqOff geometry) 68096
  h.eq "freeqOff" (ShmLayout.freeqOff geometry) 71040
  h.eq "totalBytes" (ShmLayout.totalBytes geometry) 71936
  h.eq "payloadStart" (ShmLayout.payloadStart geometry 1) 65664
  h.eq "payloadEnd" (ShmLayout.payloadEnd geometry 1) 65764
  let d := ShmLayout.encodeDescriptor 5 3
  h.eq "encodeDescriptor" d 83886083
  h.eq "decodeSlot" (ShmLayout.decodeSlot d) 3
  h.eq "decodeLen" (ShmLayout.decodeLen d) 5
  h.eq "decodeSlot mask" (ShmLayout.decodeSlot ShmLayout.descSlotMask) ShmLayout.descSlotMask
  h.eq "decodeLen zero" (ShmLayout.decodeLen 0) 0
  h.eq "encode roundtrip" (ShmLayout.decodeSlot (ShmLayout.encodeDescriptor 0 16777215)) 16777215

/-! ## Kernel interpreter -/

def sampleParams (capacity mask limit value : Nat) : Params :=
  { capacity := UInt64.ofNat capacity, mask := UInt64.ofNat mask, limit := UInt64.ofNat limit,
    value := UInt64.ofNat value }

def sampleState : MState :=
  { params := sampleParams 4 3 100 9
    regs := fun i =>
      match i with
      | 0 => 7
      | 1 => 3
      | _ => 0
    cells := fun j =>
      if j = 1 then { marker := 5, payload := 11 } else { marker := 0, payload := 0 }
    hintW := 9
    hintR := 2
    out0 := 0
    out1 := 0 }

def gotoProgram : Program :=
  { name := "test_goto"
    params := []
    regCount := 1
    outCount := 0
    entry := 0
    blocks := [{ ops := [], term := .goto 1 }, { ops := [], term := .ret (.lit 7) }] }

def trapProgram : Program :=
  { name := "test_trap"
    params := []
    regCount := 0
    outCount := 0
    entry := 0
    blocks := [{ ops := [], term := .trap }] }

def branchProgram (condition : Expr) : Program :=
  { name := "test_branch"
    params := []
    regCount := 0
    outCount := 0
    entry := 0
    blocks :=
      [{ ops := [], term := .branch condition 1 2 }, { ops := [], term := .ret (.lit 10) },
        { ops := [], term := .ret (.lit 20) }] }

def evalTests (h : Harness) : IO Unit := do
  let st := sampleState
  h.eq "eval var" (eval (.var 0) st) 7
  h.eq "eval var default" (eval (.var 9) st) 0
  h.eq "eval param capacity" (eval (.param .capacity) st) 4
  h.eq "eval param mask" (eval (.param .mask) st) 3
  h.eq "eval param limit" (eval (.param .limit) st) 100
  h.eq "eval param value" (eval (.param .value) st) 9
  h.eq "eval lit" (eval (.lit 42) st) 42
  h.eq "eval add" (eval (.add (.lit 2) (.lit 3)) st) 5
  h.eq "eval sub" (eval (.sub (.lit 5) (.lit 3)) st) 2
  h.eq "eval sub wrap" (eval (.sub (.lit 0) (.lit 1)) st) (UInt64.ofNat (2 ^ 64 - 1))
  h.eq "eval mul" (eval (.mul (.lit 6) (.lit 7)) st) 42
  h.eq "eval band" (eval (.band (.lit 6) (.lit 3)) st) 2
  h.eq "eval bor" (eval (.bor (.lit 4) (.lit 3)) st) 7
  h.eq "eval shl" (eval (.shl (.lit 1) (.lit 4)) st) 16
  h.eq "eval shr" (eval (.shr (.lit 16) (.lit 2)) st) 4
  h.eq "eval eq true" (eval (.eq (.lit 3) (.lit 3)) st) 1
  h.eq "eval eq false" (eval (.eq (.lit 3) (.lit 4)) st) 0
  h.eq "eval ne true" (eval (.ne (.lit 3) (.lit 4)) st) 1
  h.eq "eval ne false" (eval (.ne (.lit 3) (.lit 3)) st) 0
  h.eq "eval ult true" (eval (.ult (.lit 3) (.lit 4)) st) 1
  h.eq "eval ult false" (eval (.ult (.lit 4) (.lit 3)) st) 0
  h.eq "eval ule true" (eval (.ule (.lit 4) (.lit 4)) st) 1
  h.eq "eval ule false" (eval (.ule (.lit 5) (.lit 4)) st) 0

def execTests (h : Harness) : IO Unit := do
  let st := sampleState
  h.eq "execOp set" ((execOp (.set 1 (.lit 42)) st).regs 1) 42
  h.eq "execOp set preserves other" ((execOp (.set 1 (.lit 42)) st).regs 0) 7
  let loaded := execOp (.loadCell 2 3 (.lit 1) .seqCst) st
  h.eq "execOp loadCell marker" (loaded.regs 2) 5
  h.eq "execOp loadCell payload" (loaded.regs 3) 11
  let casOk := execOp (.casCell 4 (.lit 1) (.lit 5) (.lit 11) (.lit 8) (.lit 12) .seqCst .seqCst) st
  h.eq "execOp casCell success flag" (casOk.regs 4) 1
  h.eq "execOp casCell success marker" (casOk.cells 1).marker 8
  h.eq "execOp casCell success payload" (casOk.cells 1).payload 12
  let casFail :=
    execOp (.casCell 4 (.lit 1) (.lit 5) (.lit 0) (.lit 8) (.lit 12) .seqCst .seqCst) st
  h.eq "execOp casCell failure flag" (casFail.regs 4) 0
  h.eq "execOp casCell failure marker" (casFail.cells 1).marker 5
  h.eq "execOp loadHint write" ((execOp (.loadHint 1 .write .acquire) st).regs 1) 9
  h.eq "execOp loadHint read" ((execOp (.loadHint 1 .read .acquire) st).regs 1) 2
  let hintOk := execOp (.casHint 5 .write (.lit 9) (.lit 10) .release) st
  h.eq "execOp casHint write success flag" (hintOk.regs 5) 1
  h.eq "execOp casHint write success value" hintOk.hintW 10
  h.eq "execOp casHint write preserves read" hintOk.hintR 2
  let hintFail := execOp (.casHint 5 .write (.lit 0) (.lit 10) .release) st
  h.eq "execOp casHint write failure flag" (hintFail.regs 5) 0
  h.eq "execOp casHint write failure value" hintFail.hintW 9
  let readOk := execOp (.casHint 5 .read (.lit 2) (.lit 3) .release) st
  h.eq "execOp casHint read success flag" (readOk.regs 5) 1
  h.eq "execOp casHint read success value" readOk.hintR 3
  h.eq "execOp casHint read preserves write" readOk.hintW 9
  let store0 := execOp (.storeOut 0 (.lit 17)) st
  h.eq "execOp storeOut 0" store0.out0 17
  h.eq "execOp storeOut 0 preserves out1" store0.out1 0
  let store1 := execOp (.storeOut 1 (.lit 18)) st
  h.eq "execOp storeOut 1" store1.out1 18
  h.eq "execOp storeOut 1 preserves out0" store1.out0 0
  let storeOther := execOp (.storeOut 2 (.lit 19)) st
  h.eq "execOp storeOut other out0" storeOther.out0 0
  h.eq "execOp storeOut other out1" storeOther.out1 0
  h.eq "execOps empty out0" (execOps [] st).out0 st.out0
  h.eq "execOps empty hint" (execOps [] st).hintW st.hintW
  h.eq "execOps sequence" ((execOps [.set 1 (.lit 1), .set 1 (.add (.var 1) (.lit 1))] st).regs 1) 2

def stepTests (h : Harness) : IO Unit := do
  let st := sampleState
  match step gotoProgram 0 st with
  | .running pc _ =>
    h.eq "step goto" pc 1
  | _ =>
    h.bad "step goto" "expected running"
  match step gotoProgram 1 st with
  | .returned value _ =>
    h.eq "step ret" value 7
  | _ =>
    h.bad "step ret" "expected returned"
  match step (branchProgram (.eq (.lit 1) (.lit 1))) 0 st with
  | .running pc _ =>
    h.eq "step branch true" pc 1
  | _ =>
    h.bad "step branch true" "expected running"
  match step (branchProgram (.eq (.lit 1) (.lit 2))) 0 st with
  | .running pc _ =>
    h.eq "step branch false" pc 2
  | _ =>
    h.bad "step branch false" "expected running"
  match step trapProgram 0 st with
  | .trapped _ =>
    h.ok
  | _ =>
    h.bad "step trap" "expected trapped"
  match step gotoProgram 99 st with
  | .trapped _ =>
    h.ok
  | _ =>
    h.bad "step out of range" "expected trapped"
  match run 0 gotoProgram 0 st with
  | .running pc _ =>
    h.eq "run zero fuel" pc 0
  | _ =>
    h.bad "run zero fuel" "expected running"
  match run 2 gotoProgram 0 st with
  | .returned value _ =>
    h.eq "run returned" value 7
  | _ =>
    h.bad "run returned" "expected returned"
  match run 8 trapProgram 0 st with
  | .trapped _ =>
    h.ok
  | _ =>
    h.bad "run trapped" "expected trapped"
  let init :=
    initState gotoProgram (sampleParams 4 3 100 6) (fun _ => { marker := 0, payload := 0 }) 1 2
  h.eq "initState hintW" init.hintW 1
  h.eq "initState hintR" init.hintR 2
  h.eq "initState out0" init.out0 0
  h.eq "initState out1" init.out1 0
  h.eq "initState regs" (init.regs 4) 0
  h.eq "initState cell" (init.cells 3).marker 0

def registerTests (h : Harness) : IO Unit := do
  h.eq "rHint" rHint 0
  h.eq "rPos" rPos 1
  h.eq "rMarker" rMarker 2
  h.eq "rPayload" rPayload 3
  h.eq "rTmp0" rTmp0 4
  h.eq "rTmp1" rTmp1 5
  h.eq "rOk" rOk 6
  h.eq "rTmp2" rTmp2 7
  h.eq "rSlot" rSlot 8
  h.eq "half" half (UInt64.ofNat (2 ^ 63))

def programShapeTests (h : Harness) : IO Unit := do
  h.eq "push name" pushProgram.name "mpmc_kernel_push"
  h.eq "push params" pushProgram.params.length 4
  h.eq "push regCount" pushProgram.regCount 9
  h.eq "push outCount" pushProgram.outCount 1
  h.eq "push blocks" pushProgram.blocks.length 11
  h.eq "push entry" pushProgram.entry 0
  h.eq "pop name" popProgram.name "mpmc_kernel_pop"
  h.eq "pop params" popProgram.params.length 3
  h.eq "pop regCount" popProgram.regCount 9
  h.eq "pop outCount" popProgram.outCount 2
  h.eq "pop blocks" popProgram.blocks.length 10
  h.eq "pop entry" popProgram.entry 0

def pushOnce (st : MState) (value : Nat) : ExecResult :=
  run 1000 pushProgram pushProgram.entry
    { st with params := { st.params with value := UInt64.ofNat value } }

def popOnce (st : MState) : ExecResult :=
  run 1000 popProgram popProgram.entry st

def expectReturned (h : Harness) (name : String) (result : ExecResult) (status : Nat) :
    IO (Option MState) :=
  match result with
  | .returned value st => do
    h.eq s!"{name} status" value.toNat status
    pure (some st)
  | .running _ _ => do
    h.bad name "did not return"
    pure none
  | .trapped _ => do
    h.bad name "trapped"
    pure none

def kernelRunTests (h : Harness) : IO Unit := do
  let st0 := initialKState 4 100
  match (← expectReturned h "push 0" (pushOnce st0 7) 0) with
  | none =>
    pure ()
  | some st1 =>
    h.eq "push 0 output" st1.out0 0
    h.eq "push 0 hint" st1.hintW 1
    h.eq "push 0 cell marker" (st1.cells 0).marker 1
    h.eq "push 0 cell payload" (st1.cells 0).payload 7
    match (← expectReturned h "push 1" (pushOnce st1 9) 0) with
    | none =>
      pure ()
    | some st2 =>
      h.eq "push 1 output" st2.out0 1
      h.eq "push 1 hint" st2.hintW 2
      h.eq "push 1 cell marker" (st2.cells 1).marker 3
      match (← expectReturned h "pop 0" (popOnce st2) 0) with
      | none =>
        pure ()
      | some st3 =>
        h.eq "pop 0 value" st3.out0 7
        h.eq "pop 0 sequence" st3.out1 0
        h.eq "pop 0 hint" st3.hintR 1
        match (← expectReturned h "pop 1" (popOnce st3) 0) with
        | none =>
          pure ()
        | some st4 =>
          h.eq "pop 1 value" st4.out0 9
          h.eq "pop 1 sequence" st4.out1 1
          match (← expectReturned h "pop empty" (popOnce st4) 2) with
          | none =>
            pure ()
          | some _ =>
            pure ()
  -- Full queue: capacity 2, third push sees the slot occupied by position 0.
  let full0 := initialKState 2 100
  match (← expectReturned h "full push 0" (pushOnce full0 1) 0) with
  | none =>
    pure ()
  | some full1 =>
    match (← expectReturned h "full push 1" (pushOnce full1 2) 0) with
    | none =>
      pure ()
    | some full2 =>
      match (← expectReturned h "full push 2" (pushOnce full2 3) 1) with
      | none =>
        pure ()
      | some _ =>
        pure ()
  -- Horizon: capacity 2, limit 2, third push is exhausted.
  let limit0 := initialKState 2 2
  match (← expectReturned h "limit push 0" (pushOnce limit0 1) 0) with
  | none =>
    pure ()
  | some limit1 =>
    match (← expectReturned h "limit push 1" (pushOnce limit1 2) 0) with
    | none =>
      pure ()
    | some limit2 =>
      match (← expectReturned h "limit push 2" (pushOnce limit2 3) 3) with
      | none =>
        pure ()
      | some _ =>
        pure ()
  -- Empty pop on a fresh state.
  let empty0 := initialKState 2 100
  match (← expectReturned h "empty pop" (popOnce empty0) 2) with
  | none =>
    pure ()
  | some _ =>
    pure ()
  -- Pop horizon: after one pop, limit 1 rejects the second pop.
  let popLimit0 := initialKState 2 1
  match (← expectReturned h "pop limit push" (pushOnce popLimit0 1) 0) with
  | none =>
    pure ()
  | some popLimit1 =>
    match (← expectReturned h "pop limit first" (popOnce popLimit1) 0) with
    | none =>
      pure ()
    | some popLimit2 =>
      match (← expectReturned h "pop limit second" (popOnce popLimit2) 3) with
      | none =>
        pure ()
      | some _ =>
        pure ()

/-! ## Differential trace model -/

def kernelTestModelTests (h : Harness) : IO Unit := do
  h.eq "initialCells 0" ((initialCells 4 0).marker) 0
  h.eq "initialCells 1" ((initialCells 4 1).marker) 2
  h.eq "initialCells 4" ((initialCells 4 4).marker) 0
  h.eq "initialCells payload" ((initialCells 4 1).payload) 0
  let st := initialKState 4 100
  h.eq "initialKState capacity" st.params.capacity 4
  h.eq "initialKState mask" st.params.mask 3
  h.eq "initialKState limit" st.params.limit 100
  h.eq "initialKState value" st.params.value 0
  h.eq "initialKState hintW" st.hintW 0
  h.eq "initialKState hintR" st.hintR 0
  h.eq "initialKState regs" (st.regs 3) 0
  h.eq "initialModel W" initialModel.W 0
  h.eq "initialModel R" initialModel.R 0
  h.eq "initialModel vals" initialModel.vals []
  h.eq "stepSeed 0" (stepSeed 0) 1442695040888963407
  h.eq "genOps zero" (genOps 0 1).length 0
  h.eq "genOps length" (genOps 37 5).length 37
  h.check "genOps deterministic" (reprStr (genOps 20 5) == reprStr (genOps 20 5))
  h.check "genOps has push"
      ((genOps 100 1).any
        (fun op =>
          match op with
          | .push _ => true
          | .pop => false))
  h.check "genOps has pop"
      ((genOps 100 1).any
        (fun op =>
          match op with
          | .pop => true
          | .push _ => false))
  let exhausted := pushModel 4 0 initialModel 1
  h.eq "pushModel exhausted status" exhausted.1 3
  let fullModel : Model := { W := 2, R := 0, vals := [1, 2] }
  let full := pushModel 2 100 fullModel 3
  h.eq "pushModel full status" full.1 1
  let pushed := pushModel 4 100 initialModel 5
  h.eq "pushModel success status" pushed.1 0
  h.eq "pushModel success sequence" pushed.2.1 0
  h.eq "pushModel success W" pushed.2.2.W 1
  h.eq "pushModel success vals" pushed.2.2.vals [5]
  let popExhausted := popModel 0 initialModel
  h.eq "popModel exhausted status" popExhausted.1 3
  let popEmpty := popModel 100 initialModel
  h.eq "popModel empty status" popEmpty.1 2
  h.eq "popModel empty value" popEmpty.2.2.1 none
  let stateWithValue : Model := { W := 1, R := 0, vals := [9] }
  let popped := popModel 100 stateWithValue
  h.eq "popModel success status" popped.1 0
  h.eq "popModel success sequence" popped.2.1 0
  h.eq "popModel success value" popped.2.2.1 (some 9)
  h.eq "popModel success R" popped.2.2.2.R 1
  h.eq "popModel success vals" popped.2.2.2.vals []
  match runTrace 4 100 200 3 with
  | .ok lines =>
    h.eq "runTrace length" lines.length 200
  | .error message =>
    h.bad "runTrace" message
  match runTrace 2 3 300 11 with
  | .ok lines =>
    h.check "runTrace full line" (lines.any (fun line => line == "push 0"))
    h.eq "runTrace full length" lines.length 300
  | .error message =>
    h.bad "runTrace full" message
  match runTrace 16 40 300 101 with
  | .ok lines =>
    h.eq "runTrace fuzz length" lines.length 300
  | .error message =>
    h.bad "runTrace fuzz" message
  h.eq "traces length" traces.length 8
  match traces with
  | first :: _ =>
    h.eq "first trace capacity" first.capacity 4
    h.eq "first trace operations" first.operations 5000
  | [] =>
    h.bad "traces" "empty trace table"

/-! ## C renderer -/

def codegenStringTests (h : Harness) : IO Unit := do
  h.eq "ordStr relaxed" (Codegen.ordStr .relaxed) "__ATOMIC_RELAXED"
  h.eq "ordStr acquire" (Codegen.ordStr .acquire) "__ATOMIC_ACQUIRE"
  h.eq "ordStr release" (Codegen.ordStr .release) "__ATOMIC_RELEASE"
  h.eq "ordStr acqRel" (Codegen.ordStr .acqRel) "__ATOMIC_ACQ_REL"
  h.eq "ordStr seqCst" (Codegen.ordStr .seqCst) "__ATOMIC_SEQ_CST"
  h.eq "hintStr write" (Codegen.hintStr .write) "write_index"
  h.eq "hintStr read" (Codegen.hintStr .read) "read_index"
  h.eq "exprStr var" (Codegen.exprStr (.var 2)) "reg2"
  h.eq "exprStr capacity" (Codegen.exprStr (.param .capacity)) "capacity"
  h.eq "exprStr mask" (Codegen.exprStr (.param .mask)) "mask"
  h.eq "exprStr limit" (Codegen.exprStr (.param .limit)) "limit"
  h.eq "exprStr value" (Codegen.exprStr (.param .value)) "value"
  h.eq "exprStr lit" (Codegen.exprStr (.lit 5)) "UINT64_C(5)"
  h.eq "exprStr add" (Codegen.exprStr (.add (.lit 1) (.lit 2))) "((UINT64_C(1)) + (UINT64_C(2)))"
  h.eq "exprStr sub" (Codegen.exprStr (.sub (.lit 1) (.lit 2))) "((UINT64_C(1)) - (UINT64_C(2)))"
  h.eq "exprStr mul" (Codegen.exprStr (.mul (.lit 1) (.lit 2))) "((UINT64_C(1)) * (UINT64_C(2)))"
  h.eq "exprStr band" (Codegen.exprStr (.band (.lit 1) (.lit 2))) "((UINT64_C(1)) & (UINT64_C(2)))"
  h.eq "exprStr bor" (Codegen.exprStr (.bor (.lit 1) (.lit 2))) "((UINT64_C(1)) | (UINT64_C(2)))"
  h.eq "exprStr shl" (Codegen.exprStr (.shl (.lit 1) (.lit 2))) "((UINT64_C(1)) << (UINT64_C(2)))"
  h.eq "exprStr shr" (Codegen.exprStr (.shr (.lit 1) (.lit 2))) "((UINT64_C(1)) >> (UINT64_C(2)))"
  h.eq "exprStr eq" (Codegen.exprStr (.eq (.lit 1) (.lit 2))) "((UINT64_C(1)) == (UINT64_C(2)))"
  h.eq "exprStr ne" (Codegen.exprStr (.ne (.lit 1) (.lit 2))) "((UINT64_C(1)) != (UINT64_C(2)))"
  h.eq "exprStr ult" (Codegen.exprStr (.ult (.lit 1) (.lit 2))) "((UINT64_C(1)) < (UINT64_C(2)))"
  h.eq "exprStr ule" (Codegen.exprStr (.ule (.lit 1) (.lit 2))) "((UINT64_C(1)) <= (UINT64_C(2)))"

def codegenRegisterTests (h : Harness) : IO Unit := do
  h.eq "exprRegs var" (Codegen.exprRegs (.var 3)) [3]
  h.eq "exprRegs param" (Codegen.exprRegs (.param .capacity)) []
  h.eq "exprRegs lit" (Codegen.exprRegs (.lit 1)) []
  h.eq "exprRegs nested" (Codegen.exprRegs (.add (.var 1) (.mul (.var 2) (.var 3)))) [1, 2, 3]
  h.eq "exprRegs all" (Codegen.exprRegs (.ule (.band (.var 1) (.var 2)) (.bor (.var 3) (.var 4))))
      [1, 2, 3, 4]
  h.eq "opReads set" (Codegen.opReads (.set 0 (.add (.var 1) (.var 2)))) [1, 2]
  h.eq "opReads loadCell" (Codegen.opReads (.loadCell 1 2 (.var 3) .acquire)) [3]
  h.eq "opReads casCell"
      (Codegen.opReads (.casCell 0 (.var 1) (.var 2) (.var 3) (.var 4) (.var 5) .relaxed .relaxed))
      [1, 2, 3, 4, 5]
  h.eq "opReads loadHint" (Codegen.opReads (.loadHint 0 .write .relaxed)) []
  h.eq "opReads casHint" (Codegen.opReads (.casHint 0 .write (.var 1) (.var 2) .relaxed)) [1, 2]
  h.eq "opReads storeOut" (Codegen.opReads (.storeOut 0 (.var 4))) [4]
  h.eq "opWrites set" (Codegen.opWrites (.set 3 (.lit 0))) [3]
  h.eq "opWrites loadCell" (Codegen.opWrites (.loadCell 1 2 (.lit 0) .relaxed)) [1, 2]
  h.eq "opWrites casCell"
      (Codegen.opWrites (.casCell 4 (.lit 0) (.lit 0) (.lit 0) (.lit 0) (.lit 0) .relaxed .relaxed))
      [4]
  h.eq "opWrites loadHint" (Codegen.opWrites (.loadHint 5 .read .relaxed)) [5]
  h.eq "opWrites casHint" (Codegen.opWrites (.casHint 6 .read (.lit 0) (.lit 0) .relaxed)) [6]
  h.eq "opWrites storeOut" (Codegen.opWrites (.storeOut 0 (.lit 0))) []

def codegenRenderTests (h : Harness) : IO Unit := do
  h.eq "formatCall empty" (Codegen.formatCall 0 "head(" [] ");") ["head();"]
  h.eq "formatCall one" (Codegen.formatCall 0 "head(" ["a"] ");") ["head(a);"]
  let longA := String.ofList (List.replicate 40 'a')
  let longB := String.ofList (List.replicate 40 'b')
  h.eq "formatCall wrap" (Codegen.formatCall 0 "f(" [longA, longB] ")")
      ["f(" ++ longA ++ ",", "  " ++ longB ++ ")"]
  let dead := Codegen.casHintLines true 1 .write (.lit 0) (.lit 1) .relaxed
  h.eq "casHintLines dead length" dead.length 6
  h.check "casHintLines dead void" (hasSubstring (dead.getD 3 "") "(void)mpmc_cas_u64")
  let alive := Codegen.casHintLines false 1 .write (.lit 0) (.lit 1) .relaxed
  h.check "casHintLines alive assign" (hasSubstring (alive.getD 3 "") "reg1 = mpmc_cas_u64")
  h.check "casHintLines expected wrapper"
      (hasSubstring (alive.getD 1 "") "mpmc_cas_u64_expected _expected")
  h.check "casHintLines desired wrapper"
      (hasSubstring (alive.getD 2 "") "mpmc_cas_u64_desired _desired")
  h.eq "opLines set" (Codegen.opLines [] (.set 2 (.lit 5))) ["reg2 = UINT64_C(5);"]
  h.eq "opLines storeOut" (Codegen.opLines [] (.storeOut 1 (.var 3))) ["*out1 = reg3;"]
  let load := Codegen.opLines [] (.loadCell 2 3 (.lit 1) .seqCst)
  h.eq "opLines loadCell length" load.length 6
  h.check "opLines loadCell marker" (hasSubstring (load.getD 3 "") "reg2 = _cell.marker")
  h.check "opLines loadCell payload" (hasSubstring (load.getD 4 "") "reg3 = _cell.payload")
  let cellCas :=
    Codegen.opLines [] (.casCell 4 (.lit 1) (.lit 2) (.lit 3) (.lit 4) (.lit 5) .seqCst .acquire)
  h.check "opLines casCell call" (hasSubstring (cellCas.getD 5 "") "reg4 = mpmc_cas_cell(")
  h.check "opLines casCell success order"
      (hasSubstring (cellCas.getD 3 "") "mpmc_cas_cell_success_order")
  h.check "opLines casCell failure order"
      (hasSubstring (cellCas.getD 4 "") "mpmc_cas_cell_failure_order")
  h.eq "opLines loadHint" (Codegen.opLines [] (.loadHint 0 .read .acquire))
      ["reg0 = mpmc_load_u64(&queue->read_index, __ATOMIC_ACQUIRE);"]
  h.eq "termLines goto" (Codegen.termLines (.goto 3)) ["state = UINT64_C(3);", "break;"]
  h.eq "termLines branch" (Codegen.termLines (.branch (.lit 1) 2 4))
      ["state = UINT64_C(4);", "if UINT64_C(1) {", "  state = UINT64_C(2);", "}", "break;"]
  h.eq "termLines ret" (Codegen.termLines (.ret (.var 0))) ["return reg0;"]
  h.eq "termLines trap" (Codegen.termLines .trap) ["__builtin_trap();"]
  h.eq "termReads goto" (Codegen.termReads (.goto 0)) []
  h.eq "termReads branch" (Codegen.termReads (.branch (.var 1) 0 1)) [1]
  h.eq "termReads ret" (Codegen.termReads (.ret (.var 2))) [2]
  h.eq "termReads trap" (Codegen.termReads .trap) []
  h.eq "termSuccessors goto" (Codegen.termSuccessors (.goto 3)) [3]
  h.eq "termSuccessors branch" (Codegen.termSuccessors (.branch (.lit 1) 2 4)) [2, 4]
  h.eq "termSuccessors ret" (Codegen.termSuccessors (.ret (.lit 0))) []
  h.eq "termSuccessors trap" (Codegen.termSuccessors .trap) []
  h.eq "normalizeRegs" (Codegen.normalizeRegs 4 [3, 1, 1]) [1, 3]
  h.eq "normalizeRegs out of range" (Codegen.normalizeRegs 4 [9]) []
  h.eq "normalizeRegs empty" (Codegen.normalizeRegs 4 []) []

def codegenLivenessTests (h : Harness) : IO Unit := do
  let block : Block := { ops := [.set 1 (.var 0), .set 0 (.lit 5)], term := .ret (.var 1) }
  h.eq "blockUseDefs" (Codegen.blockUseDefs block) ([0], [1, 0])
  let liveProgram : Program :=
    { name := "test_live"
      params := []
      regCount := 2
      outCount := 0
      entry := 0
      blocks :=
        [{ ops := [.set 0 (.lit 1)], term := .goto 1 }, { ops := [], term := .ret (.var 0) }] }
  h.eq "nextLiveOuts" (Codegen.nextLiveOuts liveProgram [[], []]) [[0], []]
  h.eq "liveOutSets" (Codegen.liveOutSets liveProgram) [[0], []]
  h.eq "liveInFor" (Codegen.liveInFor liveProgram [[], []] 1) [0]
  let blockLines := Codegen.blockLines 0 block []
  h.eq "blockLines label" (blockLines.head!) "    case UINT64_C(0):"
  h.check "blockLines indented" (hasSubstring (blockLines.getD 1 "") "      ")
  h.check "blockStr" (hasSubstring (Codegen.blockStr 0 block []) "case UINT64_C(0):")

def codegenProgramTests (h : Harness) : IO Unit := do
  let pushSig := Codegen.signatureLines pushProgram
  h.eq "signatureLines push head" (pushSig.head!) "static inline uint64_t mpmc_kernel_push("
  h.check "signatureLines push value" (pushSig.any (fun line => hasSubstring line "uint64_t value"))
  h.check "signatureLines push out0" (pushSig.any (fun line => hasSubstring line "uint64_t *out0"))
  h.check "signatureLines push close" (pushSig.getD (pushSig.length - 1) "" |>.endsWith ") {")
  let popSig := Codegen.signatureLines popProgram
  h.check "signatureLines pop no value"
      (!(popSig.any (fun line => hasSubstring line "uint64_t value")))
  h.check "signatureLines pop out1" (popSig.any (fun line => hasSubstring line "uint64_t *out1"))
  let pushText := Codegen.programStr pushProgram
  h.check "programStr switch" (hasSubstring pushText "switch (state) {")
  h.check "programStr trap" (hasSubstring pushText "default:\n      __builtin_trap();")
  h.check "programStr entry state" (hasSubstring pushText "uint64_t state = UINT64_C(0);")
  h.check "programStr closes" (pushText.endsWith "}")
  let crossText := Codegen.programStr Codegen.crossBlockReadProgram
  h.check "cross-block assignment" (hasSubstring crossText "reg0 = mpmc_cas_u64(")
  h.check "cross-block no void" (!(hasSubstring crossText "(void)mpmc_cas_u64"))
  let deadText := Codegen.programStr Codegen.deadCasProgram
  h.check "dead CAS void" (hasSubstring deadText "(void)mpmc_cas_u64")
  h.check "dead CAS no assignment" (!(hasSubstring deadText "reg0 = mpmc_cas_u64"))
  let annotated := Codegen.programStrAnnotated pushProgram
  h.check "annotated entry point" (hasSubstring annotated Codegen.entryPointAnnotation)
  h.check "annotated swappable" (hasSubstring annotated Codegen.swappableAnnotation)
  h.eq "strip push" (Codegen.stripEntryPointSuppressions annotated) pushText
  h.check "strip leaves other nolint"
      (Codegen.stripEntryPointSuppressions "// NOLINTNEXTLINE(other-check): keep" ==
        "// NOLINTNEXTLINE(other-check): keep")
  h.check "kernelText nonempty" (Codegen.kernelText.length > 0)
  h.check "kernelText push" (hasSubstring Codegen.kernelText "mpmc_kernel_push")
  h.check "kernelText pop" (hasSubstring Codegen.kernelText "mpmc_kernel_pop")
  h.eq "stripped body" (Codegen.stripEntryPointSuppressions Codegen.kernelBody) Codegen.kernelText
  h.eq "render composition" Codegen.render
      (Codegen.headerPrefix ++ Codegen.kernelBody ++ Codegen.footerSuffix)
  h.eq "header template" Codegen.headerPrefix Codegen.expectedHeaderPrefix
  h.eq "footer template" Codegen.footerSuffix Codegen.expectedFooterSuffix
  h.eq "header lines" (Codegen.headerPrefix.splitOn "\n").length 19
  h.eq "footer lines" (Codegen.footerSuffix.splitOn "\n").length 5
  h.eq "kernel digest" Codegen.kernelDigest 2424375504593009807
  h.eq "kernel ABI digest" Codegen.kernelAbiDigest 3337966274801312337
  h.check "digest define" (hasSubstring Codegen.digestDefine "2424375504593009807")
  h.check "ABI define" (hasSubstring Codegen.abiDigestDefine "3337966274801312337")
  h.check "banner generator" (hasSubstring Codegen.banner "lake exe mpmc-codegen")
  h.check "render has banner" (hasSubstring Codegen.render Codegen.banner)

/-! ## Entry point -/

def runAll : IO UInt32 := do
  let h ← Harness.create
  abstractTests h
  viewTests h
  protocolTests h
  layoutTests h
  evalTests h
  execTests h
  stepTests h
  registerTests h
  programShapeTests h
  kernelRunTests h
  kernelTestModelTests h
  codegenStringTests h
  codegenRegisterTests h
  codegenRenderTests h
  codegenLivenessTests h
  codegenProgramTests h
  h.finish

end Mpmc.Test

def main : IO UInt32 :=
  Mpmc.Test.runAll
