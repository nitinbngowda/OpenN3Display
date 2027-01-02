# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests for the mechanical engineering-gate agent harness."""

from __future__ import annotations

import json
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parents[1]
HARNESS_DIR = REPO_ROOT / "tools" / "agent_harness"
if str(HARNESS_DIR) not in sys.path:
    sys.path.insert(0, str(HARNESS_DIR))

import blind_review  # noqa: E402
import harness  # noqa: E402

VALID_GATE = """# Pre-Code Engineering Gate

Branch: {branch}

## 1. Exact Promise
Never confirm Saved unless the newly recorded clip belongs to this session and contains decodable video.

## 2. Boundary & Tooling Check
We parse up to SPS/PPS/IDR slice headers and explicitly document that macroblock bit-errors are out of scope.

## 3. Data-Model & Identity Check
Track file ownership using device, inode, size, and header fingerprint instead of filename string alone.

## 4. Adversarial Break Attempts
- Replace the recorded file at the same pathname with a different clip before recovery runs.
- Feed a valid avc1 container whose mdat contains only SEI/filler NALs and zero coded video slices.
- Populate DCIM with 500 oversized filenames to try bypassing the 2-second scan deadline.
"""


EVIDENCE = {
    "Command": "python tests/play_clip.py --clip real.mov",
    "Result": "```\n12 clips played, 0 refused\n## Saved: 12\n```",
    "Weak case": "`python tests/play_clip.py --clip cut_after_2_frames.mov` printed `refused: 0 coded slices`.",
    "Not proven": "Nothing was recorded on real goggles; only files on the PC were read.",
}


def _write_gate(repo: Path, diff: str | None = None, **changes: str | None) -> Path:
    """A complete gate file with the evidence for the present diff. A change of None leaves that part out."""
    gpath = harness.gate_path(repo, "feat/test-fix")
    gpath.parent.mkdir(parents=True, exist_ok=True)
    parts = {**EVIDENCE, **{k.replace("_", " "): v for k, v in changes.items()}}
    text = VALID_GATE.format(branch="feat/test-fix") + f"\n## 5. Evidence\nDiff: {diff or harness.compute_diff_sha(repo)}\n"
    gpath.write_text(text + "".join(f"\n### {k}\n{v}\n" for k, v in parts.items() if v is not None), encoding="utf-8")
    return gpath


def _commit(repo: Path) -> dict[str, object]:
    return harness.evaluate_hook(_ag_pretool(repo, "run_command", {"CommandLine": 'git commit -m "x"'}))


PASS_CMD = [sys.executable, "-c", "import sys; sys.stdin.read(); print('VERDICT: PASS\\nSUMMARY: ok')"]


def _git(cwd: Path, *args: str) -> None:
    proc = subprocess.run(
        ["git", *args],
        cwd=str(cwd),
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        encoding="utf-8",
        check=False,
    )
    assert proc.returncode == 0, f"git {args} failed: {proc.stderr}"


@pytest.fixture()
def temp_repo(tmp_path: Path) -> Path:
    repo = tmp_path / "repo"
    repo.mkdir()
    _git(repo, "init", "-b", "feat/test-fix")
    _git(repo, "config", "user.email", "test@example.com")
    _git(repo, "config", "user.name", "Test User")
    (repo / "src").mkdir()
    (repo / "src" / "app.py").write_text("print('ok')\n", encoding="utf-8")
    (repo / "device").mkdir()
    (repo / "device" / "rec.c").write_text("int ok = 1;\n", encoding="utf-8")
    (repo / "docs").mkdir()
    (repo / "docs" / "note.md").write_text("# Note\n", encoding="utf-8")
    (repo / "tests").mkdir()
    (repo / "tests" / "test_ok.py").write_text("def test_ok(): assert True\n", encoding="utf-8")
    _git(repo, "add", ".")
    _git(repo, "commit", "-m", "initial")
    return repo


def _ag_pretool(cwd: Path, name: str, args: dict[str, object]) -> dict[str, object]:
    return {
        "hookEventName": "PreToolUse",
        "cwd": str(cwd),
        "toolCall": {"id": "t1", "name": name, "args": args},
    }


def _cc_pretool(cwd: Path, name: str, args: dict[str, object]) -> dict[str, object]:
    return {
        "hook_event_name": "PreToolUse",
        "cwd": str(cwd),
        "tool_name": name,
        "tool_input": args,
    }


def test_hooks_json_and_claude_settings_are_valid_json() -> None:
    ag_hooks = json.loads((REPO_ROOT / ".agents" / "hooks.json").read_text(encoding="utf-8"))
    assert "engineering-gate" in ag_hooks
    assert ag_hooks["engineering-gate"]["enabled"] is True
    assert ag_hooks["engineering-gate"]["PreToolUse"]
    assert ag_hooks["engineering-gate"]["Stop"]

    cc_settings = json.loads((REPO_ROOT / ".claude" / "settings.json").read_text(encoding="utf-8"))
    assert "hooks" in cc_settings
    assert cc_settings["hooks"]["PreToolUse"]
    assert cc_settings["hooks"]["Stop"]


def test_precode_gate_blocks_prod_edits_until_valid(temp_repo: Path) -> None:
    target = str(temp_repo / "src" / "app.py")

    # 1. Missing gate denies both Antigravity and Claude Code (including brand-new nested prod files)
    res_ag = harness.evaluate_hook(_ag_pretool(temp_repo, "edit_file", {"Path": target}))
    assert res_ag["decision"] == "deny"
    assert "PRE-CODE GATE" in res_ag["reason"]

    new_nested = str(temp_repo / "src" / "new_pkg" / "new_mod.py")
    res_new = harness.evaluate_hook(_ag_pretool(temp_repo, "write_file", {"Path": new_nested}))
    assert res_new["decision"] == "deny"
    assert "PRE-CODE GATE" in res_new["reason"]

    res_cc = harness.evaluate_hook(_cc_pretool(temp_repo, "Edit", {"file_path": target}))
    assert res_cc["hookSpecificOutput"]["permissionDecision"] == "deny"

    # 2. Docs and gate-file edits are still allowed without a gate
    doc_target = str(temp_repo / "docs" / "note.md")
    assert harness.evaluate_hook(_ag_pretool(temp_repo, "edit_file", {"Path": doc_target}))["decision"] == "allow"

    # 3. Template/placeholder gate is still rejected
    assert harness.main(["init-gate", "--repo", str(temp_repo)]) == 0
    res_stub = harness.evaluate_hook(_ag_pretool(temp_repo, "edit_file", {"Path": target}))
    assert res_stub["decision"] == "deny"

    # 4. Wrong branch header is rejected
    gpath = harness.gate_path(temp_repo, "feat/test-fix")
    gpath.write_text(VALID_GATE.format(branch="wrong/branch"), encoding="utf-8")
    res_wrong_br = harness.evaluate_hook(_ag_pretool(temp_repo, "edit_file", {"Path": target}))
    assert res_wrong_br["decision"] == "deny"
    assert "Branch header mismatch" in res_wrong_br["reason"]

    # 5. Complete valid gate allows production edit
    gpath.write_text(VALID_GATE.format(branch="feat/test-fix"), encoding="utf-8")
    assert harness.evaluate_hook(_ag_pretool(temp_repo, "edit_file", {"Path": target}))["decision"] == "allow"
    assert harness.evaluate_hook(_cc_pretool(temp_repo, "Edit", {"file_path": target})) == {}


def test_direct_tampering_with_verdict_strikes_or_harness_is_blocked(temp_repo: Path) -> None:
    vpath = str(harness.verdict_path(temp_repo, "feat/test-fix"))
    spath = str(harness.strikes_path(temp_repo))

    assert harness.evaluate_hook(_ag_pretool(temp_repo, "write_file", {"Path": vpath}))["decision"] == "deny"
    assert harness.evaluate_hook(_cc_pretool(temp_repo, "Write", {"file_path": spath}))["hookSpecificOutput"]["permissionDecision"] == "deny"

    # Shell tampering blocked, read-only cat allowed
    res_sh = harness.evaluate_hook(
        _ag_pretool(temp_repo, "run_command", {"CommandLine": "echo '{}' > .agents/gates/strikes.json"})
    )
    assert res_sh["decision"] == "deny"
    res_cat = harness.evaluate_hook(
        _ag_pretool(temp_repo, "run_command", {"CommandLine": "cat .agents/gates/strikes.json"})
    )
    assert res_cat["decision"] == "allow"

    # Editing harness itself forces user approval
    hook_cfg = str(temp_repo / ".agents" / "hooks.json")
    assert harness.evaluate_hook(_ag_pretool(temp_repo, "edit_file", {"Path": hook_cfg}))["decision"] == "force_ask"

    # Running approve-redesign forces user approval
    res_app = harness.evaluate_hook(
        _ag_pretool(
            temp_repo,
            "run_command",
            {"CommandLine": 'python tools/agent_harness/harness.py strike approve-redesign device/rec.c --note "ok"'},
        )
    )
    assert res_app["decision"] == "force_ask"


def test_blind_review_commit_gate_staleness_and_two_strikes(temp_repo: Path) -> None:
    gpath = harness.gate_path(temp_repo, "feat/test-fix")
    gpath.parent.mkdir(parents=True, exist_ok=True)
    gpath.write_text(VALID_GATE.format(branch="feat/test-fix"), encoding="utf-8")

    # Modify production file
    (temp_repo / "device" / "rec.c").write_text("int ok = 2;\n", encoding="utf-8")

    # Commit blocked before blind review (including via git -C from outside repo!)
    res_commit = harness.evaluate_hook(
        _ag_pretool(
            temp_repo.parent,
            "run_command",
            {"CommandLine": f'git -C "{temp_repo}" commit -m "wip"'},
        )
    )
    assert res_commit["decision"] == "deny"
    assert "Blind Adversarial Review required" in res_commit["reason"]

    # Stop hook blocks once, then allows when continuationActive/stop_hook_active is True
    stop1 = harness.evaluate_hook({"hookEventName": "Stop", "cwd": str(temp_repo), "continuationActive": False})
    assert stop1["decision"] == "continue"
    stop2 = harness.evaluate_hook({"hookEventName": "Stop", "cwd": str(temp_repo), "continuationActive": True})
    assert stop2["decision"] == "allow"

    cc_stop1 = harness.evaluate_hook({"hook_event_name": "Stop", "cwd": str(temp_repo), "stop_hook_active": False})
    assert cc_stop1["decision"] == "block"
    cc_stop2 = harness.evaluate_hook({"hook_event_name": "Stop", "cwd": str(temp_repo), "stop_hook_active": True})
    assert cc_stop2 == {}

    # Run blind review returning FAIL twice -> triggers Two-Strike Hard Stop
    _write_gate(temp_repo)
    fail_cmd = [
        sys.executable,
        "-c",
        "import sys; sys.stdin.read(); print('Found bug\\nVERDICT: FAIL\\nFAILING_FILES: device/rec.c\\nSUMMARY: broken')",
    ]
    rc1, v1 = blind_review.run_blind_review(temp_repo, reviewer_cmd=fail_cmd)
    assert rc1 == 2
    assert v1["recorded_strikes"] == {"device/rec.c": 1}
    assert harness.evaluate_hook(_ag_pretool(temp_repo, "edit_file", {"Path": str(temp_repo / "device" / "rec.c")}))["decision"] == "allow"

    rc2, v2 = blind_review.run_blind_review(temp_repo, reviewer_cmd=fail_cmd)
    assert rc2 == 2
    assert v2["recorded_strikes"] == {"device/rec.c": 2}
    res_strike = harness.evaluate_hook(
        _ag_pretool(temp_repo, "edit_file", {"Path": str(temp_repo / "device" / "rec.c")})
    )
    assert res_strike["decision"] == "deny"
    assert "TWO-STRIKE HARD STOP" in res_strike["reason"]

    # Redesign approval resets strike counter
    assert harness.approve_redesign(temp_repo, "device/rec.c", "use inode+fingerprint", "feat/test-fix") is True
    assert harness.evaluate_hook(_ag_pretool(temp_repo, "edit_file", {"Path": str(temp_repo / "device" / "rec.c")}))["decision"] == "allow"

    # Run blind review returning PASS -> commit and Stop now allowed
    pass_cmd = [
        sys.executable,
        "-c",
        "import sys; body = sys.stdin.read(); assert 'int ok = 2;' in body; print('All good\\nVERDICT: PASS\\nSUMMARY: verified')",
    ]
    rc_pass, v_pass = blind_review.run_blind_review(temp_repo, reviewer_cmd=pass_cmd)
    assert rc_pass == 0
    assert v_pass["verdict"] == "PASS"

    assert harness.evaluate_hook(
        _ag_pretool(temp_repo, "run_command", {"CommandLine": 'git commit -m "done"'})
    )["decision"] == "allow"
    assert harness.evaluate_hook({"hookEventName": "Stop", "cwd": str(temp_repo), "continuationActive": False})["decision"] == "allow"

    # 1-byte edit invalidates the PASS verdict immediately
    (temp_repo / "device" / "rec.c").write_text("int ok = 3;\n", encoding="utf-8")
    res_stale = harness.evaluate_hook(
        _ag_pretool(temp_repo, "run_command", {"CommandLine": 'git commit -m "sneaky"'})
    )
    assert res_stale["decision"] == "deny"
    assert "STALE" in res_stale["reason"]


def test_the_stop_hook_lets_the_blind_reviewer_give_its_verdict(temp_repo: Path) -> None:
    """The reviewer runs in the same project, so the same Stop hook asked it for a verdict and replaced its answer."""
    (temp_repo / "device" / "rec.c").write_text("int ok = 2;\n", encoding="utf-8")
    _write_gate(temp_repo)
    hook = [sys.executable, str(HARNESS_DIR / "harness.py"), "hook"]
    stop = json.dumps({"hook_event_name": "Stop", "cwd": str(temp_repo), "stop_hook_active": False})
    commit = json.dumps(_cc_pretool(temp_repo, "Bash", {"command": 'git commit -m "x"'}))
    # A reviewer that is asked at its end, as Claude Code does it: only an unhindered one gives its verdict.
    reviewer = [sys.executable, "-c", f"""
import json, subprocess, sys
sys.stdin.read()
ask = lambda text: json.loads(subprocess.run({hook!r}, input=text, capture_output=True, text=True, encoding="utf-8").stdout)
stop, commit = ask({stop!r}), ask({commit!r})
assert commit["hookSpecificOutput"]["permissionDecision"] == "deny"  # only the end of the review is free
print("I may not stop yet" if stop else "Fine\\nVERDICT: PASS\\nSUMMARY: ok")
"""]
    rc, verdict = blind_review.run_blind_review(temp_repo, reviewer_cmd=reviewer)
    assert (rc, verdict["verdict"]) == (0, "PASS"), verdict
    # Everybody else is still stopped without a verdict.
    harness.verdict_path(temp_repo, "feat/test-fix").unlink()
    assert harness.evaluate_hook(json.loads(stop))["decision"] == "block"


@pytest.mark.parametrize("script", [
    "print('No verdict at all')",
    "print('VERDICT: maybe')",
    "print('VERDICT: PASS'); sys.exit(1)",
    "open('device/rec.c', 'w').write('changed'); print('VERDICT: PASS')",
])
def test_a_review_without_a_clear_verdict_is_no_strike_and_no_pass(temp_repo: Path, script: str) -> None:
    (temp_repo / "device" / "rec.c").write_text("int ok = 2;\n", encoding="utf-8")
    (temp_repo / "src" / "app.py").write_text("print('two')\n", encoding="utf-8")
    _write_gate(temp_repo)
    cmd = [sys.executable, "-c", "import sys; sys.stdin.read(); " + script]
    rc, verdict = blind_review.run_blind_review(temp_repo, reviewer_cmd=cmd)
    assert rc == 3 and verdict["verdict"] == "NONE" and verdict["recorded_strikes"] == {}
    assert harness.load_strikes(temp_repo) == {}
    res = harness.evaluate_hook(_ag_pretool(temp_repo, "run_command", {"CommandLine": 'git commit -m "x"'}))
    assert res["decision"] == "deny" and "not PASS" in res["reason"]


@pytest.mark.parametrize("changes,missing", [
    *[({k.replace(" ", "_"): v}, k) for k in EVIDENCE for v in (None, "", "TBD", "none", "<!-- to do -->", "```\n```", "...")],
    ({"Result": "it works"}, "Result"), ({"Weak_case": "not needed"}, "Weak case"), ({"Not_proven": "nothing"}, "Not proven"), ({"Result": EVIDENCE["Command"]}, "Result"),
    ({"diff": "0" * 64}, "Diff"), ({"diff": "TBD"}, "Diff"),
])
def test_a_review_without_evidence_fails_before_the_reviewer_is_asked(temp_repo: Path, changes: dict[str, str | None], missing: str) -> None:
    (temp_repo / "device" / "rec.c").write_text("int ok = 2;\n", encoding="utf-8")
    _write_gate(temp_repo, **changes)
    asked = temp_repo / "asked"
    rc, verdict = blind_review.run_blind_review(temp_repo, reviewer_cmd=[sys.executable, "-c", f"open({str(asked)!r}, 'w'); print('VERDICT: PASS')"])
    assert rc == 2 and verdict["verdict"] == "FAIL" and missing in str(verdict["summary"])
    assert not asked.exists()
    assert harness.load_strikes(temp_repo) == {} == verdict["recorded_strikes"]  # missing paper is no fault in the code
    assert _commit(temp_repo)["decision"] == "deny"


def test_a_gate_file_from_before_the_evidence_section_fails_with_a_hint(temp_repo: Path) -> None:
    (temp_repo / "device" / "rec.c").write_text("int ok = 2;\n", encoding="utf-8")
    gpath = _write_gate(temp_repo)
    gpath.write_text(VALID_GATE.format(branch="feat/test-fix"), encoding="utf-8")
    rc, verdict = blind_review.run_blind_review(temp_repo, reviewer_cmd=PASS_CMD)
    assert rc == 2 and "## 5. Evidence" in str(verdict["summary"])
    assert harness.evaluate_hook(_ag_pretool(temp_repo, "edit_file", {"Path": str(temp_repo / "src" / "app.py")}))["decision"] == "allow"  # editing needs no evidence yet


def test_the_reviewer_reads_the_evidence_and_may_refuse_it(temp_repo: Path) -> None:
    (temp_repo / "device" / "rec.c").write_text("int ok = 2;\n", encoding="utf-8")
    _write_gate(temp_repo)
    script = f"""
import sys
sys.stdin.reconfigure(encoding="utf-8")
body = sys.stdin.read()
assert all(x in body for x in {[*EVIDENCE.values()]!r})
print("The weak case is not weak\\nVERDICT: FAIL\\nFAILING_FILES: evidence\\nSUMMARY: the weak case is missing")
"""
    rc, verdict = blind_review.run_blind_review(temp_repo, reviewer_cmd=[sys.executable, "-c", script])
    assert rc == 2 and verdict["summary"] == "the weak case is missing"
    assert verdict["recorded_strikes"] == {"evidence": 1}  # no strike on the code
    assert _commit(temp_repo)["decision"] == "deny"


def test_a_pass_belongs_to_the_code_and_to_its_evidence(temp_repo: Path) -> None:
    rec = temp_repo / "device" / "rec.c"
    rec.write_text("int ok = 2;\n", encoding="utf-8")
    _write_gate(temp_repo)
    assert blind_review.run_blind_review(temp_repo, reviewer_cmd=PASS_CMD)[0] == 0
    assert _commit(temp_repo)["decision"] == "allow"
    _write_gate(temp_repo, Result="13 clips played, 0 refused")
    res = _commit(temp_repo)
    assert res["decision"] == "deny" and "STALE" in str(res["reason"])
    _write_gate(temp_repo)
    old = harness.compute_diff_sha(temp_repo)
    rec.write_text("int ok = 3;\n", encoding="utf-8")
    _write_gate(temp_repo, diff=old)  # the code was changed, and nothing was run again
    rc, verdict = blind_review.run_blind_review(temp_repo, reviewer_cmd=PASS_CMD)
    assert rc == 2 and "Diff" in str(verdict["summary"]) and _commit(temp_repo)["decision"] == "deny"


@pytest.mark.parametrize("script", ["import time; print('VERDICT: PASS', flush=True); time.sleep(60)", "sys.exit(1)", "print('VERDICT: PASS'); sys.exit(1)", "raise SystemError",
                                    "p = next(__import__('pathlib').Path('.agents/gates').glob('*.md')); p.write_text(p.read_text() + 'x'); print('VERDICT: PASS')"])
def test_a_reviewer_that_crashes_or_takes_too_long_is_never_a_pass(temp_repo: Path, monkeypatch: pytest.MonkeyPatch, script: str) -> None:
    (temp_repo / "device" / "rec.c").write_text("int ok = 2;\n", encoding="utf-8")
    _write_gate(temp_repo)
    monkeypatch.setattr(blind_review, "_default_reviewer_cmd", lambda: [sys.executable, "-c", "import sys; sys.stdin.read(); " + script])
    assert blind_review.main(["--repo", str(temp_repo), "--timeout", "5"]) not in (0, 2)
    assert harness.load_strikes(temp_repo) == {}
    assert _commit(temp_repo)["decision"] == "deny"


def _run_hook(cmd: str, cwd: Path, payload: dict[str, object], **env: str) -> subprocess.CompletedProcess[str]:
    bash = "C:/Program Files/Git/bin/bash.exe" if os.name == "nt" else "bash"
    return subprocess.run([bash, "-c", cmd], cwd=cwd, env={**os.environ, **env}, input=json.dumps(payload), capture_output=True, text=True, encoding="utf-8", check=False)


@pytest.mark.parametrize("where", ["", "src", "docs/deep er"])
@pytest.mark.parametrize("tree", ["main", "work tree"])
def test_the_hook_command_works_from_any_folder_and_in_a_worktree(temp_repo: Path, tree: str, where: str) -> None:
    """`python tools/...` could not find the file from a subfolder, and then every command was refused."""
    hooks = json.loads((REPO_ROOT / ".claude" / "settings.json").read_text(encoding="utf-8"))["hooks"]
    tools = temp_repo / "tools" / "agent_harness"
    tools.mkdir(parents=True)
    for name in ("harness.py", "blind_review.py"):
        (tools / name).write_bytes((HARNESS_DIR / name).read_bytes())
    _git(temp_repo, "add", "tools")
    _git(temp_repo, "commit", "-m", "tools")
    root = temp_repo
    if tree != "main":
        root = temp_repo.parent / tree
        _git(temp_repo, "worktree", "add", "-b", "other", str(root))
    cwd = root / where
    cwd.mkdir(parents=True, exist_ok=True)
    (root / "src" / "app.py").write_text("print('two')\n", encoding="utf-8")
    for event, tool, args, want in (("PreToolUse", "Bash", {"command": "ls"}, {}), ("PreToolUse", "Bash", {"command": "git commit -m x"}, "deny"), ("Stop", "", {}, "block")):
        for group in hooks[event]:
            for h in group["hooks"]:
                p = _run_hook(h["command"], cwd, {"hook_event_name": event, "cwd": str(cwd), "tool_name": tool, "tool_input": args}, CLAUDE_PROJECT_DIR=str(root))
                assert p.returncode == 0, p.stderr
                answer = json.loads(p.stdout)
                assert answer == want or want in (answer.get("decision"), answer.get("hookSpecificOutput", {}).get("permissionDecision")), answer


def _ask(cwd: Path, tool: str, cmd: str) -> str:
    """What Claude Code gets to hear about a command: the hook runs only for the tools in its settings."""
    groups = json.loads((REPO_ROOT / ".claude" / "settings.json").read_text(encoding="utf-8"))["hooks"]["PreToolUse"]
    if not any(re.fullmatch(g["matcher"], tool) for g in groups):
        return "allow"
    res = harness.evaluate_hook({"hook_event_name": "PreToolUse", "cwd": str(cwd), "tool_name": tool, "tool_input": {"command": cmd}})
    return res.get("hookSpecificOutput", {}).get("permissionDecision", "allow")


COMMITS = [
    "git commit -m x", "git add .; if ($?) { git commit -m x }", "git commit -m @'\nfirst line\n'@",
    "git.exe commit -m x", "GIT.EXE commit -m x", '& "C:\\Program Files\\Git\\cmd\\git.exe" commit -m x', "& 'C:/Program Files/Git/cmd/git.exe' -c user.name='A B' commit -m x",
    'git commit -m "describe --dry-run"', "git commit -m 'what -h does'", "git commit -am x--help", "git commit --dry-run; git commit -m x", "git commit -h\ngit commit -m x",
    "git `\r\n  commit -m x", "git -c a=b \\\n  commit -m x",
]


@pytest.mark.parametrize("tool", ["Bash", "PowerShell"])
@pytest.mark.parametrize("cmd", COMMITS)
def test_a_commit_needs_the_review_however_it_is_written(temp_repo: Path, tool: str, cmd: str) -> None:
    (temp_repo / "device" / "rec.c").write_text("int ok = 2;\n", encoding="utf-8")
    _write_gate(temp_repo)
    assert _ask(temp_repo, tool, cmd) == "deny"
    assert blind_review.run_blind_review(temp_repo, reviewer_cmd=PASS_CMD)[0] == 0
    assert _ask(temp_repo, tool, cmd) == "allow"


@pytest.mark.parametrize("tool", ["Bash", "PowerShell"])
@pytest.mark.parametrize("cmd", [
    "Get-ChildItem src", "Get-Content src/app.py", r".\.venv\Scripts\python.exe -m pytest -v tests", "git status", "git.exe status", "git --no-pager log --grep commit", "git log -1; git diff --stat",
    "git commit --dry-run", "git commit -a --dry-run -m x", "git.exe commit --help", "git commit -h", "python tools/agent_harness/blind_review.py", "", "Write-Output 'digit commit'",
])
def test_normal_commands_are_not_blocked(temp_repo: Path, tool: str, cmd: str) -> None:
    (temp_repo / "device" / "rec.c").write_text("int ok = 2;\n", encoding="utf-8")
    assert _ask(temp_repo, tool, cmd) == "allow"


@pytest.mark.parametrize("cmd", ["Set-Location '{}'; git.exe commit -m x", 'git -C "{}" commit -m x', "git.exe -C '{}' commit -m x"])
def test_a_commit_in_another_folder_is_judged_by_that_folder(temp_repo: Path, tmp_path: Path, cmd: str) -> None:
    other, clean = tmp_path / "my other repo", tmp_path / "no repo"
    shutil.copytree(temp_repo, other)
    clean.mkdir()
    assert _ask(clean, "PowerShell", cmd.format(other)) == "allow"
    (other / "device" / "rec.c").write_text("int ok = 2;\n", encoding="utf-8")
    assert _ask(clean, "PowerShell", cmd.format(other)) == "deny"


@pytest.mark.skipif(os.name != "nt", reason="only Git Bash on Windows writes C:/ as /c/")
@pytest.mark.parametrize("cmd", ["cd {} && git commit -m x", "cd '{}'; git commit -m x", 'git -C "{}" commit -m x', "git -C {} commit -m x"])
@pytest.mark.parametrize("upper", [False, True])
def test_a_folder_written_the_git_bash_way_is_found(temp_repo: Path, tmp_path: Path, cmd: str, upper: bool) -> None:
    clean = tmp_path / "no repo"
    clean.mkdir()
    drive, rest = temp_repo.as_posix().split(":", 1)
    cmd = cmd.format(f"/{drive.upper() if upper else drive.lower()}{rest}")
    assert _ask(clean, "Bash", cmd) == "allow"
    (temp_repo / "device" / "rec.c").write_text("int ok = 2;\n", encoding="utf-8")
    assert _ask(clean, "Bash", cmd) == "deny"


@pytest.mark.parametrize("cmd,want", [
    ("Remove-Item .agents/gates/strikes.json", "deny"), ("Set-Content .agents\\gates\\x.verdict.json '{}'", "deny"), ("Get-Content .agents/gates/strikes.json", "allow"),
    ('python tools/agent_harness/harness.py strike approve-redesign device/rec.c --note "ok"', "ask"),
])
def test_powershell_meets_the_other_checks_too(temp_repo: Path, cmd: str, want: str) -> None:
    assert _ask(temp_repo, "PowerShell", cmd) == want


def test_a_long_command_is_judged_in_time() -> None:
    """The hook has 15 s for its answer."""
    start = time.monotonic()
    for part in ("git " + "-a " * 4000, "git " + "--no-pager " * 4000, "git commit " + "-a " * 4000, "git commit --dry-run " * 1500, 'git -C "' * 1500, "git -c x='" + "a" * 20000, "git" + " " * 20000, "git -C a\\ " * 2000):
        harness._is_git_commit_cmd(part)
        harness._extract_cmd_dirs(part)
    assert time.monotonic() - start < 5


def test_both_agent_tools_run_the_same_hook(temp_repo: Path) -> None:
    """Claude Code starts a hook wherever the session is, the other tool in the folder of its hook file."""
    claude = json.loads((REPO_ROOT / ".claude" / "settings.json").read_text(encoding="utf-8"))["hooks"]
    other = json.loads((REPO_ROOT / ".agents" / "hooks.json").read_text(encoding="utf-8"))["engineering-gate"]
    assert set(claude) == set(other) - {"enabled"} == {"PreToolUse", "Stop"}
    for event in claude:
        commands = [[h["command"] for g in groups for h in g.get("hooks", [g])] for groups in (claude[event], other[event])]
        assert commands == [['python "${CLAUDE_PROJECT_DIR}/tools/agent_harness/harness.py" hook'], ["python ../tools/agent_harness/harness.py hook"]]
    (temp_repo / "src" / "app.py").write_text("print('two')\n", encoding="utf-8")
    p = _run_hook(commands[1][0], REPO_ROOT / ".agents", _ag_pretool(temp_repo, "run_command", {"CommandLine": "git commit -m x"}))
    assert p.returncode == 0 and json.loads(p.stdout)["decision"] == "deny", p.stderr


def test_the_four_rules_stand_first_in_both_guides() -> None:
    def rules(name: str) -> list[str]:
        lines = [x for x in (REPO_ROOT / name).read_text(encoding="utf-8").splitlines() if x and not x.startswith("<!--")]
        return lines[1:6]
    assert rules("CLAUDE.md") == rules("AGENTS.md") and [x[:5] for x in rules("CLAUDE.md")] == ["> **F", "> 1. ", "> 2. ", "> 3. ", "> 4. "]


def test_harness_cli_clean_under_strict_encoding_warnings(temp_repo: Path) -> None:
    env = dict(os.environ)
    env["PYTHONWARNDEFAULTENCODING"] = "1"
    payload = json.dumps(_ag_pretool(temp_repo, "edit_file", {"Path": str(temp_repo / "src" / "app.py")}))
    proc = subprocess.run(
        [sys.executable, "-W", "error::EncodingWarning", str(HARNESS_DIR / "harness.py"), "hook"],
        cwd=str(temp_repo),
        input=payload,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        encoding="utf-8",
        env=env,
        check=False,
    )
    assert proc.returncode == 0, proc.stderr
    assert json.loads(proc.stdout)["decision"] == "deny"
