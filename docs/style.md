<!--
SPDX-FileCopyrightText: 2026 Mohammad Mahdi Abdollahpour
SPDX-License-Identifier: CPAL-1.0
-->

# Documentation style

These rules keep the documentation scannable and consistent. Apply them when
you add or rewrite any page, and link the page from [`index.md`](index.md).

## Structure

- One H1 per file, matching the file's subject.
- Follow the H1 with a one-sentence purpose: what the page answers.
- Use H2 sections for the main steps or topics and H3 only for details under
  one H2.
- Lead with the answer or the command. Do not open with background.
- Keep one authoritative page per fact and link to it instead of repeating it.
- Add every new page to the [documentation index](index.md).

## Paragraphs and lists

- One idea per paragraph, at most three sentences.
- Prefer bullets for independent facts and numbered lists for ordered steps.
- Use tables for parallel facts: rules, limits, status mappings, options, and
  before/after comparisons.
- Avoid walls of text. If a paragraph grows past three sentences, split it or
  convert it to a list.
- Keep prose lines at or below 120 columns.

## Commands and code

- Put every runnable command in a fenced block with the `sh` language tag.
- Show the exact command, including working directory assumptions.
- Keep commands copy-pasteable; do not abbreviate flags with `...`.
- Use inline code for identifiers, flags, file names, targets, environment
  variables, and measured values.

## Benchmarks

Every benchmark page or section states both sides of the claim:

- **What it measures**: the operations, phases, and artifacts included.
- **What it does not measure**: what is excluded, sampled, trusted, or
  machine-specific.

Also record the exact command, the inputs and environment variables, the
output or artifacts, and the caveats needed to compare runs. Never present a
benchmark as a correctness or proof claim.

## Links and terminology

- Use relative links between repository pages; check that every target exists.
- Link the first mention of a concept to its canonical page.
- Use "queue" for the in-process FIFO and "channel" for shared memory.
- Do not write "verified" without a qualifier; link the
  [verification boundary](concepts/verification-boundary.md) instead.
- Prefer "proved in the Lean model", "checked by CBMC under these bounds", or
  "tested" over a bare "verified".

## Licensing and checks

- Keep the SPDX copyright and license header (2026 Mohammad Mahdi
  Abdollahpour, CPAL-1.0) in every file.
- Run `python3 tools/check_docs.py` after adding a page or changing a link; it
  checks reachability from the index, one H1 per page, local links and images,
  and paragraph length. `--selftest` exercises the checker itself.
- Run `tools/quality.sh` before submitting; it checks Prettier, Markdownlint,
  local links and anchors, page structure, and REUSE licensing.
