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
  | .var n => "reg" ++ toString n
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
    emitted calls or memory orders. -/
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

def casHintStr (deadResult : Bool) (r : Nat) (which : Hint) (expected desired : Expr)
    (ord : MemOrd) : String :=
  (if deadResult then "(void)" else "reg" ++ toString r ++ " = ") ++ "mpmc_cas_u64(&queue->" ++
    hintStr which ++
    ", " ++
    exprStr expected ++
    ", " ++
    exprStr desired ++
    ", " ++
    ordStr ord ++
    ");"

/-- Greedily pack a call's arguments into 80-column lines, indenting
    continuations under the first argument.  This mirrors clang-format's LLVM
    style for the fixed generated call and signature shapes.  `indent` is the
    indentation the caller adds to every line, so the width check uses the
    final column rather than the fragment length. -/
def formatCall (indent : Nat) (head : String) (args : List String) (tail : String) : List String :=
  let continuation := String.ofList (List.replicate head.length ' ')
  let rec go (remaining : List String) (line : String) (acc : List String) : List String :=
    match remaining with
    | [] => acc ++ [line ++ tail]
    | arg :: rest =>
      let separator := if line == head then "" else ", "
      let candidate := line ++ separator ++ arg
      if line != head && candidate.length + indent > 80 then
        go rest (continuation ++ arg) (acc ++ [line ++ ","])
      else go rest candidate acc
  go args head []

/-- Render one operation as the exact statement text consumed by clang-format.
    The `loadCell` temporary is `const`, and a `casHint` whose result no later
    instruction reads is discarded with a `void` cast instead of being assigned
    to a dead register.  Neither rewrite changes the call or its memory order. -/
def opLines (readsAfter : List Nat) (op : Op) : List String :=
  match op with
  | .set r e => ["reg" ++ toString r ++ " = " ++ exprStr e ++ ";"]
  | .loadCell m p slot ord =>
    ["{", "  const mpmc_cell _cell =",
      "      mpmc_load_cell(&mpmc_slots(queue)[" ++ exprStr slot ++ "].value, " ++ ordStr ord ++
        ");",
      "  reg" ++ toString m ++ " = _cell.marker;", "  reg" ++ toString p ++ " = _cell.payload;",
      "}"]
  | .casCell r slot em ep dm dp okOrd failOrd =>
    formatCall 6 ("reg" ++ toString r ++ " = mpmc_cas_cell(")
      ["&mpmc_slots(queue)[" ++ exprStr slot ++ "].value", exprStr em, exprStr ep, exprStr dm,
        exprStr dp, ordStr okOrd, ordStr failOrd]
      ");"
  | .loadHint r which ord =>
    ["reg" ++ toString r ++ " = mpmc_load_u64(&queue->" ++ hintStr which ++ ", " ++ ordStr ord ++
        ");"]
  | .casHint r which expected desired ord =>
    [casHintStr (!readsAfter.contains r) r which expected desired ord]
  | .storeOut which e => ["*out" ++ toString which ++ " = " ++ exprStr e ++ ";"]

/-- Registers read by an operation. -/
def opReads : Op → List Nat
  | .set _ e => exprRegs e
  | .loadCell _ _ slot _ => exprRegs slot
  | .casCell _ slot em ep dm dp _ _ =>
    exprRegs slot ++ exprRegs em ++ exprRegs ep ++ exprRegs dm ++ exprRegs dp
  | .loadHint _ _ _ => []
  | .casHint _ _ expected desired _ => exprRegs expected ++ exprRegs desired
  | .storeOut _ e => exprRegs e

/-- Render a terminator as one state transition inside the dispatch loop.
    A branch assigns the fall-through target first and overrides it when the
    condition holds, which avoids an `else` arm and keeps the generated
    function under the cognitive-complexity threshold.  Every block that does
    not return ends with `break`, so the loop dispatches the selected block
    without any `goto` in the generated C. -/
def termLines : Term → List String
  | .goto b => ["state = UINT64_C(" ++ toString b ++ ");", "break;"]
  | .branch c t f =>
    ["state = UINT64_C(" ++ toString f ++ ");", "if " ++ exprStr c ++ " {",
      "  state = UINT64_C(" ++ toString t ++ ");", "}", "break;"]
  | .ret e => ["return " ++ exprStr e ++ ";"]
  | .trap => ["__builtin_trap();"]

/-- Registers read by a terminator. -/
def termReads : Term → List Nat
  | .goto _ => []
  | .branch c _ _ => exprRegs c
  | .ret e => exprRegs e
  | .trap => []

/-- Render the operations of one block in program order.  `readsAfter` is the
    set of registers read later in the same block, including its terminator. -/
def opBlockLines (ops : List Op) (term : Term) : List String :=
  let rec go (remaining : List Op) (readsAfter : List Nat) (lines : List String) : List String :=
    match remaining with
    | [] => lines
    | op :: rest => go rest (opReads op ++ readsAfter) (opLines readsAfter op ++ lines)
  go ops.reverse (termReads term) []

def blockLines (i : Nat) (b : Block) : List String :=
  let label := "    case UINT64_C(" ++ toString i ++ "):"
  let body := opBlockLines b.ops b.term ++ termLines b.term
  [label] ++ body.map (fun line => "      " ++ line)

def blockStr (i : Nat) (b : Block) : String :=
  String.intercalate "\n" (blockLines i b)

/-- Render one program exactly as it is shipped.  The text produced here is the
    input to both the digest and the checked-in header, so a formatting change
    is a digest change even when the addressed algorithm is unchanged.  Every
    line is already clang-format-canonical under the repository's 80-column
    profile, so the generated include needs no formatter exception. -/
def programStr (p : Program) : String :=
  let valueParam := if p.params.contains .value then ["uint64_t value"] else []
  let outParams := (List.range p.outCount).map (fun i => "uint64_t *out" ++ toString i)
  let params :=
    ["struct mpmc_queue *queue", "uint64_t capacity", "uint64_t mask", "uint64_t limit"] ++
      valueParam ++
      outParams
  let signature :=
    String.intercalate "\n" (formatCall 0 ("static inline uint64_t " ++ p.name ++ "(") params ") {")
  let regs :=
    String.intercalate "\n"
      ((List.range p.regCount).map (fun i => "  uint64_t reg" ++ toString i ++ " = 0;"))
  let blocks :=
    String.intercalate "\n"
      ((List.range p.blocks.length).map
        (fun i =>
          match p.blocks[i]? with
          | some b => blockStr i b
          | none => ""))
  signature ++ "\n" ++ regs ++ "\n  uint64_t state = UINT64_C(" ++ toString p.entry ++ ");\n" ++
    "  for (;;) {\n" ++
    "    switch (state) {\n" ++
    blocks ++
    "\n    default:\n      __builtin_trap();\n    }\n  }\n}"

/-- The generated kernel entry points keep the fixed shared-memory ABI
    parameter order, so C's swappable-parameter warning is expected across the
    wrapped parameter lines.  The anonymous-namespace and trailing-return-type
    rewrites are C++-only and cannot apply to the shared C11 header.  A
    begin/end pair covers the whole entry point, including its wrapped
    parameter list; `check_ci_guards.py` strips these lines and still audits
    every diagnostic. -/
def entryPointBegin : String :=
  "// NOLINTBEGIN(bugprone-easily-swappable-parameters, misc-use-anonymous-namespace, modernize-use-trailing-return-type)"

def entryPointEnd : String :=
  "// NOLINTEND(bugprone-easily-swappable-parameters, misc-use-anonymous-namespace, modernize-use-trailing-return-type)"

/-- The exact algorithm text covered by the digest: both programs in emission
    order, with no generator-owned suppression or header text. -/
def kernelText : String :=
  programStr pushProgram ++ "\n\n" ++ programStr popProgram

/-- The generator-owned body of the shipped include: both programs in emission
    order, each wrapped in the reviewed entry-point suppression pair.  `render`
    emits exactly this text between the digest define and the include guard. -/
def kernelBody : String :=
  entryPointBegin ++ "\n" ++ programStr pushProgram ++ "\n" ++ entryPointEnd ++ "\n\n" ++
    entryPointBegin ++
    "\n" ++
    programStr popProgram ++
    "\n" ++
    entryPointEnd

/-- Remove exactly the generator-owned entry-point suppression lines.  This
    mirrors the stripped-header audit in `tools/check_ci_guards.py`, but at
    build time it ties the rendered body to the digested algorithm text. -/
def stripEntryPointSuppressions (text : String) : String :=
  String.intercalate "\n" <|
    (text.splitOn "\n").filter (fun line => line != entryPointBegin && line != entryPointEnd)

-- The shipped renderer owns no algorithm text beyond `kernelText`: stripping
-- only the reviewed suppression lines yields exactly the digested programs.
#guard stripEntryPointSuppressions kernelBody == kernelText

-- The body has exactly one begin/end pair per entry point and the digested
-- text contains none, so the line filter cannot hide a duplicate suppression.
#guard (kernelBody.splitOn entryPointBegin).length == 3

#guard (kernelBody.splitOn entryPointEnd).length == 3

#guard (kernelText.splitOn entryPointBegin).length == 1

#guard (kernelText.splitOn entryPointEnd).length == 1

-- Negative control: a renderer edit that adds text not represented in the
-- digested programs changes the stripped body, so the guard above would fail.
#guard stripEntryPointSuppressions (kernelBody ++ "\n// unrepresented edit") != kernelText

/-- FNV-1a 64 over the exact generated algorithm text.  The digest is part of
    the shared-memory kernel-ABI hash, so a change to either program changes
    the ABI even if a human forgets to bump a version constant.  The review-only
    entry-point suppression lines inserted by `render` are outside `kernelText`;
    `kernelBody` is proven to strip back to `kernelText`, and the generated-file
    guard independently strips exactly those lines before auditing the C. -/
def kernelDigest : Nat :=
  let mask := 18446744073709551615
  kernelText.toList.foldl (fun h c => ((h ^^^ c.toNat) * 1099511628211) &&& mask)
    14695981039346656037

def banner : String :=
  "/* Generated by `lake exe mpmc-codegen` from Mpmc/Kernel.lean.\n" ++
    "   Do not edit by hand; regenerate and commit. */\n\n"

def digestDefine : String :=
  "#define MPMC_GENERATED_KERNEL_DIGEST UINT64_C(" ++ toString kernelDigest ++ ")\n\n"

/-- Every byte `render` emits before the digested kernel body: the license
    header, the include guard, the generation banner and the digest define.
    Keeping this a literal constant makes the whole output composition a fixed
    prefix followed by `kernelBody` and a fixed suffix. -/
def headerPrefix : String :=
  "/*\n" ++ " * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.\n" ++
    " * The contents of this file are subject to the Common Public Attribution\n" ++
    " * License Version 1.0 (the \"License\"); you may not use this file except in\n" ++
    " * compliance with the License. You may obtain a copy of the License at\n" ++
    " * https://opensource.org/license/cpal-1-0.\n" ++
    " * The Original Code is mpmc-lean. The Initial Developer is Mohammad Mahdi\n" ++
    " * Abdollahpour. See LICENSE and NOTICE.\n" ++
    " */\n\n" ++
    "#ifndef MPMC_DETAIL_KERNEL_INC\n" ++
    "#define MPMC_DETAIL_KERNEL_INC\n\n" ++
    banner ++
    digestDefine

/-- Every byte `render` emits after the digested kernel body: the include-guard
    close. -/
def footerSuffix : String :=
  "\n#endif /* MPMC_DETAIL_KERNEL_INC */\n"

def render : String :=
  headerPrefix ++ kernelBody ++ footerSuffix

-- The full output is exactly the fixed header prefix, the verified kernel body
-- and the fixed footer suffix.  Text added directly to `render` outside
-- `kernelBody` (between the digest define and the body, or before the
-- include-guard close) breaks this equality.  The body-only guards above prove
-- that the body itself carries exactly the digested algorithm text.
#guard render == headerPrefix ++ kernelBody ++ footerSuffix

-- The prefix ends at the digest define, so nothing can sit between the digest
-- and the kernel body it describes, and the suffix is exactly the guard close.
#guard headerPrefix.endsWith digestDefine

#guard footerSuffix == "\n#endif /* MPMC_DETAIL_KERNEL_INC */\n"

-- The prefix and suffix have fixed line counts, so a line inserted anywhere in
-- either literal (including before the include guard) is rejected as well.
#guard (headerPrefix.splitOn "\n").length == 19

#guard (footerSuffix.splitOn "\n").length == 3

-- The body occurs exactly once in the full render, so the composition cannot
-- repeat, split or relocate it.
#guard (render.splitOn kernelBody).length == 2

-- Negative controls: an extra line outside the body, either appended before
-- the include-guard close or inserted after the digest define, changes the full
-- rendered text, so the composition guard above would fail.
#guard headerPrefix ++ kernelBody ++ "\n// unrepresented edit" ++ footerSuffix != render

#guard headerPrefix ++ "\n// unrepresented edit" ++ kernelBody ++ footerSuffix != render

end Mpmc.Codegen

def main : IO Unit := do
  IO.FS.createDirAll "bindings/c/include"
  IO.FS.writeFile "bindings/c/include/mpmc/detail/kernel.inc" Mpmc.Codegen.render
  IO.println "wrote bindings/c/include/mpmc/detail/kernel.inc"
