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
  Print the verified kernel programs as C.

  The output is checked in as `bindings/c/include/mpmc/detail/kernel.inc` and included by
  `bindings/c/src/mpmc.c` after the internal layout definitions.  CI regenerates it and
  fails on a diff, so the shipped C always corresponds to the programs whose
  semantics `Mpmc.Kernel.run` interprets.
-/

import Mpmc.Kernel

open Mpmc.Kernel

namespace Mpmc.Codegen

def ordStr : MemOrd → String
  | .relaxed => "__ATOMIC_RELAXED"
  | .acquire => "__ATOMIC_ACQUIRE"
  | .release => "__ATOMIC_RELEASE"
  | .acqRel => "__ATOMIC_ACQ_REL"
  | .seqCst => "__ATOMIC_SEQ_CST"

def hintStr : Hint → String
  | .write => "write_index"
  | .read => "read_index"

def exprStr : Expr → String
  | .var n => "r" ++ toString n
  | .param .capacity => "capacity"
  | .param .mask => "mask"
  | .param .limit => "limit"
  | .param .value => "value"
  | .lit v => "UINT64_C(" ++ toString v.toNat ++ ")"
  | .add a b => "((" ++ exprStr a ++ ") + (" ++ exprStr b ++ "))"
  | .sub a b => "((" ++ exprStr a ++ ") - (" ++ exprStr b ++ "))"
  | .mul a b => "((" ++ exprStr a ++ ") * (" ++ exprStr b ++ "))"
  | .band a b => "((" ++ exprStr a ++ ") & (" ++ exprStr b ++ "))"
  | .bor a b => "((" ++ exprStr a ++ ") | (" ++ exprStr b ++ "))"
  | .shl a b => "((" ++ exprStr a ++ ") << (" ++ exprStr b ++ "))"
  | .shr a b => "((" ++ exprStr a ++ ") >> (" ++ exprStr b ++ "))"
  | .eq a b => "((" ++ exprStr a ++ ") == (" ++ exprStr b ++ "))"
  | .ne a b => "((" ++ exprStr a ++ ") != (" ++ exprStr b ++ "))"
  | .ult a b => "((" ++ exprStr a ++ ") < (" ++ exprStr b ++ "))"
  | .ule a b => "((" ++ exprStr a ++ ") <= (" ++ exprStr b ++ "))"

/-- Registers read by an expression.  The generator uses this only to decide
    whether a `casHint` result is dead in its block; it never changes the
    emitted algorithm text or the kernel digest. -/
def exprRegs : Expr → List Nat
  | .var n => [n]
  | .param _ => []
  | .lit _ => []
  | .add a b => exprRegs a ++ exprRegs b
  | .sub a b => exprRegs a ++ exprRegs b
  | .mul a b => exprRegs a ++ exprRegs b
  | .band a b => exprRegs a ++ exprRegs b
  | .bor a b => exprRegs a ++ exprRegs b
  | .shl a b => exprRegs a ++ exprRegs b
  | .shr a b => exprRegs a ++ exprRegs b
  | .eq a b => exprRegs a ++ exprRegs b
  | .ne a b => exprRegs a ++ exprRegs b
  | .ult a b => exprRegs a ++ exprRegs b
  | .ule a b => exprRegs a ++ exprRegs b

def opStr : Op → String
  | .set r e => "r" ++ toString r ++ " = " ++ exprStr e ++ ";"
  | .loadCell m p slot ord =>
      "{ mpmc_cell _cell = mpmc_load_cell(&mpmc_slots(q)[" ++ exprStr slot ++
      "].value, " ++ ordStr ord ++ "); r" ++ toString m ++ " = _cell.marker; r" ++
      toString p ++ " = _cell.payload; }"
  | .casCell r slot em ep dm dp okOrd failOrd =>
      "r" ++ toString r ++ " = mpmc_cas_cell(&mpmc_slots(q)[" ++ exprStr slot ++
      "].value, " ++ exprStr em ++ ", " ++ exprStr ep ++ ", " ++ exprStr dm ++
      ", " ++ exprStr dp ++ ", " ++ ordStr okOrd ++ ", " ++
      ordStr failOrd ++ ");"
  | .loadHint r which ord =>
      "r" ++ toString r ++ " = mpmc_load_u64(&q->" ++ hintStr which ++
      ", " ++ ordStr ord ++ ");"
  | .casHint r which expected desired ord =>
      "r" ++ toString r ++ " = mpmc_cas_u64(&q->" ++ hintStr which ++ ", " ++
      exprStr expected ++ ", " ++ exprStr desired ++ ", " ++ ordStr ord ++
      ");"
  | .storeOut which e => "*out" ++ toString which ++ " = " ++ exprStr e ++ ";"

/-- Registers read by an operation. -/
def opReads : Op → List Nat
  | .set _ e => exprRegs e
  | .loadCell _ _ slot _ => exprRegs slot
  | .casCell _ slot em ep dm dp _ _ =>
      exprRegs slot ++ exprRegs em ++ exprRegs ep ++ exprRegs dm ++ exprRegs dp
  | .loadHint _ _ _ => []
  | .casHint _ _ expected desired _ => exprRegs expected ++ exprRegs desired
  | .storeOut _ e => exprRegs e

def termStr : Term → String
  | .goto b => "goto L" ++ toString b ++ ";"
  | .branch c t f =>
      "if " ++ exprStr c ++ " { goto L" ++ toString t ++ "; } else { goto L" ++
      toString f ++ "; }"
  | .ret e => "return " ++ exprStr e ++ ";"
  | .trap => "__builtin_trap();"

/-- Registers read by a terminator. -/
def termReads : Term → List Nat
  | .goto _ => []
  | .branch c _ _ => exprRegs c
  | .ret e => exprRegs e
  | .trap => []

def blockLines (i : Nat) (b : Block) : List String :=
  let label := "L" ++ toString i ++ ":"
  if b.ops.isEmpty then
    [label, termStr b.term]
  else
    [label] ++ b.ops.map opStr ++ [termStr b.term]

def blockStr (i : Nat) (b : Block) : String :=
  String.intercalate "\n  " (blockLines i b)

/-- Render one program with a caller-selected block renderer.  Both the
    digested text and the annotated output go through this function, so a
    change to the emitted algorithm necessarily changes `kernelText`. -/
def programStrWith (signatureSuffix : String)
    (renderBlock : Nat → Block → String) (p : Program) : String :=
  let valueParam := if p.params.contains .value then ", uint64_t value" else ""
  let outParams :=
    String.join ((List.range p.outCount).map
      (fun i => ", uint64_t *out" ++ toString i))
  let signature :=
    "static inline uint64_t " ++ p.name ++ "(struct mpmc_queue *q" ++
    ", uint64_t capacity, uint64_t mask, uint64_t limit" ++
    valueParam ++ outParams ++ ") {" ++ signatureSuffix
  let regs :=
    "  uint64_t " ++
    String.intercalate ", "
      ((List.range p.regCount).map (fun i => "r" ++ toString i ++ " = 0")) ++
    ";"
  let blocks :=
    String.intercalate "\n" ((List.range p.blocks.length).map
      (fun i =>
        match p.blocks[i]? with
        | some b => renderBlock i b
        | none => ""))
  signature ++ "\n" ++ regs ++ "\n  goto L" ++ toString p.entry ++ ";\n" ++
    blocks ++ "\n}"

def programStr (p : Program) : String :=
  programStrWith "" blockStr p

/-- The generated kernel entry points keep the fixed shared-memory ABI
    parameter order.  The signature must stay valid C11, so the
    C++-only anonymous-namespace and trailing-return-type rewrites cannot
    apply; those are suppressed at the generated line. -/
def swapParameterDirective : String :=
  "// NOLINT(bugprone-easily-swappable-parameters, misc-use-anonymous-namespace, modernize-use-trailing-return-type)"

/-- A `casHint` that overwrites a register no later instruction in its block
    reads leaves a dead store in the generated C. -/
def deadStoreDirective : String :=
  "// NOLINT(clang-analyzer-deadcode.DeadStores)"

/-- The `loadCell` local mirrors the digested Lean cell value.  Qualifying it
    `const` would change the digested kernel text and therefore the shared
    ABI hash without changing behaviour, so the generated line keeps the
    reviewed declaration. -/
def constCellDirective : String :=
  "// NOLINT(misc-const-correctness)"

def opLine (readsAfter : List Nat) (op : Op) : String :=
  let line := opStr op
  match op with
  | .casHint r _ _ _ _ =>
      if readsAfter.contains r then line else line ++ " " ++ deadStoreDirective
  | .loadCell _ _ _ _ => line ++ " " ++ constCellDirective
  | _ => line

/-- Render one block, annotating only the generated sites that the reviewed
    clang-tidy profile reports.  The annotations are comments and do not enter
    `kernelText` or the kernel digest. -/
def annotatedOpLines (ops : List Op) (term : Term) : List String :=
  let rec go (remaining : List Op) (readsAfter : List Nat) (lines : List String) :
      List String :=
    match remaining with
    | [] => lines
    | op :: rest =>
        go rest (opReads op ++ readsAfter) (opLine readsAfter op :: lines)
  go ops.reverse (termReads term) []

def annotatedBlockLines (i : Nat) (b : Block) : List String :=
  let label := "L" ++ toString i ++ ":"
  if b.ops.isEmpty then
    [label, termStr b.term]
  else
    [label] ++ annotatedOpLines b.ops b.term ++ [termStr b.term]

def annotatedBlockStr (i : Nat) (b : Block) : String :=
  String.intercalate "\n  " (annotatedBlockLines i b)

def annotatedProgramStr (p : Program) : String :=
  programStrWith (" " ++ swapParameterDirective) annotatedBlockStr p

def kernelText : String :=
  programStr pushProgram ++ "\n\n" ++ programStr popProgram

/-- FNV-1a 64 over the exact generated algorithm text.  The digest is part of
    the shared-memory kernel-ABI hash, so a change to either program changes
    the ABI even if a human forgets to bump a version constant. -/
def kernelDigest : Nat :=
  let mask := 18446744073709551615
  kernelText.toList.foldl
    (fun h c => ((h ^^^ c.toNat) * 1099511628211) &&& mask)
    14695981039346656037

def banner : String :=
  "/* Generated by `lake exe mpmc-codegen` from Mpmc/Kernel.lean.\n" ++
  "   Do not edit by hand; regenerate and commit. */\n\n"

def digestDefine : String :=
  "#define MPMC_GENERATED_KERNEL_DIGEST UINT64_C(" ++
  toString kernelDigest ++ ")\n\n"

def render : String :=
  "/*\n" ++
  " * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.\n" ++
  " * The contents of this file are subject to the Common Public Attribution\n" ++
  " * License Version 1.0 (the \"License\"); you may not use this file except in\n" ++
  " * compliance with the License. You may obtain a copy of the License at\n" ++
  " * https://opensource.org/license/cpal-1-0.\n" ++
  " * The Original Code is mpmc-lean. The Initial Developer is Mohammad Mahdi\n" ++
  " * Abdollahpour. See LICENSE and NOTICE.\n" ++
  " */\n\n" ++
  "#ifndef MPMC_LEAN_KERNEL_INC\n" ++
  "#define MPMC_LEAN_KERNEL_INC\n\n" ++
  banner ++ digestDefine ++
  annotatedProgramStr pushProgram ++ "\n\n" ++ annotatedProgramStr popProgram ++
  "\n#endif /* MPMC_LEAN_KERNEL_INC */\n"

end Mpmc.Codegen

def main : IO Unit := do
  IO.FS.createDirAll "bindings/c/include"
  IO.FS.writeFile "bindings/c/include/mpmc/detail/kernel.inc" Mpmc.Codegen.render
  IO.println "wrote bindings/c/include/mpmc/detail/kernel.inc"
