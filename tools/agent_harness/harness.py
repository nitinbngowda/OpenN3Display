#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Strict mechanical engineering-gate harness for Antigravity and Claude Code.

Enforces three hard gates via PreToolUse / Stop hooks:
1. Pre-Code Gate: blocks edits to production code (src/, device/, host/) until
   a complete branch gate file exists in .agents/gates/<branch>.md with all
   four required sections and >= 3 concrete adversarial break attempts.
2. Two-Strike Hard Stop: blocks a 3rd edit cycle to any file/subsystem that has
   >= 2 recorded blind-review strikes until redesign approval is recorded.
3. Blind Review Commit / Stop Gate: blocks `git commit` (and triggers one Stop
   continuation) when production files are dirty without a PASS verdict from
   tools/agent_harness/blind_review.py matching the exact current diff SHA-256
   and the evidence (section 5 of the gate file) that the review was given.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import subprocess
import sys
from datetime import datetime, timezone
from pathlib import Path
from typing import Any

PROD_PREFIXES = ("src/", "device/", "host/")
# Set by blind_review.py for its reviewer. That one is about to give the verdict, so the Stop hook must not ask it for one.
REVIEWER_ENV = "AGENT_HARNESS_BLIND_REVIEWER"
HARNESS_SELF_PREFIXES = (
    ".agents/hooks.json",
    ".claude/settings.json",
    "tools/agent_harness/",
)
REQUIRED_GATE_SECTIONS = (
    "## 1. Exact Promise",
    "## 2. Boundary & Tooling Check",
    "## 3. Data-Model & Identity Check",
    "## 4. Adversarial Break Attempts",
)
PLACEHOLDER_TOKENS = {
    "",
    "tbd",
    "todo",
    "n/a",
    "na",
    "none",
    "placeholder",
    "...",
    "-",
}
EDIT_TOOL_NAMES = {
    # Antigravity
    "edit_file",
    "write_file",
    "replace_file_content",
    "multi_replace_file_content",
    "write_to_file",
    # Claude Code
    "edit",
    "write",
    "multiedit",
    "notebookedit",
}
SHELL_TOOL_NAMES = {
    "run_command",
    "bash",
    "powershell",
}

GATE_TEMPLATE = """# Pre-Code Engineering Gate

Branch: {branch}

## 1. Exact Promise
<!-- State the user-facing invariant in 1-2 plain sentences (what must NEVER happen). -->

## 2. Boundary & Tooling Check
<!-- Are we hand-rolling a parser, protocol, or state tracker? Can we use an existing tool/primitive instead? If not, state the exact bounded guarantee and confirm it matches Section 1. -->

## 3. Data-Model & Identity Check
<!-- Are we tracking identity/state with strong invariants (e.g., dev+inode+fingerprint, real bytes/frames, atomic writes) rather than weak proxies (filename string, timer, single header)? -->

## 4. Adversarial Break Attempts
<!-- List at least 3 concrete ways an outsider could still break the promise in Section 1 (not just the reported bug): e.g., file swapped at same path, valid wrapper with empty/corrupt payload, crash/disk-full mid-step, hostile/long/Unicode input, Windows vs Linux encoding. -->
-
-
-

## 5. Evidence
<!-- Fill this in when the code is ready, before blind_review.py: without it the review fails. Diff is the output of
`python tools/agent_harness/harness.py diff-sha`. After every change of the code, run the commands again and update it. -->
Diff:

### Command
<!-- What you ran against this code. -->

### Result
<!-- Its real output, copied. -->

### Weak case
<!-- The weakest, faintest or most hostile input that you ran: the command and its output. -->

### Not proven
<!-- What these runs do not show, for example what nobody tried on real goggles. -->
"""
# The parts of the evidence, and the shortest text that can say something there.
EVIDENCE_PARTS = {"Command": 5, "Result": 10, "Weak case": 20, "Not proven": 20}


def _norm_posix(path_str: str) -> str:
    p = path_str.replace("\\", "/")
    while p.startswith("./"):
        p = p[2:]
    return p


def _run_git(repo_root: Path, *args: str, binary: bool = False) -> subprocess.CompletedProcess[Any]:
    kwargs: dict[str, Any] = {
        "cwd": str(repo_root),
        "stdout": subprocess.PIPE,
        "stderr": subprocess.PIPE,
        "check": False,
    }
    if not binary:
        kwargs["text"] = True
        kwargs["encoding"] = "utf-8"
        kwargs["errors"] = "replace"
    return subprocess.run(["git", *args], **kwargs)


def find_repo_root(start: str | Path | None = None) -> Path | None:
    cwd = Path(start) if start else Path.cwd()
    if cwd.is_file():
        cwd = cwd.parent
    while not cwd.exists() and cwd != cwd.parent:
        cwd = cwd.parent
    if not cwd.exists():
        cwd = Path.cwd()
    proc = subprocess.run(
        ["git", "rev-parse", "--show-toplevel"],
        cwd=str(cwd),
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        encoding="utf-8",
        errors="replace",
        check=False,
    )
    if proc.returncode != 0 or not proc.stdout.strip():
        return None
    return Path(proc.stdout.strip())


def current_branch(repo_root: Path) -> str:
    proc = _run_git(repo_root, "rev-parse", "--abbrev-ref", "HEAD")
    branch = proc.stdout.strip() if proc.returncode == 0 else ""
    if not branch or branch == "HEAD":
        sha = _run_git(repo_root, "rev-parse", "--short", "HEAD").stdout.strip() or "detached"
        return f"detached-{sha}"
    return branch


def sanitize_branch(branch: str) -> str:
    return re.sub(r"[^A-Za-z0-9._-]+", "__", branch.strip()) or "default"


def gates_dir(repo_root: Path) -> Path:
    return repo_root / ".agents" / "gates"


def gate_path(repo_root: Path, branch: str | None = None) -> Path:
    br = branch or current_branch(repo_root)
    return gates_dir(repo_root) / f"{sanitize_branch(br)}.md"


def verdict_path(repo_root: Path, branch: str | None = None) -> Path:
    br = branch or current_branch(repo_root)
    return gates_dir(repo_root) / f"{sanitize_branch(br)}.verdict.json"


def review_report_path(repo_root: Path, branch: str | None = None) -> Path:
    br = branch or current_branch(repo_root)
    return gates_dir(repo_root) / f"{sanitize_branch(br)}.review.md"


def strikes_path(repo_root: Path) -> Path:
    return gates_dir(repo_root) / "strikes.json"


def rel_to_repo(repo_root: Path, target_path: str) -> str | None:
    if not target_path:
        return None
    p = Path(target_path)
    if not p.is_absolute():
        p = repo_root / p
    try:
        rel = p.resolve().relative_to(repo_root.resolve())
    except ValueError:
        return None
    return _norm_posix(str(rel))


def is_prod_rel_path(rel_path: str) -> bool:
    low = _norm_posix(rel_path).lower()
    return any(low.startswith(prefix) for prefix in PROD_PREFIXES)


def is_protected_state_path(rel_path: str) -> bool:
    low = _norm_posix(rel_path).lower()
    if low == ".agents/gates/strikes.json":
        return True
    if low.startswith(".agents/gates/") and low.endswith(".verdict.json"):
        return True
    return False


def is_harness_self_path(rel_path: str) -> bool:
    low = _norm_posix(rel_path).lower()
    for prefix in HARNESS_SELF_PREFIXES:
        if prefix.endswith("/"):
            if low.startswith(prefix):
                return True
        elif low == prefix:
            return True
    return False


def dirty_prod_files(repo_root: Path) -> list[str]:
    proc = _run_git(
        repo_root,
        "status",
        "--porcelain",
        "-uall",
        "--",
        "src",
        "device",
        "host",
    )
    if proc.returncode != 0:
        return []
    files: list[str] = []
    for line in proc.stdout.splitlines():
        if len(line) < 4:
            continue
        raw = line[3:].strip()
        if " -> " in raw:
            raw = raw.split(" -> ", 1)[1].strip()
        raw = raw.strip('"')
        rel = _norm_posix(raw)
        if is_prod_rel_path(rel):
            files.append(rel)
    return sorted(set(files))


def compute_diff_sha(repo_root: Path) -> str:
    h = hashlib.sha256()
    # Tracked changes (both staged and unstaged) against HEAD
    diff_proc = _run_git(
        repo_root,
        "diff",
        "--binary",
        "HEAD",
        "--",
        "src",
        "device",
        "host",
        "tests",
        binary=True,
    )
    h.update(b"TRACKED_DIFF\n")
    h.update(diff_proc.stdout or b"")

    # Untracked non-ignored files under src/device/host/tests
    untracked_proc = _run_git(
        repo_root,
        "ls-files",
        "--others",
        "--exclude-standard",
        "--",
        "src",
        "device",
        "host",
        "tests",
    )
    untracked = sorted(
        _norm_posix(line.strip())
        for line in untracked_proc.stdout.splitlines()
        if line.strip()
    )
    h.update(b"\nUNTRACKED_FILES\n")
    for rel in untracked:
        full = repo_root / rel
        h.update(rel.encode("utf-8") + b"\x00")
        if full.is_file():
            h.update(full.read_bytes())
        h.update(b"\n")
    return h.hexdigest()


def _strip_html_comments(text: str) -> str:
    return re.sub(r"<!--.*?-->", "", text, flags=re.DOTALL)


def validate_gate_file(repo_root: Path, branch: str | None = None) -> tuple[bool, list[str]]:
    br = branch or current_branch(repo_root)
    gpath = gate_path(repo_root, br)
    if not gpath.is_file():
        return (
            False,
            [
                f"Missing Pre-Code Gate file: {gpath.relative_to(repo_root).as_posix()}. "
                f"Run `python tools/agent_harness/harness.py init-gate` and complete all 4 sections before editing production code."
            ],
        )

    raw = gpath.read_text(encoding="utf-8", errors="strict")
    errors: list[str] = []

    branch_match = re.search(r"(?m)^Branch:\s*(.+?)\s*$", raw)
    if not branch_match or branch_match.group(1).strip() != br:
        found = branch_match.group(1).strip() if branch_match else "<missing>"
        errors.append(f"Gate file Branch header mismatch: expected `{br}`, found `{found}`.")

    # Split sections by level-2 markdown headings
    headings = list(re.finditer(r"(?m)^## .+$", raw))
    sections: dict[str, str] = {}
    for idx, m in enumerate(headings):
        title = m.group(0).strip()
        start = m.end()
        end = headings[idx + 1].start() if idx + 1 < len(headings) else len(raw)
        sections[title] = _strip_html_comments(raw[start:end]).strip()

    for req in REQUIRED_GATE_SECTIONS:
        if req not in sections:
            errors.append(f"Missing required section `{req}`.")
            continue
        body = sections[req]
        compact = re.sub(r"\s+", " ", body).strip()
        if compact.lower() in PLACEHOLDER_TOKENS or len(compact) < 25:
            errors.append(
                f"Section `{req}` is empty or too short (need >= 25 chars of real engineering analysis, no placeholders)."
            )
            continue
        if req == "## 4. Adversarial Break Attempts":
            bullets = [
                re.sub(r"^\s*(?:[-*]|\d+[.)])\s+", "", line).strip()
                for line in body.splitlines()
                if re.match(r"^\s*(?:[-*]|\d+[.)])\s+\S", line)
            ]
            substantive = [
                b for b in bullets if b.lower() not in PLACEHOLDER_TOKENS and len(b) >= 20
            ]
            if len(substantive) < 3:
                errors.append(
                    f"Section `{req}` needs at least 3 distinct bulleted adversarial attacks (>= 20 chars each); found {len(substantive)}."
                )

    return (len(errors) == 0, errors)


def extract_gate_promise(repo_root: Path, branch: str | None = None) -> str:
    br = branch or current_branch(repo_root)
    gpath = gate_path(repo_root, br)
    if not gpath.is_file():
        return ""
    raw = gpath.read_text(encoding="utf-8", errors="replace")
    headings = list(re.finditer(r"(?m)^## .+$", raw))
    for idx, m in enumerate(headings):
        if m.group(0).strip() == "## 1. Exact Promise":
            start = m.end()
            end = headings[idx + 1].start() if idx + 1 < len(headings) else len(raw)
            return _strip_html_comments(raw[start:end]).strip()
    return ""


def read_evidence(repo_root: Path, branch: str | None = None) -> tuple[str, list[str]]:
    """(the evidence in the gate file, what is missing in it). Only its own headings count: a copied output may contain others."""
    gpath = gate_path(repo_root, branch)
    raw = gpath.read_text(encoding="utf-8", errors="replace") if gpath.is_file() else ""
    _, *rest = re.split(r"(?m)^## 5\. Evidence[ \t]*$", raw, maxsplit=1)
    if not rest:
        return "", ["The gate file has no section `## 5. Evidence` with `Diff:`, " + ", ".join(f"`### {p}`" for p in EVIDENCE_PARTS) + "."]
    text = rest[0].strip()
    head, *found = re.split(rf"(?m)^### ({'|'.join(EVIDENCE_PARTS)})[ \t]*$", text)
    parts = dict.fromkeys(EVIDENCE_PARTS, "")
    for name, body in zip(found[::2], found[1::2]):
        parts[name] += re.sub(r"(?m)^\s*(?:```|~~~).*$", "", _strip_html_comments(body)).strip()
    missing = [
        f"`### {name}` is missing, empty or too short."
        for name, shortest in EVIDENCE_PARTS.items()
        if len(parts[name]) < shortest or parts[name].lower() in PLACEHOLDER_TOKENS
    ]
    if not missing and parts["Result"] == parts["Command"]:
        missing.append("`### Result` only repeats the command.")
    diff = re.search(r"(?m)^Diff:[ \t]*([0-9a-f]{12,64})[ \t]*$", _strip_html_comments(head))
    if not diff or not compute_diff_sha(repo_root).startswith(diff.group(1)):
        missing.append(
            "`Diff:` is missing or belongs to other code. Run the commands again on the present code, "
            "then write the output of `python tools/agent_harness/harness.py diff-sha` there."
        )
    return text, missing


def load_strikes(repo_root: Path) -> dict[str, Any]:
    spath = strikes_path(repo_root)
    if not spath.is_file():
        return {}
    try:
        data = json.loads(spath.read_text(encoding="utf-8"))
        return data if isinstance(data, dict) else {}
    except (OSError, json.JSONDecodeError):
        return {}


def save_strikes(repo_root: Path, data: dict[str, Any]) -> None:
    spath = strikes_path(repo_root)
    spath.parent.mkdir(parents=True, exist_ok=True)
    spath.write_text(json.dumps(data, indent=2, sort_keys=True) + "\n", encoding="utf-8")


def record_strike(repo_root: Path, target: str, reason: str, branch: str | None = None) -> int:
    br = branch or current_branch(repo_root)
    key = _norm_posix(target)
    data = load_strikes(repo_root)
    br_map = data.setdefault(br, {})
    entry = br_map.setdefault(
        key,
        {"count": 0, "redesign_approved": False, "history": []},
    )
    entry["count"] = int(entry.get("count", 0)) + 1
    entry["redesign_approved"] = False
    entry.setdefault("history", []).append(
        {
            "at": datetime.now(timezone.utc).isoformat(),
            "reason": reason.strip(),
        }
    )
    save_strikes(repo_root, data)
    return int(entry["count"])


def approve_redesign(repo_root: Path, target: str, note: str, branch: str | None = None) -> bool:
    br = branch or current_branch(repo_root)
    key = _norm_posix(target)
    data = load_strikes(repo_root)
    br_map = data.get(br, {})
    if key not in br_map:
        return False
    br_map[key]["redesign_approved"] = True
    br_map[key]["count"] = 0
    br_map[key].setdefault("history", []).append(
        {
            "at": datetime.now(timezone.utc).isoformat(),
            "redesign_approved": note.strip(),
        }
    )
    save_strikes(repo_root, data)
    return True


def check_two_strikes(repo_root: Path, rel_path: str, branch: str | None = None) -> tuple[bool, str]:
    br = branch or current_branch(repo_root)
    data = load_strikes(repo_root)
    br_map = data.get(br, {})
    if not isinstance(br_map, dict):
        return (True, "")
    norm = _norm_posix(rel_path).lower()
    for key, entry in br_map.items():
        if not isinstance(entry, dict):
            continue
        k = _norm_posix(key).lower().rstrip("/")
        if not k:
            continue
        if norm == k or norm.startswith(k + "/"):
            count = int(entry.get("count", 0))
            if count >= 2 and not entry.get("redesign_approved", False):
                reasons = [
                    h.get("reason", "")
                    for h in entry.get("history", [])
                    if isinstance(h, dict) and h.get("reason")
                ]
                tail = "; ".join(reasons[-2:]) if reasons else "repeated review failures"
                return (
                    False,
                    f"TWO-STRIKE HARD STOP on `{key}` ({count} review strikes on branch `{br}`: {tail}). "
                    f"Stop patching this subsystem. Present 2-3 structural redesign or scope options to the user, "
                    f"then record approval with: `python tools/agent_harness/harness.py strike approve-redesign {key} --note \"...\"`.",
                )
    return (True, "")


def validate_blind_verdict(repo_root: Path, branch: str | None = None) -> tuple[bool, str]:
    br = branch or current_branch(repo_root)
    vpath = verdict_path(repo_root, br)
    if not vpath.is_file():
        return (
            False,
            f"Missing blind adversarial review verdict ({vpath.relative_to(repo_root).as_posix()}). "
            "Run `python tools/agent_harness/blind_review.py` before committing or finishing.",
        )
    try:
        data = json.loads(vpath.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        return (False, f"Unreadable blind review verdict JSON: {exc}")

    if data.get("branch") != br:
        return (
            False,
            f"Blind review verdict is for branch `{data.get('branch')}`, not `{br}`. Re-run `python tools/agent_harness/blind_review.py`.",
        )
    if data.get("verdict") != "PASS":
        return (
            False,
            f"Blind review verdict is `{data.get('verdict')}` (not PASS). Fix the findings in "
            f"`{review_report_path(repo_root, br).relative_to(repo_root).as_posix()}` and re-run `python tools/agent_harness/blind_review.py`.",
        )
    expected_sha = compute_diff_sha(repo_root)
    if data.get("diff_sha256") != expected_sha:
        return (
            False,
            "Blind review verdict is STALE (code changed after the last review). "
            "Re-run `python tools/agent_harness/blind_review.py` on the current diff.",
        )
    evidence, missing = read_evidence(repo_root, br)
    if missing or data.get("evidence") != evidence:
        return (
            False,
            "Blind review verdict is STALE (the evidence in the gate file changed after the last review, or that review "
            "had none). Re-run `python tools/agent_harness/blind_review.py`.",
        )
    return (True, "")


# One word as a shell reads it, with quotes or escaped spaces, and git by its name or its path.
_WORD = r"""(?:"[^"]*"|'[^']*'|[\\`]\s|[^\s"'])+"""
_GIT = r"""\b(?i:git(?:\.exe)?)\b["']?"""
_GIT_COMMIT = re.compile(
    _GIT + rf"(?:\s+(?:-[A-Za-z]+(?:\s+(?!-){_WORD})?|--[a-z-]+(?:={_WORD})?))*\s+commit\b"
    # Help and a dry run commit nothing. They count only in front of everything that could be a message.
    r"(?!(?:\s+(?:-[aesvqn]+|--[a-z-]+))*\s+(?:-h|--help|--dry-run)(?![\w-]))"
)


def _is_git_commit_cmd(cmd: str) -> bool:
    return bool(_GIT_COMMIT.search(re.sub(r"[\\`]\r?\n", " ", cmd)))  # a command may go on in the next line


def _extract_cmd_dirs(cmd: str) -> list[str]:
    dirs: list[str] = []
    patterns = (
        r"(?i)\b(?:set-location|cd|push-location|pushd)\s+(?:-[A-Za-z]+\s+)*['\"]?([^'\"|;&\r\n]+)['\"]?",
        _GIT + r"""\s+-C\s+(?:"([^"\r\n]+)"|'([^'\r\n]+)'|([^'"|;&\s]+))""",
    )
    for pat in patterns:
        for m in re.finditer(pat, cmd):
            cand = m.group(m.lastindex or 0).strip().strip("'\"")
            if os.name == "nt":
                cand = re.sub(r"^/([A-Za-z])(?=/|$)", r"\1:", cand)  # Git Bash writes C:/x as /c/x
            if cand:
                dirs.append(cand)
    return dirs


def _self_repo_root() -> Path | None:
    candidate = Path(__file__).resolve().parents[2]
    return find_repo_root(candidate)


def _is_approve_redesign_cmd(cmd: str) -> bool:
    return bool(re.search(r"\bapprove-redesign\b", cmd))


def _tampers_protected_state_cmd(cmd: str) -> bool:
    low = cmd.replace("\\", "/").lower()
    if "strikes.json" not in low and ".verdict.json" not in low:
        return False
    # Allow official harness CLI invocations
    if "tools/agent_harness/harness.py" in low or "tools/agent_harness/blind_review.py" in low:
        return False
    # Allow pure read-only inspection (cat, type, Get-Content, head, tail)
    if re.match(r"^\s*(?:cat|type|get-content|head|tail|more)\b", low) and ">" not in low:
        return False
    return True


def _extract_edit_paths(tool_name: str, args: dict[str, Any]) -> list[str]:
    paths: list[str] = []
    for key in ("Path", "path", "file_path", "TargetFile", "target_file", "notebook_path"):
        val = args.get(key)
        if isinstance(val, str) and val.strip():
            paths.append(val.strip())
    return paths


def _extract_shell_cmd(args: dict[str, Any]) -> str:
    for key in ("CommandLine", "command", "cmd"):
        val = args.get(key)
        if isinstance(val, str):
            return val
    return ""


def _detect_protocol(payload: dict[str, Any]) -> str:
    if "toolCall" in payload or "hookEventName" in payload or "continuationActive" in payload:
        return "antigravity"
    return "claude"


def _emit_pretool(protocol: str, decision: str, reason: str = "") -> dict[str, Any]:
    if protocol == "antigravity":
        if decision == "allow":
            return {"decision": "allow"}
        return {"decision": decision, "reason": reason}
    # Claude Code PreToolUse contract
    if decision == "allow":
        return {}
    mapped = "ask" if decision in ("ask", "force_ask") else "deny"
    return {
        "hookSpecificOutput": {
            "hookEventName": "PreToolUse",
            "permissionDecision": mapped,
            "permissionDecisionReason": reason,
        }
    }


def _emit_stop(protocol: str, block: bool, reason: str = "") -> dict[str, Any]:
    if protocol == "antigravity":
        if not block:
            return {"decision": "allow"}
        return {"decision": "continue", "reason": reason}
    if not block:
        return {}
    return {"decision": "block", "reason": reason}


def evaluate_hook(payload: dict[str, Any]) -> dict[str, Any]:
    protocol = _detect_protocol(payload)
    event = str(payload.get("hookEventName") or payload.get("hook_event_name") or "")
    cwd_hint = payload.get("cwd")
    if not cwd_hint and isinstance(payload.get("workspacePaths"), list) and payload["workspacePaths"]:
        cwd_hint = payload["workspacePaths"][0]

    # PreToolUse handling
    if event == "PreToolUse":
        if protocol == "antigravity":
            tool_call = payload.get("toolCall") or {}
            tool_name = str(tool_call.get("name") or "").lower()
            args = tool_call.get("args") or {}
        else:
            tool_name = str(payload.get("tool_name") or "").lower()
            args = payload.get("tool_input") or {}

        # Determine repo root from target file, shell cd/git -C, cwd, or hook's own repo
        edit_paths = _extract_edit_paths(tool_name, args)
        repo_root = None
        if edit_paths:
            repo_root = find_repo_root(edit_paths[0])
        if repo_root is None and tool_name in SHELL_TOOL_NAMES:
            for d in _extract_cmd_dirs(_extract_shell_cmd(args)):
                repo_root = find_repo_root(d)
                if repo_root is not None:
                    break
        if repo_root is None:
            repo_root = find_repo_root(cwd_hint)
        if repo_root is None:
            repo_root = _self_repo_root()
        if repo_root is None:
            return _emit_pretool(protocol, "allow")

        if tool_name in EDIT_TOOL_NAMES:
            for raw_p in edit_paths:
                rel = rel_to_repo(repo_root, raw_p)
                if rel is None:
                    continue
                if is_protected_state_path(rel):
                    return _emit_pretool(
                        protocol,
                        "deny",
                        f"Direct edits to `{rel}` are blocked. Verdict files must be written by "
                        "`tools/agent_harness/blind_review.py` and strikes managed via `tools/agent_harness/harness.py strike`.",
                    )
                if is_harness_self_path(rel):
                    return _emit_pretool(
                        protocol,
                        "force_ask",
                        f"Modifying the agent harness itself (`{rel}`) requires explicit user approval.",
                    )
                if is_prod_rel_path(rel):
                    ok_gate, gate_errs = validate_gate_file(repo_root)
                    if not ok_gate:
                        return _emit_pretool(
                            protocol,
                            "deny",
                            "PRE-CODE GATE BLOCKED EDIT to `"
                            + rel
                            + "`: "
                            + " | ".join(gate_errs),
                        )
                    ok_strike, strike_msg = check_two_strikes(repo_root, rel)
                    if not ok_strike:
                        return _emit_pretool(protocol, "deny", strike_msg)
            return _emit_pretool(protocol, "allow")

        if tool_name in SHELL_TOOL_NAMES:
            cmd = _extract_shell_cmd(args)
            if _is_approve_redesign_cmd(cmd):
                return _emit_pretool(
                    protocol,
                    "force_ask",
                    "Resetting a Two-Strike Hard Stop (`approve-redesign`) requires explicit user approval.",
                )
            if _tampers_protected_state_cmd(cmd):
                return _emit_pretool(
                    protocol,
                    "deny",
                    "Direct shell modification of `.agents/gates/*.verdict.json` or `strikes.json` is blocked. "
                    "Use `tools/agent_harness/blind_review.py` or `tools/agent_harness/harness.py`.",
                )
            if _is_git_commit_cmd(cmd):
                prod = dirty_prod_files(repo_root)
                if prod:
                    ok_gate, gate_errs = validate_gate_file(repo_root)
                    if not ok_gate:
                        return _emit_pretool(
                            protocol,
                            "deny",
                            "COMMIT BLOCKED (Pre-Code Gate invalid): " + " | ".join(gate_errs),
                        )
                    ok_verdict, verdict_msg = validate_blind_verdict(repo_root)
                    if not ok_verdict:
                        return _emit_pretool(
                            protocol,
                            "deny",
                            "COMMIT BLOCKED (Blind Adversarial Review required): " + verdict_msg,
                        )
            return _emit_pretool(protocol, "allow")

        return _emit_pretool(protocol, "allow")

    # Stop hook handling
    if event == "Stop":
        if os.environ.get(REVIEWER_ENV) == "1":
            return _emit_stop(protocol, False)
        if payload.get("continuationActive") or payload.get("stop_hook_active"):
            return _emit_stop(protocol, False)
        term = str(payload.get("terminationReason") or "")
        if term in ("USER_CANCELED", "ERROR", "MAX_INVOCATIONS", "MAX_FORCED_INVOCATIONS", "MAX_TOKEN_BUDGET_EXCEEDED"):
            return _emit_stop(protocol, False)
        repo_root = find_repo_root(cwd_hint) or _self_repo_root()
        if repo_root is None:
            return _emit_stop(protocol, False)
        prod = dirty_prod_files(repo_root)
        if not prod:
            return _emit_stop(protocol, False)
        ok_verdict, verdict_msg = validate_blind_verdict(repo_root)
        if not ok_verdict:
            return _emit_stop(
                protocol,
                True,
                f"Production files are modified ({len(prod)} file(s)) without a matching blind review PASS verdict. "
                f"{verdict_msg}",
            )
        return _emit_stop(protocol, False)

    return {}


def cmd_hook(_args: argparse.Namespace) -> int:
    raw = sys.stdin.read()
    if not raw.strip():
        print("{}")
        return 0
    try:
        payload = json.loads(raw)
    except json.JSONDecodeError:
        print("{}")
        return 0
    result = evaluate_hook(payload)
    print(json.dumps(result))
    return 0


def cmd_init_gate(args: argparse.Namespace) -> int:
    repo_root = find_repo_root(args.repo)
    if repo_root is None:
        print("Not inside a git repository.", file=sys.stderr)
        return 1
    br = current_branch(repo_root)
    gpath = gate_path(repo_root, br)
    gpath.parent.mkdir(parents=True, exist_ok=True)
    if gpath.exists() and not args.force:
        print(f"Gate file already exists: {gpath}")
        return 0
    gpath.write_text(GATE_TEMPLATE.format(branch=br), encoding="utf-8")
    print(f"Created Pre-Code Gate template: {gpath}")
    return 0


def cmd_check_gate(args: argparse.Namespace) -> int:
    repo_root = find_repo_root(args.repo)
    if repo_root is None:
        print("Not inside a git repository.", file=sys.stderr)
        return 1
    ok, errs = validate_gate_file(repo_root)
    if ok:
        print(f"PASS: Pre-Code Gate valid for branch `{current_branch(repo_root)}`.")
        return 0
    for err in errs:
        print(f"FAIL: {err}", file=sys.stderr)
    return 1


def cmd_diff_sha(args: argparse.Namespace) -> int:
    repo_root = find_repo_root(args.repo)
    if repo_root is None:
        print("Not inside a git repository.", file=sys.stderr)
        return 1
    print(compute_diff_sha(repo_root))
    return 0


def cmd_strike(args: argparse.Namespace) -> int:
    repo_root = find_repo_root(args.repo)
    if repo_root is None:
        print("Not inside a git repository.", file=sys.stderr)
        return 1
    br = current_branch(repo_root)
    if args.strike_cmd == "status":
        data = load_strikes(repo_root).get(br, {})
        print(json.dumps(data, indent=2, sort_keys=True))
        return 0
    if args.strike_cmd == "record":
        count = record_strike(repo_root, args.target, args.reason, br)
        print(f"Recorded strike #{count} on `{_norm_posix(args.target)}` (branch `{br}`).")
        return 0
    if args.strike_cmd == "approve-redesign":
        ok = approve_redesign(repo_root, args.target, args.note, br)
        if not ok:
            print(f"No strike entry found for `{args.target}` on branch `{br}`.", file=sys.stderr)
            return 1
        print(f"Redesign approved and strike counter reset for `{_norm_posix(args.target)}` (branch `{br}`).")
        return 0
    return 1


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="OpenN3Display mechanical agent harness")
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_hook = sub.add_parser("hook", help="Run PreToolUse/Stop hook reading JSON from stdin")
    p_hook.set_defaults(func=cmd_hook)

    p_init = sub.add_parser("init-gate", help="Create Pre-Code Gate template for current branch")
    p_init.add_argument("--repo", default=None)
    p_init.add_argument("--force", action="store_true")
    p_init.set_defaults(func=cmd_init_gate)

    p_check = sub.add_parser("check-gate", help="Validate Pre-Code Gate for current branch")
    p_check.add_argument("--repo", default=None)
    p_check.set_defaults(func=cmd_check_gate)

    p_sha = sub.add_parser("diff-sha", help="Print deterministic diff SHA-256")
    p_sha.add_argument("--repo", default=None)
    p_sha.set_defaults(func=cmd_diff_sha)

    p_strike = sub.add_parser("strike", help="Manage two-strike subsystem counters")
    p_strike.add_argument("--repo", default=None)
    s_sub = p_strike.add_subparsers(dest="strike_cmd", required=True)

    s_status = s_sub.add_parser("status", help="Show strike status for current branch")
    s_status.set_defaults(func=cmd_strike)

    s_rec = s_sub.add_parser("record", help="Record a review strike on a file or subsystem")
    s_rec.add_argument("target")
    s_rec.add_argument("--reason", required=True)
    s_rec.set_defaults(func=cmd_strike)

    s_app = s_sub.add_parser("approve-redesign", help="Reset strike counter after user redesign approval")
    s_app.add_argument("target")
    s_app.add_argument("--note", required=True)
    s_app.set_defaults(func=cmd_strike)

    args = parser.parse_args(argv)
    return int(args.func(args))


if __name__ == "__main__":
    raise SystemExit(main())
