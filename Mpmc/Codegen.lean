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

def termStr : Term → String
  | .goto b => "goto L" ++ toString b ++ ";"
  | .branch c t f =>
      "if " ++ exprStr c ++ " { goto L" ++ toString t ++ "; } else { goto L" ++
      toString f ++ "; }"
  | .ret e => "return " ++ exprStr e ++ ";"
  | .trap => "__builtin_trap();"

def blockStr (i : Nat) (b : Block) : String :=
  let label := "L" ++ toString i ++ ":"
  let body := String.intercalate "\n  " (b.ops.map opStr)
  if body.isEmpty then
    label ++ "\n  " ++ termStr b.term
  else
    label ++ "\n  " ++ body ++ "\n  " ++ termStr b.term

def programStr (p : Program) : String :=
  let valueParam := if p.params.contains .value then ", uint64_t value" else ""
  let outParams :=
    String.join ((List.range p.outCount).map
      (fun i => ", uint64_t *out" ++ toString i))
  let signature :=
    "static inline uint64_t " ++ p.name ++ "(struct mpmc_queue *q" ++
    ", uint64_t capacity, uint64_t mask, uint64_t limit" ++
    valueParam ++ outParams ++ ") {"
  let regs :=
    "  uint64_t " ++
    String.intercalate ", "
      ((List.range p.regCount).map (fun i => "r" ++ toString i ++ " = 0")) ++
    ";"
  let blocks :=
    String.intercalate "\n" ((List.range p.blocks.length).map
      (fun i =>
        match p.blocks[i]? with
        | some b => blockStr i b
        | none => ""))
  signature ++ "\n" ++ regs ++ "\n  goto L" ++ toString p.entry ++ ";\n" ++
    blocks ++ "\n}"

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

/-- Narrow suppressions for the generated kernel text itself.  The directives
    are emitted around, not inside, `kernelText` so the kernel digest and the
    shm ABI hash stay unchanged.  A C++ translation unit that includes the
    generated header sees machine-written `static` helpers and `_cell` copies
    that trip style checks, and its kernel entry points keep the fixed ABI
    parameter order; the algorithm text is not hand-editable. -/
def kernelSuppressionBegin : String :=
  "// NOLINTBEGIN(clang-analyzer-deadcode.DeadStores, misc-use-anonymous-namespace, misc-const-correctness, bugprone-easily-swappable-parameters): unavoidable machine-generated exception: the fixed-register IR, anonymous namespace, const-correctness rewrites, and fixed ABI parameter order cannot carry line-local annotations\n"

def kernelSuppressionEnd : String :=
  "// NOLINTEND(clang-analyzer-deadcode.DeadStores, misc-use-anonymous-namespace, misc-const-correctness, bugprone-easily-swappable-parameters)\n"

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
  banner ++ digestDefine ++ kernelSuppressionBegin ++ kernelText ++ "\n" ++
  kernelSuppressionEnd ++
  "\n#endif /* MPMC_LEAN_KERNEL_INC */\n"

end Mpmc.Codegen

def main : IO Unit := do
  IO.FS.createDirAll "bindings/c/include"
  IO.FS.writeFile "bindings/c/include/mpmc/detail/kernel.inc" Mpmc.Codegen.render
  IO.println "wrote bindings/c/include/mpmc/detail/kernel.inc"
