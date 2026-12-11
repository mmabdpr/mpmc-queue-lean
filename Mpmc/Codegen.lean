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

def casHintLines (deadResult : Bool) (r : Nat) (which : Hint) (expected desired : Expr)
    (ord : MemOrd) : List String :=
  let result := if deadResult then "(void)" else "reg" ++ toString r ++ " = "
  let head := "  " ++ result ++ "mpmc_cas_u64("
  ["{", "  const mpmc_cas_u64_expected _expected = {" ++ exprStr expected ++ "};",
      "  const mpmc_cas_u64_desired _desired = {" ++ exprStr desired ++ "};"] ++
    formatCall 8 head ["&queue->" ++ hintStr which, "_expected", "_desired", ordStr ord] ");" ++
    ["}"]

/-- Render one operation as the exact statement text consumed by clang-format.
    The `loadCell` temporary is `const`, and a `casHint` whose result no later
    instruction reads is discarded with a `void` cast instead of being assigned
    to a dead register.  The 16-byte cell CAS takes named typed expected,
    desired, success-order, and failure-order wrappers, so no generated call
    pairs two adjacent same-typed scalars.  None of these rewrites changes the
    call, its memory order, or its instruction sequence. -/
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
    ["{",
        "  const mpmc_cas_cell_expected _expected = {" ++ exprStr em ++ ", " ++ exprStr ep ++ "};",
        "  const mpmc_cas_cell_desired _desired = {" ++ exprStr dm ++ ", " ++ exprStr dp ++ "};",
        "  const mpmc_cas_cell_success_order _success_order = {" ++ ordStr okOrd ++ "};",
        "  const mpmc_cas_cell_failure_order _failure_order = {" ++ ordStr failOrd ++ "};"] ++
      formatCall 8 ("  reg" ++ toString r ++ " = mpmc_cas_cell(")
        ["&mpmc_slots(queue)[" ++ exprStr slot ++ "].value", "_expected", "_desired",
          "_success_order", "_failure_order"]
        ");" ++
      ["}"]
  | .loadHint r which ord =>
    ["reg" ++ toString r ++ " = mpmc_load_u64(&queue->" ++ hintStr which ++ ", " ++ ordStr ord ++
        ");"]
  | .casHint r which expected desired ord =>
    casHintLines (!readsAfter.contains r) r which expected desired ord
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

/-- Registers written by an operation. -/
def opWrites : Op → List Nat
  | .set r _ => [r]
  | .loadCell marker payload _ _ => [marker, payload]
  | .casCell r _ _ _ _ _ _ _ => [r]
  | .loadHint r _ _ => [r]
  | .casHint r _ _ _ _ => [r]
  | .storeOut _ _ => []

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
    set of registers read later in the same block, including its terminator,
    plus the registers live at the block's exit. -/
def opBlockLines (ops : List Op) (term : Term) (liveOut : List Nat) : List String :=
  let rec go (remaining : List Op) (readsAfter : List Nat) (lines : List String) : List String :=
    match remaining with
    | [] => lines
    | op :: rest => go rest (opReads op ++ readsAfter) (opLines readsAfter op ++ lines)
  go ops.reverse (termReads term ++ liveOut) []

def blockLines (i : Nat) (b : Block) (liveOut : List Nat) : List String :=
  let label := "    case UINT64_C(" ++ toString i ++ "):"
  let body := opBlockLines b.ops b.term liveOut ++ termLines b.term
  [label] ++ body.map (fun line => "      " ++ line)

def blockStr (i : Nat) (b : Block) (liveOut : List Nat) : String :=
  String.intercalate "\n" (blockLines i b liveOut)

/-- Successor blocks of a terminator.  A `ret` or `trap` has no successor. -/
def termSuccessors : Term → List Nat
  | .goto b => [b]
  | .branch _ t f => [t, f]
  | .ret _ => []
  | .trap => []

/-- Canonical representation of a register set: sorted by register index and
    duplicate-free, so fixed-point iteration can compare successive sets. -/
def normalizeRegs (regCount : Nat) (regs : List Nat) : List Nat :=
  (List.range regCount).filter (fun r => regs.contains r)

/-- Upward-exposed reads and all writes of one block.  A read before the
    block's first write of that register is a use; a read after a write in the
    same block is covered by the write. -/
def blockUseDefs (b : Block) : List Nat × List Nat :=
  let rec go (remaining : List Op) (used written : List Nat) : List Nat × List Nat :=
    match remaining with
    | [] => (used, written)
    | op :: rest =>
      let reads := (opReads op).filter (fun r => !(written.contains r))
      go rest (used ++ reads) (written ++ opWrites op)
  let (used, written) := go b.ops [] []
  let termUsed := (termReads b.term).filter (fun r => !(written.contains r))
  (used ++ termUsed, written)

/-- Registers live on entry to one block, given the live-out set of every
    block. -/
def liveInFor (p : Program) (liveOuts : List (List Nat)) (i : Nat) : List Nat :=
  match p.blocks[i]? with
  | none => []
  | some b =>
    let (used, written) := blockUseDefs b
    let liveOut := liveOuts[i]?.getD []
    normalizeRegs p.regCount (used ++ liveOut.filter (fun r => !(written.contains r)))

/-- One backward-liveness iteration: each block's live-out set is the union of
    its successors' live-in sets. -/
def nextLiveOuts (p : Program) (liveOuts : List (List Nat)) : List (List Nat) :=
  (List.range p.blocks.length).map
    (fun i =>
      let successors :=
        match p.blocks[i]? with
        | some b => termSuccessors b.term
        | none => []
      normalizeRegs p.regCount (successors.flatMap (fun j => liveInFor p liveOuts j)))

/-- Least fixed point of cross-block register liveness.  The interpreter keeps
    every register across block edges, so a `casHint` result is dead only when
    neither the rest of its block nor any successor path reads it before an
    overwrite. -/
def liveOutSets (p : Program) : List (List Nat) :=
  let rec iterate (fuel : Nat) (liveOuts : List (List Nat)) : List (List Nat) :=
    match fuel with
    | 0 => liveOuts
    | fuel + 1 =>
      let next := nextLiveOuts p liveOuts
      if next = liveOuts then next else iterate fuel next
  iterate (p.blocks.length + 1) (List.replicate p.blocks.length ([] : List Nat))

/-- Render the unannotated signature lines of one program.  The parameter
    lines are the clang-format shape left after the generator's line-local
    annotations are removed; `signatureLines` is the exact algorithm text that
    `kernelText` digests. -/
def signatureLines (p : Program) : List String :=
  let valueParam := if p.params.contains .value then ["uint64_t value"] else []
  let outParams := (List.range p.outCount).map (fun i => "uint64_t *out" ++ toString i)
  let params :=
    ["struct mpmc_queue *queue", "uint64_t capacity", "uint64_t mask", "uint64_t limit"] ++
      valueParam ++
      outParams
  let rest := params.drop 1
  let queueLine := "    " ++ params.head! ++ (if rest.isEmpty then ") {" else ",")
  let packed := if rest.isEmpty then [] else formatCall 0 "    " rest ") {"
  ("static inline uint64_t " ++ p.name ++ "(") :: queueLine :: packed

/-- Render one program from already chosen signature lines.  The body text is
    shared by the digested algorithm and the annotated shipped header. -/
def programStrFromSignature (signature : List String) (p : Program) : String :=
  let regs :=
    String.intercalate "\n"
      ((List.range p.regCount).map (fun i => "  uint64_t reg" ++ toString i ++ " = 0;"))
  let liveOuts := liveOutSets p
  let blocks :=
    String.intercalate "\n"
      ((List.range p.blocks.length).map
        (fun i =>
          match p.blocks[i]? with
          | some b => blockStr i b (liveOuts[i]?.getD [])
          | none => ""))
  String.intercalate "\n" signature ++ "\n" ++ regs ++ "\n  uint64_t state = UINT64_C(" ++
    toString p.entry ++
    ");\n" ++
    "  for (;;) {\n" ++
    "    switch (state) {\n" ++
    blocks ++
    "\n    default:\n      __builtin_trap();\n    }\n  }\n}"

/-- The digested algorithm text: unannotated signature lines and body. -/
def programStr (p : Program) : String :=
  programStrFromSignature (signatureLines p) p

/-- Synthetic control: the defining block never reads the `casHint` result, but
    a successor block does, so the rendered text must keep the assignment.
    Dropping it would lose the success/failure bit that the interpreter keeps
    across the block edge. -/
def crossBlockReadProgram : Program :=
  { name := "mpmc_cross_block_read"
    params := []
    regCount := 1
    outCount := 0
    entry := 0
    blocks :=
      [{  ops := [.casHint 0 .write (.lit 0) (.lit 1) .relaxed]
          term := .goto 1 },
        { ops := [.set 0 (.add (.var 0) (.lit 1))]
          term := .ret (.var 0) }] }

/-- Synthetic control: the result is never read in the block or on any
    successor path, so the assignment remains removable. -/
def deadCasProgram : Program :=
  { name := "mpmc_dead_cas"
    params := []
    regCount := 1
    outCount := 0
    entry := 0
    blocks :=
      [{  ops := [.casHint 0 .write (.lit 0) (.lit 1) .relaxed]
          term := .ret (.lit 0) }] }

-- Cross-block liveness control: the successor reads `reg0`, so the CAS result
-- is assigned rather than discarded.
#guard ((programStr crossBlockReadProgram).splitOn "reg0 = mpmc_cas_u64").length == 2

#guard ((programStr crossBlockReadProgram).splitOn "(void)mpmc_cas_u64").length == 1

-- Same-block deadness control: with no read in the block or any successor,
-- the existing `(void)` discard still applies.
#guard ((programStr deadCasProgram).splitOn "(void)mpmc_cas_u64").length == 2

#guard ((programStr deadCasProgram).splitOn "reg0 = mpmc_cas_u64").length == 1

-- The expected and desired operands are distinct typed wrappers, including in
-- the dead-result path, so the generated call cannot transpose two scalars.
#guard ((programStr crossBlockReadProgram).splitOn "mpmc_cas_u64_expected _expected").length == 2

#guard ((programStr crossBlockReadProgram).splitOn "mpmc_cas_u64_desired _desired").length == 2

#guard ((programStr deadCasProgram).splitOn "mpmc_cas_u64_expected _expected").length == 2

#guard ((programStr deadCasProgram).splitOn "mpmc_cas_u64_desired _desired").length == 2

-- The 16-byte cell CAS takes distinct typed wrappers for its expected, desired,
-- and both memory-order operands.  Each shipped program carries one cell CAS,
-- so the typed order locals and their call-site uses are pinned per program.
#guard ((programStr pushProgram).splitOn "mpmc_cas_cell_success_order _success_order").length == 2

#guard ((programStr pushProgram).splitOn "mpmc_cas_cell_failure_order _failure_order").length == 2

#guard ((programStr popProgram).splitOn "mpmc_cas_cell_success_order _success_order").length == 2

#guard ((programStr popProgram).splitOn "mpmc_cas_cell_failure_order _failure_order").length == 2

#guard ((programStr pushProgram).splitOn "_success_order, _failure_order);").length == 2

#guard ((programStr popProgram).splitOn "_success_order, _failure_order);").length == 2

/-- The generated kernel entry points keep the fixed shared-memory ABI
    parameter order, so C's swappable-parameter warning is expected on the
    packed parameter line.  The anonymous-namespace and trailing-return-type
    rewrites are C++-only and cannot apply to the shared C11 header, so each
    entry point carries one line-local annotation for those two checks. -/
def entryPointAnnotation : String :=
  "// NOLINTNEXTLINE(misc-use-anonymous-namespace, modernize-use-trailing-return-type): C++-only rewrites cannot apply to the shared C11 header"

/-- Line-local annotation for the fixed ABI parameter order.  It names only
    the swappable-parameter check, so no other diagnostic is suppressed. -/
def swappableAnnotation : String :=
  "    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): fixed shared-memory ABI parameter order"

/-- Insert the two generator-owned annotations at their exact reporting lines:
    the entry-point line and the packed parameter line. -/
def annotatedSignatureLines (p : Program) : List String :=
  let lines := signatureLines p
  match lines with
  | header :: queueLine :: packed =>
    if packed.isEmpty then entryPointAnnotation :: header :: queueLine :: []
    else entryPointAnnotation :: header :: queueLine :: swappableAnnotation :: packed
  | _ => entryPointAnnotation :: lines

/-- The annotated shipped form of one program. -/
def programStrAnnotated (p : Program) : String :=
  programStrFromSignature (annotatedSignatureLines p) p

/-- The exact algorithm text covered by the digest: both programs in emission
    order, with no generator-owned annotation or header text. -/
def kernelText : String :=
  programStr pushProgram ++ "\n\n" ++ programStr popProgram

/-- The generator-owned body of the shipped include: both programs in emission
    order, each carrying the reviewed line-local annotations.  `render` emits
    exactly this text between the digest define and the include guard. -/
def kernelBody : String :=
  programStrAnnotated pushProgram ++ "\n\n" ++ programStrAnnotated popProgram

/-- Remove exactly the generator-owned annotation lines.  This mirrors the
    stripped-header audit in `tools/check_ci_guards.py`, but at build time it
    ties the rendered body to the digested algorithm text. -/
def stripEntryPointSuppressions (text : String) : String :=
  String.intercalate "\n" <|
    (text.splitOn "\n").filter
      (fun line => line != entryPointAnnotation && line != swappableAnnotation)

-- The shipped renderer owns no algorithm text beyond `kernelText`: stripping
-- only the reviewed annotation lines yields exactly the digested programs.
#guard stripEntryPointSuppressions kernelBody == kernelText

#guard stripEntryPointSuppressions (programStrAnnotated pushProgram) == programStr pushProgram

#guard stripEntryPointSuppressions (programStrAnnotated popProgram) == programStr popProgram

-- Exactly one entry-point annotation and one swappable-parameter annotation
-- occur for each program, and the digested text contains neither.
#guard ((programStrAnnotated pushProgram).splitOn entryPointAnnotation).length == 2

#guard ((programStrAnnotated popProgram).splitOn entryPointAnnotation).length == 2

#guard ((programStrAnnotated pushProgram).splitOn swappableAnnotation).length == 2

#guard ((programStrAnnotated popProgram).splitOn swappableAnnotation).length == 2

#guard (kernelText.splitOn entryPointAnnotation).length == 1

#guard (kernelText.splitOn swappableAnnotation).length == 1

-- The stripper removes only the two generator-owned lines; an unrelated
-- NOLINT survives, so the filter cannot hide arbitrary suppressions.
#guard
  stripEntryPointSuppressions "// NOLINTNEXTLINE(other-check): keep" ==
    "// NOLINTNEXTLINE(other-check): keep"

-- Negative control: a renderer edit that adds text not represented in the
-- digested programs changes the stripped body, so the guard above would fail.
#guard stripEntryPointSuppressions (kernelBody ++ "\n// unrepresented edit") != kernelText

/-- FNV-1a 64 over the exact generated algorithm text.  This is the
    generated-file integrity digest: it changes with any generated-text change
    and is emitted in `kernel.inc`, but it is not an input to the live-channel
    ABI hash.  The review-only entry-point annotation lines inserted by
    `render` are outside `kernelText`; `kernelBody` is proven to strip back to
    `kernelText`, and the generated-file guard independently strips exactly
    those lines before auditing the C. -/
def kernelDigest : Nat :=
  let mask := 18446744073709551615
  kernelText.toList.foldl (fun h c => ((h ^^^ c.toNat) * 1099511628211) &&& mask)
    14695981039346656037

/-- Reviewed live-channel compatibility digest.  Base commit `550eb53` emitted
    `3337966274801312337` as `MPMC_GENERATED_KERNEL_DIGEST`; the head rendered
    text hashes to `kernelDigest` above.  The change between those commits was
    generated-text formatting and analysis cleanup, not kernel semantics or
    layout inputs, so the live-channel fingerprint stays pinned to the
    reviewed base value.  Change this constant only with a reviewed
    kernel-semantic/ABI change; `MPMC_GENERATED_KERNEL_DIGEST` is not an ABI
    input. -/
def kernelAbiDigest : Nat :=
  3337966274801312337

def banner : String :=
  "/* Generated by `lake exe mpmc-codegen` from Mpmc/Kernel.lean.\n" ++
    "   Do not edit by hand; regenerate and commit. */\n\n"

def digestDefine : String :=
  "#define MPMC_GENERATED_KERNEL_DIGEST UINT64_C(" ++ toString kernelDigest ++ ")\n\n"

def abiDigestDefine : String :=
  "#define MPMC_GENERATED_KERNEL_ABI_DIGEST UINT64_C(" ++ toString kernelAbiDigest ++ ")\n\n"

/-- Every byte `render` emits before the digested kernel body: the license
    header, the include guard, the generation banner, and the generated-file
    integrity digest.  Keeping this a literal constant makes the whole output
    composition a fixed prefix followed by `kernelBody` and a fixed suffix. -/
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

/-- Independent transcription of the reviewed prefix template.  `headerPrefix`
    and this literal are written separately, so a same-line mutation in either
    copy is visible to the equality guard below; comparing `headerPrefix` with
    a definition built from itself would not be.  The digest define's macro
    spelling, delimiters, and trailing text are pinned independently here; only
    the digest value is shared. -/
def expectedHeaderPrefix : String :=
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
    "/* Generated by `lake exe mpmc-codegen` from Mpmc/Kernel.lean.\n" ++
    "   Do not edit by hand; regenerate and commit. */\n\n" ++
    "#define MPMC_GENERATED_KERNEL_DIGEST UINT64_C(" ++
    toString kernelDigest ++
    ")\n\n"

/-- Every byte `render` emits after the digested kernel body: the compatibility
    ABI digest and the include-guard close.  The compatibility define follows
    the body so the generated body's line numbers stay stable for the reviewed
    diagnostic audit; preprocessor order does not affect its use. -/
def footerSuffix : String :=
  "\n" ++ abiDigestDefine ++ "#endif /* MPMC_DETAIL_KERNEL_INC */\n"

/-- Independent transcription of the reviewed suffix template, written
    separately from `footerSuffix` for the same reason as the prefix. -/
def expectedFooterSuffix : String :=
  "\n#define MPMC_GENERATED_KERNEL_ABI_DIGEST UINT64_C(3337966274801312337)\n\n" ++
    "#endif /* MPMC_DETAIL_KERNEL_INC */\n"

def render : String :=
  headerPrefix ++ kernelBody ++ footerSuffix

-- The full output is exactly the fixed header prefix, the verified kernel body
-- and the fixed footer suffix.  Text added directly to `render` outside
-- `kernelBody` (between the digest define and the body, or before the
-- include-guard close) breaks this equality.  The body-only guards above prove
-- that the body itself carries exactly the digested algorithm text.
#guard render == headerPrefix ++ kernelBody ++ footerSuffix

-- The prefix matches its independent template exactly, so a same-line change
-- to any copied byte fails rather than being compared with itself.
#guard headerPrefix == expectedHeaderPrefix

-- The suffix likewise matches an independent template, so the compatibility
-- digest literal cannot drift unnoticed.
#guard footerSuffix == expectedFooterSuffix

-- The full render also matches the independent templates, covering the
-- composition as well as the two literals.
#guard render == expectedHeaderPrefix ++ kernelBody ++ expectedFooterSuffix

-- The prefix ends at the integrity digest define, so nothing can sit between
-- the digest input and the kernel body it describes.
#guard headerPrefix.endsWith digestDefine

#guard footerSuffix.endsWith "#endif /* MPMC_DETAIL_KERNEL_INC */\n"

-- The prefix and suffix have fixed line counts, so a line inserted anywhere in
-- either literal (including before the include guard) is rejected as well.
#guard (headerPrefix.splitOn "\n").length == 19

#guard (footerSuffix.splitOn "\n").length == 5

-- The body occurs exactly once in the full render, so the composition cannot
-- repeat, split or relocate it.
#guard (render.splitOn kernelBody).length == 2

-- Negative controls: an extra line outside the body, either appended before
-- the include-guard close or inserted after the digest define, changes the
-- full rendered text, so the composition guard above would fail.
#guard headerPrefix ++ kernelBody ++ "\n// unrepresented edit" ++ footerSuffix != render

#guard headerPrefix ++ "\n// unrepresented edit" ++ kernelBody ++ footerSuffix != render

-- Negative control for the independent templates: a same-line mutation of a
-- copied prefix or suffix line fails both the template equality and the full
-- render.
#guard (headerPrefix.replace "Copyright (c) 2026" "Copyright (c) 2027") != expectedHeaderPrefix

#guard
  (headerPrefix.replace "Copyright (c) 2026" "Copyright (c) 2027") ++ kernelBody ++
      expectedFooterSuffix !=
    render

#guard headerPrefix != (expectedHeaderPrefix.replace "Copyright (c) 2026" "Copyright (c) 2027")

#guard (footerSuffix.replace "ABI_DIGEST" "DIGEST") != expectedFooterSuffix

#guard expectedHeaderPrefix ++ kernelBody ++ (footerSuffix.replace "ABI_DIGEST" "DIGEST") != render

/-- Write the generated include.  The `mpmc-codegen` executable entry point is
    a separate root module so this renderer can also be imported by the
    executable test target without declaring a second `main`. -/
def writeGeneratedInclude : IO Unit := do
  IO.FS.createDirAll "bindings/c/include"
  IO.FS.writeFile "bindings/c/include/mpmc/detail/kernel.inc" Mpmc.Codegen.render
  IO.println "wrote bindings/c/include/mpmc/detail/kernel.inc"

end Mpmc.Codegen
