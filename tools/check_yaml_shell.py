#!/usr/bin/env python3
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
"""Check every GitHub Actions inline shell script with ShellCheck and shfmt.

Actionlint's ShellCheck integration covers the ``run:`` steps of workflow
files, but it does not parse composite actions, and no gate formats either
kind of inline script.  This checker parses every tracked workflow and
composite-action definition, extracts each ``run`` scalar (inline, literal
block, or folded block), replaces ``${{ ... }}`` expressions with a plain
placeholder so the shell tools see syntactically valid input, and applies the
same ``shellcheck -x`` and ``shfmt -d -i 2 -ci`` checks that standalone shell
files receive.  Extracted scripts are written to a temporary directory; the
repository is never modified.

The checker fails closed on unreadable or malformed YAML, a workflow or
composite action that yields no ``run`` script, a ``run`` step that is not a
string, an unsupported step or ``defaults.run`` shell (only bash is accepted),
a ``run`` script that consists only of GitHub expressions, an unterminated
expression, or a missing ShellCheck/shfmt executable.  A closing ``}}`` counts
only outside a single-quoted expression string, so a quoted ``}}`` cannot end
masking early and hide a dynamic script.  Non-composite action definitions have
no inline shell and are ignored.  ``--selftest`` exercises extraction, default
shells, expression masking, fully dynamic rejection, the shell policy, and the
analyzer pipeline with in-memory fixtures, temporary fake analyzers, and git
enumeration; it never invokes the real ShellCheck or shfmt.  PyYAML is part of
the hash-locked quality environment through the
pinned yamllint and reuse dependencies, so the gate does not add an unhashed
runtime dependency.
"""

from __future__ import annotations

import argparse
import contextlib
import io
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path
from typing import TYPE_CHECKING, cast

import yaml  # type: ignore[import-untyped]  # PyYAML ships no type information

if TYPE_CHECKING:
    from collections.abc import Callable

ROOT = Path(__file__).resolve().parents[1]
WORKFLOW_PREFIX = ".github/workflows/"
ACTION_PREFIX = ".github/actions/"
YAML_SUFFIXES = (".yml", ".yaml")
ACTION_BASENAMES = ("action.yml", "action.yaml")
REQUIRED_INPUTS = (
    ".github/actions/install-bazelisk/action.yml",
    ".github/workflows/ci.yml",
    ".github/workflows/codeql.yml",
    ".github/workflows/macos.yml",
    ".github/workflows/quality.yml",
    ".github/workflows/release.yml",
)
BASH = "bash"
EXPRESSION_START = "${{"
EXPRESSION_END = "}}"
PLACEHOLDER = "__MPMC_GITHUB_EXPRESSION_{index}__"
# Must match PLACEHOLDER; the self-test asserts the two stay in sync.
PLACEHOLDER_TOKEN = re.compile(r"__MPMC_GITHUB_EXPRESSION_\d+__")
SHELL_WORD = re.compile(r"[A-Za-z0-9_./-]+")


class ShellError(ValueError):
    """An inline GitHub Actions shell input is malformed or cannot be checked."""


@dataclass(frozen=True)
class ShellStep:
    """One inline ``run`` script and the context that produced it."""

    path: str
    job: str
    step: str
    script: str

    @property
    def context(self) -> str:
        """Return the file, job, and step context for a diagnostic."""
        return f'{self.path} (job "{self.job}", step "{self.step}")'


def _as_mapping(value: object, label: str) -> dict[str, object]:
    """Return one mapping with string keys or fail closed."""
    if not isinstance(value, dict):
        msg = f"{label} must be a mapping"
        raise ShellError(msg)
    result: dict[str, object] = {}
    for key, item in value.items():
        if not isinstance(key, str):
            # YAML 1.1 parsers resolve an unquoted ``on:`` workflow trigger to
            # a boolean key; only the mapping entries this checker reads have
            # string keys, so unrelated non-string keys are ignored.
            continue
        result[key] = item
    return result


def _as_sequence(value: object, label: str) -> list[object]:
    """Return one sequence or fail closed."""
    if not isinstance(value, list):
        msg = f"{label} must be a sequence"
        raise ShellError(msg)
    return value


def _step_name(step: dict[str, object], index: int) -> str:
    """Return a step name for diagnostics."""
    name = step.get("name")
    if isinstance(name, str) and name:
        return name
    return f"<step {index}>"


def _require_bash_shell(value: object, label: str) -> str:
    """Require one declared shell to select bash and return it."""
    if not isinstance(value, str) or not value:
        msg = f"{label} has a malformed shell"
        raise ShellError(msg)
    try:
        words = shlex.split(value)
    except ValueError as error:
        msg = f"{label} has an unparsable shell: {error}"
        raise ShellError(msg) from error
    if not words or words[0] != BASH:
        msg = (
            f"{label} has unsupported shell {value!r}; "
            "this checker covers bash inline scripts"
        )
        raise ShellError(msg)
    return value


def _step_shell(step: dict[str, object], path: str) -> None:
    """Require the supported bash shell, accepting GitHub's argument form."""
    value = step.get("shell")
    if value is None:
        return
    _require_bash_shell(value, f"{path}: a run step")


def _require_bash_default_shell(
    container: dict[str, object], path: str, scope: str
) -> None:
    """Reject a workflow or job ``defaults.run.shell`` that is not bash."""
    defaults = container.get("defaults")
    if defaults is None:
        return
    label = f"{path}: {scope} defaults"
    run = _as_mapping(defaults, label).get("run")
    if run is None:
        return
    shell_label = f"{label}.run"
    value = _as_mapping(run, shell_label).get("shell")
    if value is not None:
        _require_bash_shell(value, shell_label)


def _run_text(step: dict[str, object], path: str, index: int) -> str | None:
    """Return one step's run scalar, rejecting a non-string value."""
    if "run" not in step:
        return None
    value = step["run"]
    if not isinstance(value, str):
        msg = f"{path}: step {index} has a non-string run value"
        raise ShellError(msg)
    _step_shell(step, path)
    return value


def workflow_steps(path: str, document: object) -> list[ShellStep]:
    """Extract every ``run`` step from one workflow document."""
    root = _as_mapping(document, path)
    _require_bash_default_shell(root, path, "workflow")
    jobs = _as_mapping(root.get("jobs"), f"{path} jobs")
    steps: list[ShellStep] = []
    for job_name, job_value in jobs.items():
        job = _as_mapping(job_value, f'{path} job "{job_name}"')
        _require_bash_default_shell(job, path, f'job "{job_name}"')
        if "steps" not in job:
            continue
        for index, step_value in enumerate(
            _as_sequence(job["steps"], f'{path} job "{job_name}" steps'), start=1
        ):
            step = _as_mapping(step_value, f'{path} job "{job_name}" step {index}')
            script = _run_text(step, path, index)
            if script is None:
                continue
            steps.append(
                ShellStep(
                    path=path,
                    job=job_name,
                    step=_step_name(step, index),
                    script=script,
                )
            )
    return steps


def is_composite_action(path: str, document: object) -> bool:
    """Return whether one tracked action uses the composite runner."""
    root = _as_mapping(document, path)
    runs = _as_mapping(root.get("runs"), f"{path} runs")
    return runs.get("using") == "composite"


def action_steps(path: str, document: object) -> list[ShellStep]:
    """Extract every ``run`` step from one composite-action document."""
    if not is_composite_action(path, document):
        return []
    root = _as_mapping(document, path)
    runs = _as_mapping(root.get("runs"), f"{path} runs")
    steps: list[ShellStep] = []
    for index, step_value in enumerate(
        _as_sequence(runs.get("steps"), f"{path} runs.steps"), start=1
    ):
        step = _as_mapping(step_value, f"{path} step {index}")
        script = _run_text(step, path, index)
        if script is None:
            continue
        steps.append(
            ShellStep(
                path=path,
                job="composite action",
                step=_step_name(step, index),
                script=script,
            )
        )
    return steps


def _read_yaml(path: Path) -> object:
    """Read and parse one tracked YAML document, failing closed."""
    try:
        text = path.read_text(encoding="utf-8")
    except OSError as error:
        msg = f"cannot read {path}: {error}"
        raise ShellError(msg) from error
    try:
        return cast("object", yaml.safe_load(text))
    except yaml.YAMLError as error:
        msg = f"cannot parse {path}: {error}"
        raise ShellError(msg) from error


def _expression_end(script: str, start: int) -> int:
    """Return the index one past one GitHub expression's closing delimiter.

    GitHub expression strings are single quoted, and a literal quote inside one
    is written as two adjacent quotes.  A ``}}`` inside such a string is part of
    the expression, so masking must track the string state instead of taking
    the first closing delimiter it sees.
    """
    index = start + len(EXPRESSION_START)
    inside_string = False
    while index < len(script):
        character = script[index]
        if inside_string:
            if character != "'":
                index += 1
                continue
            if script.startswith("''", index):
                index += 2
                continue
            inside_string = False
            index += 1
            continue
        if character == "'":
            inside_string = True
            index += 1
            continue
        if script.startswith(EXPRESSION_END, index):
            return index + len(EXPRESSION_END)
        index += 1
    msg = f"unterminated GitHub expression starting at character {start}"
    raise ShellError(msg)


def _mask_expressions(script: str) -> tuple[str, tuple[str, ...]]:
    """Replace GitHub expressions with distinct plain-shell placeholders."""
    originals: list[str] = []
    masked: list[str] = []
    cursor = 0
    while True:
        start = script.find(EXPRESSION_START, cursor)
        if start < 0:
            masked.append(script[cursor:])
            break
        end = _expression_end(script, start)
        masked.append(script[cursor:start])
        masked.append(PLACEHOLDER.format(index=len(originals)))
        originals.append(script[start:end])
        cursor = end
    result = "".join(masked)
    for index in range(len(originals)):
        placeholder = PLACEHOLDER.format(index=index)
        if placeholder not in result:
            msg = f"expression placeholder {index} disappeared while masking"
            raise ShellError(msg)
    return result, tuple(originals)


def _has_static_shell_word(masked: str) -> bool:
    """Return whether one masked script keeps a static command word.

    A word inside a comment does not count: a ``run`` script whose only
    remaining content is a comment would leave the shell tools checking an
    inert line while the real command stayed hidden in an expression.
    """
    for line in masked.splitlines():
        stripped = line.strip()
        if not stripped or stripped.startswith("#"):
            continue
        head = stripped.split(" #", 1)[0]
        for word in SHELL_WORD.findall(PLACEHOLDER_TOKEN.sub(" ", head)):
            if any(character.isalnum() for character in word):
                return True
    return False


def _require_static_script(step: ShellStep, masked: str) -> None:
    """Reject a ``run`` script whose shell content is entirely expressions."""
    if _has_static_shell_word(masked):
        return
    msg = (
        f"{step.context}: the run script is entirely composed of GitHub "
        "expressions; the inline shell gate requires a static script"
    )
    raise ShellError(msg)


def _restore_expressions(text: str, originals: tuple[str, ...]) -> str:
    """Restore masked GitHub expressions in one tool diagnostic."""
    for index, original in enumerate(originals):
        placeholder = PLACEHOLDER.format(index=index)
        if placeholder in text:
            text = text.replace(placeholder, original)
    return text


def _run_tool(command: list[str], *, stdin: str | None = None) -> tuple[int, str]:
    """Run one fixed analyzer command and return its status and output."""
    try:
        result = subprocess.run(  # noqa: S603 - fixed analyzer command
            command,
            check=False,
            capture_output=True,
            text=True,
            input=stdin,
        )
    except OSError as error:
        msg = f"cannot run {command[0]}: {error}"
        raise ShellError(msg) from error
    return result.returncode, result.stdout + result.stderr


def _script_path(directory: Path, step: ShellStep, index: int) -> Path:
    """Return a diagnostic-friendly temporary path for one extracted script."""
    safe = re.sub(r"[^A-Za-z0-9_.-]+", "_", step.path)
    return directory / f"{index:03d}-{safe}.sh"


def check_step(
    step: ShellStep,
    index: int,
    directory: Path,
    shellcheck: str,
    shfmt: str,
) -> list[str]:
    """Check one inline script with ShellCheck and shfmt."""
    masked, originals = _mask_expressions(step.script)
    _require_static_script(step, masked)
    if not masked.endswith("\n"):
        masked += "\n"
    path = _script_path(directory, step, index)
    path.write_text(masked, encoding="utf-8")
    failures: list[str] = []
    status, output = _run_tool([shfmt, "-d", "-i", "2", "-ci", "-ln", BASH, str(path)])
    if status != 0:
        failures.append(
            f"{step.context}: shfmt rejected the inline script\n"
            + _restore_expressions(output, originals)
        )
    status, output = _run_tool(
        [shellcheck, "-x", "-s", BASH, "-P", str(ROOT), str(path)]
    )
    if status != 0:
        failures.append(
            f"{step.context}: ShellCheck rejected the inline script\n"
            + _restore_expressions(output, originals)
        )
    return failures


def tracked_paths() -> list[str]:
    """Return every tracked repository path, failing closed."""
    try:
        result = subprocess.run(
            ["git", "ls-files", "-z"],  # noqa: S607 - git is resolved from PATH
            cwd=ROOT,
            check=False,
            capture_output=True,
        )
    except OSError as error:
        msg = f"cannot run git: {error}"
        raise ShellError(msg) from error
    if result.returncode != 0:
        detail = result.stderr.decode("utf-8", errors="replace").strip()
        msg = f"git ls-files failed ({result.returncode}): {detail}"
        raise ShellError(msg)
    names = result.stdout.decode("utf-8").split("\0")
    return [name for name in names if name]


def _workflow_input(path: str) -> bool:
    """Return whether one path is a tracked workflow definition."""
    return path.startswith(WORKFLOW_PREFIX) and path.endswith(YAML_SUFFIXES)


def _action_input(path: str) -> bool:
    """Return whether one path is a tracked composite-action definition."""
    return (
        path.startswith(ACTION_PREFIX) and path.rsplit("/", 1)[-1] in ACTION_BASENAMES
    )


def check_paths(paths: list[str], shellcheck: str, shfmt: str) -> list[str]:
    """Extract and check every inline shell script in ``paths``."""
    steps: list[ShellStep] = []
    for name in paths:
        document = _read_yaml(ROOT / name)
        if _workflow_input(name):
            extracted = workflow_steps(name, document)
            if not extracted:
                msg = f"workflow {name} yielded no inline shell script"
                raise ShellError(msg)
        elif is_composite_action(name, document):
            extracted = action_steps(name, document)
            if not extracted:
                msg = f"composite action {name} yielded no inline shell script"
                raise ShellError(msg)
        else:
            extracted = []
        steps.extend(extracted)
    if not steps:
        msg = "no inline GitHub Actions shell scripts were extracted"
        raise ShellError(msg)
    failures: list[str] = []
    with tempfile.TemporaryDirectory(prefix="mpmc-yaml-shell.") as directory:
        base = Path(directory)
        for index, step in enumerate(steps):
            failures.extend(check_step(step, index, base, shellcheck, shfmt))
    return failures


def _require(condition: object, message: str) -> None:
    """Raise a shell error when one self-test condition does not hold."""
    if not condition:
        raise ShellError(message)


def _expect_shell_error(action: Callable[[], object], label: str) -> None:
    """Require one self-test action to fail with a shell error."""
    try:
        action()
    except ShellError:
        return
    msg = f"selftest accepted {label}"
    raise ShellError(msg)


def _write_fake_tool(directory: Path, name: str, status: int, output: str) -> str:
    """Write one executable fake analyzer and return its path."""
    tool = directory / name
    lines = ["#!/bin/sh"]
    if output:
        lines.append(f"printf '%s\\n' {shlex.quote(output)}")
    lines.append(f"exit {status}")
    tool.write_text("\n".join(lines) + "\n", encoding="utf-8")
    tool.chmod(0o755)
    return str(tool)


def _selftest_extraction() -> None:
    """Exercise extraction, defaults, and the step/action shell policy."""
    workflow = {
        "jobs": {
            "build": {
                "steps": [
                    {"name": "block", "shell": "bash", "run": "echo one\n"},
                    {"name": "inline", "run": "echo two"},
                    {"uses": "actions/checkout@v4"},
                ]
            }
        }
    }
    extracted = workflow_steps(".github/workflows/selftest.yml", workflow)
    _require(
        [step.script for step in extracted] == ["echo one\n", "echo two"],
        f"workflow extraction returned {extracted!r}",
    )
    _require(extracted[0].step == "block", f"workflow step name is {extracted[0]!r}")

    unnamed = {"jobs": {"build": {"steps": [{"run": "echo unnamed"}]}}}
    unnamed_steps = workflow_steps(".github/workflows/selftest.yml", unnamed)
    _require(
        unnamed_steps[0].step == "<step 1>",
        f"unnamed step is {unnamed_steps[0]!r}",
    )

    skipped = {
        "jobs": {
            "lint": {"runs-on": "ubuntu-24.04"},
            "build": {"steps": [{"run": "echo kept"}]},
        }
    }
    skipped_steps = workflow_steps(".github/workflows/selftest.yml", skipped)
    _require(
        [step.script for step in skipped_steps] == ["echo kept"],
        f"job without steps returned {skipped_steps!r}",
    )

    mapping = _as_mapping({1: "ignored", "kept": "value"}, "fixture")
    _require(mapping == {"kept": "value"}, f"mapping filter returned {mapping!r}")
    _expect_shell_error(lambda: _as_mapping([], "fixture"), "a non-mapping document")
    _expect_shell_error(lambda: _as_sequence("text", "fixture"), "a non-sequence value")

    defaults = {
        "defaults": {"run": {"shell": "bash -e {0}"}},
        "jobs": {
            "build": {
                "defaults": {"run": {"shell": "bash", "working-directory": "src"}},
                "steps": [{"name": "defaulted", "run": "echo default\n"}],
            }
        },
    }
    defaulted = workflow_steps(".github/workflows/selftest.yml", defaults)
    _require(
        [step.script for step in defaulted] == ["echo default\n"],
        f"default-shell extraction returned {defaulted!r}",
    )

    for document in (
        {"defaults": {"run": {}}, "jobs": {"build": {"steps": [{"run": "echo x"}]}}},
        {"jobs": {"build": {"defaults": {}, "steps": [{"run": "echo x"}]}}},
    ):
        tolerant = workflow_steps(".github/workflows/selftest.yml", document)
        _require(
            [step.script for step in tolerant] == ["echo x"],
            f"a defaults block without a shell was rejected: {tolerant!r}",
        )

    action = {
        "runs": {
            "using": "composite",
            "steps": [
                {"uses": "actions/checkout@v4"},
                {"name": "install", "shell": "bash", "run": "echo hi\n"},
            ],
        }
    }
    action_extracted = action_steps(".github/actions/selftest/action.yml", action)
    _require(
        len(action_extracted) == 1,
        f"action extraction returned {action_extracted!r}",
    )
    _require(
        action_extracted[0].job == "composite action",
        f"action context is {action_extracted[0]!r}",
    )

    non_composite = {"runs": {"using": "node20", "main": "index.js"}}
    _require(
        not action_steps(".github/actions/selftest/action.yml", non_composite),
        "a non-composite action was treated as composite",
    )

    rejected = (
        ({"jobs": {"build": {"steps": [{"shell": "pwsh", "run": "echo x"}]}}}, "pwsh"),
        ({"jobs": {"build": {"steps": [{"run": 3}]}}}, "non-string"),
        (
            {"jobs": {"build": {"steps": [{"run": "x", "shell": "bash bad '"}]}}},
            "unquoted shell",
        ),
        (
            {
                "defaults": {"run": {"shell": "pwsh"}},
                "jobs": {"build": {"steps": [{"run": "echo x"}]}},
            },
            "workflow pwsh default shell",
        ),
        (
            {
                "jobs": {
                    "build": {
                        "defaults": {"run": {"shell": "python"}},
                        "steps": [{"run": "echo x"}],
                    }
                }
            },
            "job python default shell",
        ),
        (
            {
                "jobs": {
                    "build": {
                        "defaults": {"run": {"shell": 3}},
                        "steps": [{"run": "echo x"}],
                    }
                }
            },
            "malformed default shell",
        ),
        (
            {
                "jobs": {
                    "build": {
                        "defaults": {"run": {"shell": "bash bad '"}},
                        "steps": [{"run": "echo x"}],
                    }
                }
            },
            "unparsable default shell",
        ),
    )
    for rejected_document, label in rejected:

        def check_rejected(document: object = rejected_document) -> None:
            workflow_steps(".github/workflows/selftest.yml", document)

        _expect_shell_error(check_rejected, label)


def _selftest_expressions() -> None:
    """Exercise expression scanning, masking, and static-script rejection."""
    script = 'echo "${{ matrix.os }}" ${{ inputs.value }}'
    masked, originals = _mask_expressions(script)
    _require("${{" not in masked, f"masking left an expression in {masked!r}")
    _require(
        originals == ("${{ matrix.os }}", "${{ inputs.value }}"),
        f"masking found {originals!r}",
    )
    _require(
        _restore_expressions(masked, originals) == script,
        "expression restoration changed the script",
    )
    _require(
        PLACEHOLDER.format(index=0) not in _restore_expressions(masked, originals),
        "restoration left a placeholder behind",
    )
    _require(
        _restore_expressions("plain", ("${{ matrix.os }}",)) == "plain",
        "restoration changed text without a placeholder",
    )
    _require(
        PLACEHOLDER_TOKEN.fullmatch(PLACEHOLDER.format(index=17)) is not None,
        "the placeholder token pattern does not match the generated placeholder",
    )

    quoted_closure = "${{ inputs.script || '# }} word # fallback' }}"
    quoted_masked, quoted_originals = _mask_expressions(quoted_closure)
    _require(
        quoted_originals == (quoted_closure,),
        f"quoted expression closure was split into {quoted_originals!r}",
    )
    _require(
        quoted_masked == PLACEHOLDER.format(index=0),
        f"quoted expression closure masked to {quoted_masked!r}",
    )
    _require(
        _restore_expressions(quoted_masked, quoted_originals) == quoted_closure,
        "quoted expression restoration changed the script",
    )
    escaped_quote = "${{ inputs.script || 'it''s }} still quoted' }}"
    escaped_masked, escaped_originals = _mask_expressions(escaped_quote)
    _require(
        escaped_originals == (escaped_quote,),
        f"escaped-quote expression was split into {escaped_originals!r}",
    )
    _require(
        escaped_masked == PLACEHOLDER.format(index=0),
        f"escaped-quote expression masked to {escaped_masked!r}",
    )
    _expect_shell_error(
        lambda: _mask_expressions("${{ inputs.script"),
        "an unterminated expression",
    )

    def step(script: str) -> ShellStep:
        return ShellStep(
            path=".github/workflows/selftest.yml",
            job="build",
            step="fixture",
            script=script,
        )

    fully_dynamic = (
        "${{ github.event.inputs.script }}",
        "${{ matrix.command }} && ${{ matrix.other }}",
        "${{ matrix.command }} # run it",
        "\n  ${{ steps.pick.outputs.command }}  \n",
        quoted_closure,
        escaped_quote,
    )
    for script in fully_dynamic:
        fixture = step(script)
        masked, _ = _mask_expressions(fixture.script)

        def check_dynamic(
            step_fixture: ShellStep = fixture, masked_script: str = masked
        ) -> None:
            _require_static_script(step_fixture, masked_script)

        _expect_shell_error(check_dynamic, f"a fully dynamic script {script!r}")
    static_controls = (
        'echo "${{ matrix.os }}"',
        "echo hi # ${{ matrix.os }}",
        "... && echo \"${{ inputs.script || '# }} fallback' }}\"",
    )
    for script in static_controls:
        fixture = step(script)
        masked, _ = _mask_expressions(fixture.script)
        _require_static_script(fixture, masked)

    class _VanishingPlaceholder:
        """Formatter that returns a different token on every call."""

        def __init__(self) -> None:
            self.calls = 0

        def format(self, *, index: int) -> str:
            self.calls += 1
            return f"__VANISHING_{self.calls}_{index}__"

    original_placeholder = globals()["PLACEHOLDER"]
    try:
        globals()["PLACEHOLDER"] = _VanishingPlaceholder()
        _expect_shell_error(
            lambda: _mask_expressions("echo ${{ matrix.os }}"),
            "a vanished expression placeholder",
        )
    finally:
        globals()["PLACEHOLDER"] = original_placeholder


def _selftest_errors() -> None:
    """Exercise unreadable inputs, missing tools, and diagnostic restoration."""
    unmet = False
    _expect_shell_error(
        lambda: _require(unmet, "fixture requirement"),
        "an unmet requirement",
    )
    _expect_shell_error(
        lambda: _expect_shell_error(lambda: None, "a no-op"),
        "the error-expectation helper",
    )
    with tempfile.TemporaryDirectory(prefix="mpmc-yaml-selftest.") as directory:
        base = Path(directory)
        valid = base / "valid.yml"
        valid.write_text("jobs: {}\n", encoding="utf-8")
        document = _read_yaml(valid)
        _require(document == {"jobs": {}}, f"valid YAML read {document!r}")
        _expect_shell_error(
            lambda: _read_yaml(base / "missing.yml"),
            "an unreadable YAML file",
        )
        malformed = base / "malformed.yml"
        malformed.write_text("jobs: [\n", encoding="utf-8")
        _expect_shell_error(lambda: _read_yaml(malformed), "malformed YAML")

        status, output = _run_tool(
            [
                sys.executable,
                "-c",
                "import sys; print('out'); print('err', file=sys.stderr)",
            ]
        )
        _require(
            (status, output) == (0, "out\nerr\n"),
            f"analyzer run returned {(status, output)!r}",
        )
        _expect_shell_error(
            lambda: _run_tool([str(base / "missing-tool")]),
            "a missing analyzer",
        )

        fixture = ShellStep(
            path=".github/workflows/a b.yml",
            job="build",
            step="fixture",
            script="echo x",
        )
        script_path = _script_path(base, fixture, 3)
        _require(
            script_path == base / "003-.github_workflows_a_b.yml.sh",
            f"script path is {script_path!r}",
        )


def _selftest_check_step() -> None:
    """Exercise one script check with fake analyzers that pass and fail."""
    with tempfile.TemporaryDirectory(prefix="mpmc-yaml-selftest.") as directory:
        base = Path(directory)
        shellcheck_ok = _write_fake_tool(base, "shellcheck-ok", 0, "")
        shfmt_ok = _write_fake_tool(base, "shfmt-ok", 0, "")
        shellcheck_bad = _write_fake_tool(
            base,
            "shellcheck-bad",
            1,
            "SC000 __MPMC_GITHUB_EXPRESSION_0__",
        )
        shfmt_bad = _write_fake_tool(
            base,
            "shfmt-bad",
            1,
            "format __MPMC_GITHUB_EXPRESSION_0__",
        )
        fixture = ShellStep(
            path=".github/workflows/selftest.yml",
            job="build",
            step="fixture",
            script='echo "${{ matrix.os }}"',
        )
        _require(
            check_step(fixture, 0, base, shellcheck_ok, shfmt_ok) == [],
            "a passing script was rejected",
        )
        newline_fixture = ShellStep(
            path=".github/workflows/selftest.yml",
            job="build",
            step="fixture",
            script="echo ok\n",
        )
        _require(
            check_step(newline_fixture, 1, base, shellcheck_ok, shfmt_ok) == [],
            "a script with a trailing newline was rejected",
        )
        failures = check_step(fixture, 2, base, shellcheck_bad, shfmt_bad)
        expected_diagnostics = 2
        _require(
            len(failures) == expected_diagnostics,
            f"failing analyzers returned {failures!r}",
        )
        _require(
            "shfmt rejected the inline script" in failures[0]
            and "${{ matrix.os }}" in failures[0],
            f"shfmt diagnostic was {failures[0]!r}",
        )
        _require(
            "ShellCheck rejected the inline script" in failures[1]
            and "${{ matrix.os }}" in failures[1],
            f"ShellCheck diagnostic was {failures[1]!r}",
        )


def _selftest_tracked_paths() -> None:
    """Exercise git enumeration and its failure paths."""
    tracked = tracked_paths()
    _require(
        "tools/check_yaml_shell.py" in tracked,
        "tracked_paths omitted the checker",
    )
    original_run = subprocess.run

    def failing_run(*_args: object, **_kwargs: object) -> object:
        msg = "git is unavailable"
        raise OSError(msg)

    def rejected_run(
        *_args: object, **_kwargs: object
    ) -> subprocess.CompletedProcess[bytes]:
        return subprocess.CompletedProcess([], 1, b"", b"git exploded")

    def require_rejected() -> None:
        try:
            tracked_paths()
        except ShellError as error:
            _require("git exploded" in str(error), f"git failure was {error!r}")
            return
        msg = "selftest accepted a failed git listing"
        raise ShellError(msg)

    try:
        globals()["subprocess"].run = failing_run
        _expect_shell_error(tracked_paths, "a missing git executable")
        globals()["subprocess"].run = rejected_run
        require_rejected()
        globals()["subprocess"].run = original_run
        _expect_shell_error(require_rejected, "a successful git listing")
    finally:
        globals()["subprocess"].run = original_run


def _selftest_paths() -> None:
    """Exercise path selection and whole-file extraction with temporary inputs."""
    original_root = globals()["ROOT"]
    with tempfile.TemporaryDirectory(prefix="mpmc-yaml-selftest.") as directory:
        base = Path(directory)
        (base / ".github/workflows").mkdir(parents=True)
        (base / ".github/actions/fixture").mkdir(parents=True)
        (base / ".github/actions/empty").mkdir(parents=True)
        (base / ".github/actions/node").mkdir(parents=True)
        (base / ".github/workflows/fixture.yml").write_text(
            "jobs:\n  build:\n    steps:\n      - run: echo hi\n",
            encoding="utf-8",
        )
        (base / ".github/actions/fixture/action.yml").write_text(
            "runs:\n  using: composite\n  steps:\n"
            "    - shell: bash\n      run: echo hi\n",
            encoding="utf-8",
        )
        (base / ".github/actions/empty/action.yml").write_text(
            "runs:\n  using: composite\n  steps:\n    - uses: actions/checkout@v4\n",
            encoding="utf-8",
        )
        (base / ".github/actions/node/action.yml").write_text(
            "runs:\n  using: node20\n  main: index.js\n",
            encoding="utf-8",
        )
        (base / ".github/workflows/empty.yml").write_text(
            "jobs:\n  build:\n    steps:\n      - uses: actions/checkout@v4\n",
            encoding="utf-8",
        )
        shellcheck = _write_fake_tool(base, "shellcheck", 0, "")
        shfmt = _write_fake_tool(base, "shfmt", 0, "")
        names = [
            ".github/workflows/fixture.yml",
            ".github/actions/fixture/action.yml",
            ".github/actions/node/action.yml",
        ]
        globals()["ROOT"] = base
        try:
            _require(
                check_paths(names, shellcheck, shfmt) == [],
                "passing inputs produced failures",
            )
            _expect_shell_error(
                lambda: check_paths([".github/workflows/empty.yml"], shellcheck, shfmt),
                "a workflow with no run script",
            )
            _expect_shell_error(
                lambda: check_paths(
                    [".github/actions/empty/action.yml"], shellcheck, shfmt
                ),
                "a composite action with no run script",
            )
            _expect_shell_error(
                lambda: check_paths(
                    [".github/actions/node/action.yml"], shellcheck, shfmt
                ),
                "a path list with no inline scripts",
            )
        finally:
            globals()["ROOT"] = original_root

    _require(_workflow_input(".github/workflows/fixture.yml"), "workflow path rejected")
    _require(not _workflow_input("docs/config.yml"), "non-workflow path accepted")
    _require(
        _action_input(".github/actions/fixture/action.yml"), "action path rejected"
    )
    _require(
        not _action_input(".github/actions/fixture/index.js"), "non-action accepted"
    )


def _selftest_run() -> None:
    """Exercise the top-level run policy with patched discovery and analyzers."""
    original_which = shutil.which
    original_tracked = globals()["tracked_paths"]
    original_check_paths = globals()["check_paths"]
    original_run = globals()["_run"]

    def missing_tool(_name: str) -> None:
        return None

    def present_tool(name: str) -> str:
        return f"/fixture/{name}"

    def no_tracked_paths() -> list[str]:
        return []

    def required_paths() -> list[str]:
        return list(REQUIRED_INPUTS)

    def no_failures(_paths: list[str], _shellcheck: str, _shfmt: str) -> list[str]:
        return []

    def fixture_failures(_paths: list[str], _shellcheck: str, _shfmt: str) -> list[str]:
        return ["fixture failure"]

    def failing_run(_options: argparse.Namespace) -> str:
        msg = "fixture failure"
        raise ShellError(msg)

    try:
        globals()["shutil"].which = missing_tool
        _expect_shell_error(
            lambda: _run(argparse.Namespace(selftest=False)),
            "missing analyzers",
        )

        globals()["shutil"].which = present_tool
        globals()["tracked_paths"] = no_tracked_paths
        _expect_shell_error(
            lambda: _run(argparse.Namespace(selftest=False)),
            "missing required inputs",
        )

        globals()["tracked_paths"] = required_paths
        globals()["check_paths"] = fixture_failures
        _expect_shell_error(
            lambda: _run(argparse.Namespace(selftest=False)),
            "analyzer failures",
        )

        globals()["check_paths"] = no_failures
        message = _run(argparse.Namespace(selftest=False))
        _require(
            message
            == f"yaml-shell: checked {len(REQUIRED_INPUTS)} workflow/action files",
            f"run message was {message!r}",
        )

        globals()["_run"] = failing_run
        stderr = io.StringIO()
        with contextlib.redirect_stderr(stderr):
            _require(main([]) == 1, "the CLI accepted a failure")
        _require(
            "fixture failure" in stderr.getvalue(),
            f"CLI error was {stderr.getvalue()!r}",
        )
    finally:
        globals()["shutil"].which = original_which
        globals()["tracked_paths"] = original_tracked
        globals()["check_paths"] = original_check_paths
        globals()["_run"] = original_run


def _selftest() -> None:
    """Exercise extraction, masking, diagnostics, and the analyzer pipeline."""
    _selftest_extraction()
    _selftest_expressions()
    _selftest_errors()
    _selftest_check_step()
    _selftest_tracked_paths()
    _selftest_paths()
    _selftest_run()


def _run(options: argparse.Namespace) -> str:
    """Check the tracked inline scripts and return the success message."""
    if options.selftest:
        _selftest()
        return "yaml-shell selftest: ok"
    shellcheck = shutil.which("shellcheck")
    shfmt = shutil.which("shfmt")
    if shellcheck is None or shfmt is None:
        msg = "shellcheck and shfmt must be available on PATH"
        raise ShellError(msg)
    names = tracked_paths()
    inputs = [name for name in names if _workflow_input(name) or _action_input(name)]
    for required in REQUIRED_INPUTS:
        if required not in inputs:
            msg = f"required inline shell input {required} is not tracked"
            raise ShellError(msg)
    failures = check_paths(inputs, shellcheck, shfmt)
    if failures:
        msg = "\n\n".join(failures)
        raise ShellError(msg)
    return f"yaml-shell: checked {len(inputs)} workflow/action files"


def _parse_args(argv: list[str]) -> argparse.Namespace:
    """Return the command-line options."""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--selftest",
        action="store_true",
        help="exercise extraction, defaults, masking, and policy fixtures",
    )
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    """Run the inline shell gate or its self-test."""
    options = _parse_args(sys.argv[1:] if argv is None else argv)
    try:
        result = _run(options)
    except ShellError as error:
        print(f"yaml-shell: {error}", file=sys.stderr)  # noqa: T201 - CLI output
        return 1
    print(result)  # noqa: T201 - CLI output
    return 0


# The measured gate runs this file as a script, so the import-only arc of the
# entry guard cannot be exercised; the guard line itself is covered.
if __name__ == "__main__":  # pragma: no branch
    raise SystemExit(main())
