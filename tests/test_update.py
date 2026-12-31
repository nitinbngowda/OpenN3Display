# SPDX-License-Identifier: GPL-3.0-or-later
"""The in-app updater: versions, GitHub checks, signatures, downloads, unpacking and pre-flight.

No test reaches GitHub: conftest.py blocks update._urlopen, and these tests answer in its place.
"""

from __future__ import annotations

import ast
from dataclasses import replace
from email.message import Message
import hashlib
import io
import json
import math
import os
from pathlib import Path
import random
import shutil
import subprocess
import sys
from typing import Any
import urllib.error
import urllib.request
import zipfile

import pytest

from openn3display import __version__, bundle, flow, update
from openn3display.config import StreamConfig, load_settings
from openn3display.update import UpdateError

REPO = Path(__file__).resolve().parents[1]
REAL_URLOPEN = update._urlopen  # conftest.py replaces it in every test
NEW = "9.0.0"
TAG = f"v{NEW}"
DL = update.DOWNLOAD_PREFIX + TAG + "/"


# ------------------------------------------------------------------ RSA test keys (never release keys)

_SMALL = [p for p in range(3, 2000) if all(p % q for q in range(2, int(p**0.5) + 1))]


def _probable_prime(n: int, rng: random.Random) -> bool:
    d, s = n - 1, 0
    while d % 2 == 0:
        d, s = d // 2, s + 1
    for _ in range(24):
        x = pow(rng.randrange(2, n - 2), d, n)
        if x in (1, n - 1):
            continue
        for _ in range(s - 1):
            x = pow(x, 2, n)
            if x == n - 1:
                break
        else:
            return False
    return True


def _prime(bits: int, rng: random.Random) -> int:
    while True:
        c = rng.getrandbits(bits) | (3 << (bits - 2)) | 1
        if all(c % p for p in _SMALL) and _probable_prime(c, rng):
            return c


def _keypair(seed: int, bits: int = 3072) -> tuple[int, int]:
    rng = random.Random(seed)
    while True:
        p, q = _prime(bits // 2, rng), _prime(bits // 2, rng)
        lam = (p - 1) * (q - 1) // math.gcd(p - 1, q - 1)
        if p != q and math.gcd(update.KEY_EXPONENT, lam) == 1:
            return p * q, pow(update.KEY_EXPONENT, -1, lam)


def _sign(key: tuple[int, int], data: bytes) -> bytes:
    n, d = key
    k = (n.bit_length() + 7) // 8
    t = update._SHA256_DIGEST_INFO + hashlib.sha256(data).digest()
    em = b"\x00\x01" + b"\xff" * (k - len(t) - 3) + b"\x00" + t
    return pow(int.from_bytes(em, "big"), d, n).to_bytes(k, "big")


@pytest.fixture(scope="module")
def keys() -> dict[str, tuple[int, int]]:
    return {"primary": _keypair(1), "spare": _keypair(2), "stranger": _keypair(3)}


@pytest.fixture
def trusted(keys: dict[str, tuple[int, int]], monkeypatch: pytest.MonkeyPatch) -> dict[str, tuple[int, int]]:
    monkeypatch.setattr(update, "PUBLIC_KEYS", (keys["primary"][0], keys["spare"][0]))
    return keys


# ------------------------------------------------------------------ A stand-in for GitHub


class Resp(io.BytesIO):
    def __init__(self, body: bytes = b"", headers: dict[str, str] | None = None) -> None:
        super().__init__(body)
        self.headers = Message()
        for k, v in (headers or {}).items():
            self.headers[k] = v


def http_error(url: str, code: int, headers: dict[str, str] | None = None) -> urllib.error.HTTPError:
    msg = Message()
    for k, v in (headers or {}).items():
        msg[k] = v
    return urllib.error.HTTPError(url, code, "answer", msg, None)


class GitHub:
    """Answers update._urlopen from a table: URL -> bytes, (bytes, headers), an exception, or a function."""

    def __init__(self, monkeypatch: pytest.MonkeyPatch) -> None:
        self.routes: dict[str, Any] = {}
        self.calls: list[tuple[str, dict[str, str]]] = []
        monkeypatch.setattr(update, "_urlopen", self.open)

    def open(self, url: str, headers: dict[str, str], timeout: float) -> Resp:
        assert url.startswith("https://") and timeout > 0
        self.calls.append((url, dict(headers)))
        answer = self.routes.get(url)
        if answer is None:
            raise http_error(url, 404)
        if callable(answer):
            answer = answer(headers)
        if isinstance(answer, BaseException):
            raise answer
        body, extra = answer if isinstance(answer, tuple) else (answer, {})
        return Resp(body, extra)


@pytest.fixture
def gh(monkeypatch: pytest.MonkeyPatch) -> GitHub:
    return GitHub(monkeypatch)


def release_json(version: str = NEW, *, prerelease: bool = False, draft: bool = False,
                 assets: tuple[str, ...] = (update.ASSET_PORTABLE, update.ASSET_SINGLE, update.SUMS_NAME,
                                            update.SIG_NAME), sizes: dict[str, int] | None = None) -> dict[str, Any]:
    tag = f"v{version}"
    return {
        "tag_name": tag, "draft": draft, "prerelease": prerelease, "body": "## What's new\n- Faster",
        "html_url": f"https://github.com/{update.REPO}/releases/tag/{tag}",
        "assets": [{"name": a, "browser_download_url": f"{update.DOWNLOAD_PREFIX}{tag}/{a}",
                    "size": (sizes or {}).get(a, 1)} for a in assets],
    }


# ------------------------------------------------------------------ Versions


@pytest.mark.parametrize("order", [
    ["0.4.2", "0.5.0a1", "0.5.0a2", "0.5.0b1", "0.5.0rc1", "0.5.0rc2", "0.5.0", "0.5.1a1", "0.5.1", "0.10.0", "1.0"],
])
def test_prereleases_sort_below_their_release(order: list[str]) -> None:
    shuffled = order[::-1]
    assert sorted(shuffled, key=update.version_key) == order
    assert update.version_key("0.5.0rc1") < update.version_key("0.5.0")
    assert update.version_key("v0.5.0") == update.version_key("0.5.0") == update.version_key("0.5")


@pytest.mark.parametrize("bad", ["", "latest", "0.5.0-rc1", "0.5.0.dev1", "1.2.3.4.5", "0.5.0rc"])
def test_text_that_is_no_version_sorts_below_every_version(bad: str) -> None:
    assert not update.is_version(bad)
    assert update.version_key(bad) < update.version_key("0.0.0a0")


def test_goggles_with_a_release_candidate_are_not_newer_than_its_release(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr(bundle, "__version__", "0.5.0")
    assert not bundle.Installed("older", "same", version="0.5.0rc1").newer  # was newer with the old digits-only key
    assert bundle.Installed("older", "same", version="0.5.1a1").newer
    assert not bundle.Installed("older", "same", version="").newer


# ------------------------------------------------------------------ Signatures


def test_signature_by_the_primary_or_the_spare_key(trusted: dict[str, tuple[int, int]]) -> None:
    data = b"# OpenN3Display 9.0.0\n"
    assert update.signed_by_us(data, _sign(trusted["primary"], data))
    assert update.signed_by_us(data, _sign(trusted["spare"], data))


def test_signature_refused_for_changed_data_or_another_key(trusted: dict[str, tuple[int, int]]) -> None:
    data = b"# OpenN3Display 9.0.0\nabc\n"
    sig = _sign(trusted["primary"], data)
    assert not update.signed_by_us(data + b" ", sig)
    assert not update.signed_by_us(data, sig[:-1] + bytes([sig[-1] ^ 1]))
    assert not update.signed_by_us(data, sig[1:])
    assert not update.signed_by_us(data, b"")
    assert not update.signed_by_us(data, _sign(trusted["stranger"], data))


def test_no_release_keys_means_nothing_is_trusted(keys: dict[str, tuple[int, int]]) -> None:
    assert len(update.PUBLIC_KEYS) == 2
    assert all(k.bit_length() >= update.MIN_KEY_BITS for k in update.PUBLIC_KEYS)
    data = b"# OpenN3Display 9.0.0\n"
    assert not update.signed_by_us(data, _sign(keys["primary"], data), keys=())
    assert not update.signed_by_us(data, _sign(keys["primary"], data))  # test key != shipped release keys


def test_keys_shorter_than_3072_bits_are_refused() -> None:
    small = _keypair(4, bits=1024)
    data = b"x"
    assert not update.signed_by_us(data, _sign(small, data), keys=(small[0],))


def test_signature_from_openssl_is_accepted(tmp_path: Path) -> None:
    """The verifier reads what tools/sign_release.ps1 makes with ``openssl dgst -sha256 -sign``."""
    git = Path(os.environ.get("ProgramFiles", r"C:\Program Files")) / "Git"
    ssl = shutil.which("openssl") or next((p for p in (git / "mingw64" / "bin" / "openssl.exe",
                                                       git / "usr" / "bin" / "openssl.exe") if p.is_file()), None)
    if not ssl:
        pytest.skip("openssl not installed")
    key, data, sig = tmp_path / "k.pem", tmp_path / "SHA256SUMS.txt", tmp_path / "SHA256SUMS.txt.sig"
    data.write_bytes(b"# OpenN3Display 9.0.0\n" + b"0" * 64 + b"  a.zip\n")
    run = lambda *a: subprocess.run([str(ssl), *a], capture_output=True, text=True, check=True)  # noqa: E731
    run("genpkey", "-algorithm", "RSA", "-pkeyopt", "rsa_keygen_bits:3072", "-out", str(key))
    run("dgst", "-sha256", "-sign", str(key), "-out", str(sig), str(data))
    modulus = int(run("rsa", "-in", str(key), "-noout", "-modulus").stdout.strip().split("=", 1)[1], 16)
    assert update.signed_by_us(data.read_bytes(), sig.read_bytes(), keys=(modulus,))
    assert not update.signed_by_us(data.read_bytes() + b"\n", sig.read_bytes(), keys=(modulus,))


def _sums(version: str, files: dict[str, bytes]) -> bytes:
    lines = [f"# OpenN3Display {version}"] + [f"{hashlib.sha256(b).hexdigest()}  {n}" for n, b in files.items()]
    return ("\n".join(lines) + "\n").encode()


def test_signed_list_names_its_files(trusted: dict[str, tuple[int, int]]) -> None:
    data = _sums(NEW, {"a.zip": b"a"})
    assert update.verify_sums(data, _sign(trusted["spare"], data), NEW, "0.4.2") == {
        "a.zip": hashlib.sha256(b"a").hexdigest()}


def test_an_old_signed_list_is_not_accepted_for_a_new_tag(trusted: dict[str, tuple[int, int]]) -> None:
    old = _sums("0.4.0", {"a.zip": b"a"})
    with pytest.raises(UpdateError, match="another version"):
        update.verify_sums(old, _sign(trusted["primary"], old), NEW, "0.4.2")


def test_an_old_release_is_not_installed_again(trusted: dict[str, tuple[int, int]]) -> None:
    for version in ("0.4.0", "0.4.2", "0.4.2rc1"):
        data = _sums(version, {"a.zip": b"a"})
        with pytest.raises(UpdateError, match="isn't newer"):
            update.verify_sums(data, _sign(trusted["primary"], data), version, "0.4.2")


def test_unsigned_list_is_refused_before_it_is_read(trusted: dict[str, tuple[int, int]]) -> None:
    data = _sums(NEW, {"a.zip": b"a"})
    with pytest.raises(UpdateError, match="isn't signed"):
        update.verify_sums(data, _sign(trusted["stranger"], data), NEW, "0.4.2")


# ------------------------------------------------------------------ Checking GitHub


def test_a_newer_release_is_found_and_its_etag_kept(gh: GitHub) -> None:
    gh.routes[update.LATEST_URL] = (json.dumps(release_json()).encode(), {"ETag": '"abc"'})
    res = update.check("stable", "0.4.2", now=1000.0)
    assert res.status == "available" and res.release is not None and res.release.version == NEW
    assert res.release.assets[update.ASSET_PORTABLE][0] == DL + update.ASSET_PORTABLE
    url, headers = gh.calls[0]
    assert headers["User-Agent"] == f"OpenN3Display/{__version__}"
    assert headers["Accept"] == "application/vnd.github+json" and "If-None-Match" not in headers
    state = json.loads((update.state_dir() / update.STATE_NAME).read_text(encoding="utf-8"))
    assert state["etag"]["stable"] == '"abc"' and state["checked_at"]["stable"] == 1000.0


def test_not_modified_answers_from_the_cache(gh: GitHub) -> None:
    gh.routes[update.LATEST_URL] = (json.dumps(release_json()).encode(), {"ETag": '"abc"'})
    update.check("stable", "0.4.2", now=1000.0)
    gh.routes[update.LATEST_URL] = lambda h: http_error(update.LATEST_URL, 304) if h.get("If-None-Match") == '"abc"' \
        else AssertionError("no ETag sent")
    res = update.check("stable", "0.4.2", now=2000.0)
    assert res.status == "available" and res.release is not None and res.release.version == NEW


def test_up_to_date_and_no_release_yet(gh: GitHub) -> None:
    gh.routes[update.LATEST_URL] = json.dumps(release_json("0.4.2")).encode()
    assert update.check("stable", "0.4.2").status == "current"
    gh.routes[update.LATEST_URL] = http_error(update.LATEST_URL, 404)
    res = update.check("stable", "0.4.2")
    assert res.status == "none" and res.release is None


@pytest.mark.parametrize(("code", "headers", "wait"), [
    (403, {"X-RateLimit-Remaining": "0", "X-RateLimit-Reset": "4600"}, 3600.0),
    (429, {"Retry-After": "120"}, 120.0),
    (403, {}, 900.0),
])
def test_rate_limits_are_respected(gh: GitHub, code: int, headers: dict[str, str], wait: float) -> None:
    gh.routes[update.LATEST_URL] = http_error(update.LATEST_URL, code, headers)
    res = update.check("stable", "0.4.2", now=1000.0)
    assert res.status == "limited"
    assert update.load_state()["not_before"] == pytest.approx(1000.0 + wait)
    gh.calls.clear()
    assert update.check("stable", "0.4.2", now=1000.0 + wait - 1).status == "limited"
    assert gh.calls == []  # not asked again before GitHub said so


def test_offline_is_quiet(gh: GitHub) -> None:
    gh.routes[update.LATEST_URL] = urllib.error.URLError("getaddrinfo failed")
    res = update.check("stable", "0.4.2")
    assert res.status == "offline" and "getaddrinfo failed" in res.message
    gh.routes[update.LATEST_URL] = TimeoutError("timed out")
    assert update.check("stable", "0.4.2").status == "offline"


def test_garbage_and_server_errors_are_errors(gh: GitHub) -> None:
    gh.routes[update.LATEST_URL] = b"<html>"
    assert update.check("stable", "0.4.2").status == "error"
    gh.routes[update.LATEST_URL] = http_error(update.LATEST_URL, 500)
    assert update.check("stable", "0.4.2").status == "error"
    gh.routes[update.LATEST_URL] = UpdateError("Refused a redirect to http://x: only HTTPS is allowed.")
    assert update.check("stable", "0.4.2").status == "error"


def test_manual_check_at_most_once_a_minute(gh: GitHub) -> None:
    gh.routes[update.LATEST_URL] = json.dumps(release_json()).encode()
    assert update.check("stable", "0.4.2", manual=True, now=1000.0).status == "available"
    assert update.check("stable", "0.4.2", manual=True, now=1030.0).status == "limited"
    assert len(gh.calls) == 1
    assert update.check("stable", "0.4.2", manual=True, now=1061.0).status == "available"


def test_prerelease_channel_takes_the_highest_including_final_releases(gh: GitHub) -> None:
    gh.routes[update.LIST_URL] = json.dumps([
        release_json("9.1.0rc1", prerelease=True), release_json("9.1.0"), release_json("9.2.0b1", prerelease=True,
                                                                                         draft=True),
        {"tag_name": "nightly"}, release_json("9.0.5", prerelease=True),
    ]).encode()
    res = update.check("prerelease", "0.4.2")
    assert res.status == "available" and res.release is not None and res.release.version == "9.1.0"
    gh.routes[update.LIST_URL] = json.dumps([release_json("9.1.0rc1", prerelease=True), release_json("9.0.0")]).encode()
    assert update.check("prerelease", "0.4.2").release.version == "9.1.0rc1"  # type: ignore[union-attr]


def test_stable_channel_never_takes_a_prerelease(gh: GitHub) -> None:
    gh.routes[update.LATEST_URL] = json.dumps(release_json("9.1.0rc1", prerelease=True)).encode()
    assert update.check("stable", "0.4.2").status == "none"


def test_assets_from_elsewhere_are_ignored() -> None:
    item = release_json()
    item["assets"][0]["browser_download_url"] = "https://evil.example/OpenN3Display-Portable-Windows-x64.zip"
    item["assets"][1]["browser_download_url"] = "http://github.com/" + update.REPO + "/releases/download/v9/x.zip"
    rel = update.pick_release("stable", item)
    assert rel is not None and update.ASSET_PORTABLE not in rel.assets and update.ASSET_SINGLE not in rel.assets


def test_redirects_to_plain_http_are_refused() -> None:
    handler = update._HttpsOnlyRedirect()
    req = urllib.request.Request("https://github.com/x")
    with pytest.raises(UpdateError, match="only HTTPS"):
        handler.redirect_request(req, None, 302, "Found", Message(), "http://objects.example/x?sig=1")
    ok = handler.redirect_request(req, None, 302, "Found", Message(), "https://objects.githubusercontent.com/x")
    assert ok is not None and ok.full_url.startswith("https://")
    with pytest.raises(UpdateError, match="only HTTPS"):
        REAL_URLOPEN("http://api.github.com/repos/x", {}, 1.0)


# ------------------------------------------------------------------ Download


def test_download_with_a_wrong_checksum_leaves_nothing(gh: GitHub, tmp_path: Path) -> None:
    gh.routes[DL + "a.zip"] = b"evil"
    dest = tmp_path / "a.zip"
    with pytest.raises(UpdateError, match="doesn't match its checksum"):
        update.download(DL + "a.zip", dest, hashlib.sha256(b"good").hexdigest(), size=4)
    assert not dest.exists() and not (tmp_path / "a.zip.part").exists()


def test_download_is_capped(gh: GitHub, tmp_path: Path) -> None:
    gh.routes[DL + "a.zip"] = b"x" * 5000
    with pytest.raises(UpdateError, match="larger than"):
        update.download(DL + "a.zip", tmp_path / "a.zip", "0" * 64, limit=4096)
    assert list(tmp_path.iterdir()) == []


def test_download_reports_progress_and_renames(gh: GitHub, tmp_path: Path) -> None:
    body = os.urandom(3 << 20)
    gh.routes[DL + "a.zip"] = body
    seen: list[int] = []
    update.download(DL + "a.zip", tmp_path / "a.zip", hashlib.sha256(body).hexdigest(), size=len(body),
                    progress=seen.append)
    assert (tmp_path / "a.zip").read_bytes() == body and seen == sorted(seen) and seen[-1] == 99


# ------------------------------------------------------------------ ZIP and FILES.sha256


def make_zip(path: Path, files: dict[str, bytes], *, listing: dict[str, bytes] | None = None,
             extra: dict[str, bytes] | None = None, prefix: str = "OpenN3Display/") -> Path:
    """A package like build_exe.ps1 makes: everything under OpenN3Display/ plus FILES.sha256."""
    listed = files if listing is None else listing
    text = "".join(f"{hashlib.sha256(b).hexdigest()}  {n}\n" for n, b in sorted(listed.items()))
    with zipfile.ZipFile(path, "w") as zf:
        for name, data in {**files, update.FILES_NAME: text.encode()}.items():
            zf.writestr(prefix + name, data)
        for name, data in (extra or {}).items():
            zf.writestr(name, data)
    return path


APP = {"OpenN3Display.exe": b"MZ new", "_internal/base_library.zip": b"lib", "bin/adb.exe": b"adb"}


@pytest.mark.parametrize("name", [
    "OpenN3Display/../evil.txt", "../evil.txt", "/evil.txt", "C:/evil.txt", "OpenN3Display/C:evil",
    "Other/evil.txt", "OpenN3Display2/evil.txt", "evil.txt", "OpenN3Display/a/./b", "OpenN3Display//b",
    "OpenN3Display\\..\\evil.txt", "OpenN3Display/nul.txt", "OpenN3Display/dots...", "OpenN3Display/x\x01",
])
def test_unsafe_zip_paths_are_refused_before_anything_is_written(tmp_path: Path, name: str) -> None:
    z = make_zip(tmp_path / "u.zip", APP, extra={name: b"x"})
    dest = tmp_path / "OpenN3Display.new"
    with pytest.raises(UpdateError):
        update.extract(z, dest)
    assert not dest.exists() and not (tmp_path / "evil.txt").exists()


def test_links_in_the_zip_are_refused(tmp_path: Path) -> None:
    z = tmp_path / "l.zip"
    make_zip(z, APP)
    with zipfile.ZipFile(z, "a") as zf:
        info = zipfile.ZipInfo("OpenN3Display/link")
        info.external_attr = (0o120777 << 16)
        zf.writestr(info, "../../Windows")
    with pytest.raises(UpdateError, match="Link"):
        update.extract(z, tmp_path / "new")


def test_good_package_unpacks_and_matches_its_list(tmp_path: Path) -> None:
    files = update.extract(make_zip(tmp_path / "g.zip", APP), tmp_path / "new")
    assert set(files) == set(APP)
    assert (tmp_path / "new" / "bin" / "adb.exe").read_bytes() == b"adb"


@pytest.mark.parametrize(("listing", "why"), [
    ({**APP, "bin/adb.exe": b"other"}, "doesn't match its checksum"),
    ({k: v for k, v in APP.items() if k != "bin/adb.exe"}, r"extra: \['bin/adb.exe'\]"),
    ({**APP, "bin/missing.dll": b"m"}, r"missing: \['bin/missing.dll'\]"),
])
def test_files_that_differ_from_the_list_are_refused(tmp_path: Path, listing: dict[str, bytes], why: str) -> None:
    with pytest.raises(UpdateError, match=why):
        update.extract(make_zip(tmp_path / "b.zip", APP, listing=listing), tmp_path / "new")


def test_unsafe_paths_in_the_list_are_refused() -> None:
    for bad in ("../x", "/x", "a\\b", "C:/x", "a/../../x"):
        with pytest.raises(UpdateError):
            update.parse_files(f"{'0' * 64}  {bad}\n")
    with pytest.raises(UpdateError, match="twice"):
        update.parse_files(f"{'0' * 64}  a\n{'1' * 64}  A\n")


# ------------------------------------------------------------------ Layout and pre-flight


def portable(tmp_path: Path, name: str = "OpenN3Display") -> update.Layout:
    target = tmp_path / name
    (target / "_internal").mkdir(parents=True)
    old = {"OpenN3Display.exe": b"MZ old", "_internal/base_library.zip": b"old lib"}
    for rel, data in old.items():
        (target / rel).write_bytes(data)
    (target / update.FILES_NAME).write_text(
        "".join(f"{hashlib.sha256(b).hexdigest()}  {n}\n" for n, b in old.items()), encoding="utf-8")
    return update.Layout("portable", target, target / "OpenN3Display.exe")


def test_layout_is_told_apart(tmp_path: Path) -> None:
    exe = tmp_path / "App" / "OpenN3Display.exe"
    assert update.detect_layout(frozen=False).kind == "source"
    lay = update.detect_layout(frozen=True, executable=str(exe), meipass=str(exe.parent / "_internal"))
    assert (lay.kind, lay.target, lay.asset) == ("portable", exe.parent.resolve(), update.ASSET_PORTABLE)
    assert lay.new.name == "App.new" and lay.prev.name == "App.prev" and lay.failed.name == "App.failed"
    one = update.detect_layout(frozen=True, executable=str(exe), meipass=str(tmp_path / "Temp" / "_MEI123"))
    assert (one.kind, one.target, one.asset) == ("single", exe.resolve(), update.ASSET_SINGLE)
    assert one.new.name == "OpenN3Display.exe.new"
    # A single .exe right in the user's folder, or in the drive's root, has its temporary folder somewhere below it.
    for folder in (tmp_path, Path(tmp_path.anchor)):
        low = update.detect_layout(frozen=True, executable=str(folder / "OpenN3Display.exe"),
                                   meipass=str(tmp_path / "AppData" / "Local" / "Temp" / "_MEI123"))
        assert (low.kind, low.target) == ("single", (folder / "OpenN3Display.exe").resolve())


def test_a_copy_left_in_prev_offers_to_move_back(tmp_path: Path) -> None:
    lay = portable(tmp_path, "OpenN3Display.prev")
    assert lay.recovery_target() == tmp_path / "OpenN3Display"
    (tmp_path / "OpenN3Display").mkdir()
    assert lay.recovery_target() is None


def test_preflight(tmp_path: Path) -> None:
    lay = portable(tmp_path)
    assert update.preflight(lay, backup_dir=str(tmp_path / "backup")) == (True, "")
    ok, why = update.preflight(lay, backup_dir=str(lay.target / "n3-backup"))
    assert not ok and "inside the app folder" in why
    # the same folder spelled another way; only Windows ignores case
    same = str(lay.target).upper() if sys.platform == "win32" else str(lay.target)
    ok, why = update.preflight(lay, backup_dir=os.path.join(same, ".", "x"))
    assert not ok
    assert update.preflight(lay, busy="Stop streaming first.") == (False, "Stop streaming first.")
    assert not update.preflight(update.detect_layout(frozen=False))[0]
    # the folder next to it is not the app folder
    assert update.preflight(lay, backup_dir=str(tmp_path / "OpenN3Display-backup"))[0]


def test_preflight_needs_free_space(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    lay = portable(tmp_path)
    monkeypatch.setattr(update.shutil, "disk_usage", lambda _p: shutil._ntuple_diskusage(1, 1, 10 << 20))  # type: ignore[attr-defined]
    ok, why = update.preflight(lay)
    assert not ok and "500 MB" in why


def test_leftovers_from_an_earlier_update_go_but_foreign_folders_stay(tmp_path: Path) -> None:
    lay = portable(tmp_path)
    shutil.copytree(lay.target, lay.prev)
    update.clear_leftovers(lay)
    assert not lay.prev.exists()
    lay.new.mkdir()
    (lay.new / "my-notes.txt").write_text("mine")
    with pytest.raises(UpdateError, match="in the way"):
        update.clear_leftovers(lay)
    assert (lay.new / "my-notes.txt").exists()


# ------------------------------------------------------------------ The whole download


def publish(gh: GitHub, keys: dict[str, tuple[int, int]], tmp_path: Path, asset: str, files: dict[str, bytes],
            version: str = NEW, key: str = "primary") -> update.Release:
    z = make_zip(tmp_path / asset, files).read_bytes()
    sums = _sums(version, {asset: z})
    base = update.DOWNLOAD_PREFIX + f"v{version}/"
    gh.routes.update({base + asset: z, base + update.SUMS_NAME: sums, base + update.SIG_NAME: _sign(keys[key], sums)})
    return update.Release(version, f"v{version}", assets={
        asset: (base + asset, len(z)), update.SUMS_NAME: (base + update.SUMS_NAME, len(sums)),
        update.SIG_NAME: (base + update.SIG_NAME, 384)})


def test_portable_update_is_unpacked_next_to_the_app_with_the_users_files(
        gh: GitHub, trusted: dict[str, tuple[int, int]], tmp_path: Path) -> None:
    lay = portable(tmp_path / "apps")
    (lay.target / "my presets.json").write_text("{}")  # added by the user, not in FILES.sha256
    rel = publish(gh, trusted, tmp_path, update.ASSET_PORTABLE, APP, key="spare")
    assert update.can_install(lay, rel)
    prepared = update.prepare(rel, lay, current="0.4.2")
    assert prepared.user_files == ("my presets.json",)
    assert (lay.new / "OpenN3Display.exe").read_bytes() == b"MZ new"
    assert (lay.new / "my presets.json").read_text() == "{}"
    assert (lay.target / "OpenN3Display.exe").read_bytes() == b"MZ old"  # nothing else changed
    assert not (update.state_dir() / "download").exists()


def test_single_exe_update_is_put_next_to_the_exe(gh: GitHub, trusted: dict[str, tuple[int, int]],
                                                  tmp_path: Path) -> None:
    exe = tmp_path / "Downloads" / "OpenN3Display.exe"
    exe.parent.mkdir()
    exe.write_bytes(b"MZ old")
    lay = update.Layout("single", exe, exe)
    rel = publish(gh, trusted, tmp_path, update.ASSET_SINGLE, {"OpenN3Display.exe": b"MZ one", "LICENSE": b"GPL"})
    update.prepare(rel, lay, current="0.4.2")
    assert lay.new.read_bytes() == b"MZ one" and exe.read_bytes() == b"MZ old"
    assert sorted(p.name for p in exe.parent.iterdir()) == ["OpenN3Display.exe", "OpenN3Display.exe.new"]


def test_a_tampered_download_changes_nothing(gh: GitHub, trusted: dict[str, tuple[int, int]], tmp_path: Path) -> None:
    lay = portable(tmp_path / "apps")
    rel = publish(gh, trusted, tmp_path, update.ASSET_PORTABLE, APP)
    gh.routes[rel.assets[update.ASSET_PORTABLE][0]] = make_zip(tmp_path / "evil.zip", {**APP, "x.dll": b"x"}).read_bytes()
    with pytest.raises(UpdateError, match="checksum|bytes"):
        update.prepare(rel, lay, current="0.4.2")
    assert not lay.new.exists() and (lay.target / "OpenN3Display.exe").read_bytes() == b"MZ old"


def test_a_list_signed_by_someone_else_changes_nothing(gh: GitHub, trusted: dict[str, tuple[int, int]],
                                                       tmp_path: Path) -> None:
    lay = portable(tmp_path / "apps")
    rel = publish(gh, trusted, tmp_path, update.ASSET_PORTABLE, APP, key="stranger")
    with pytest.raises(UpdateError, match="isn't signed"):
        update.prepare(rel, lay, current="0.4.2")
    assert not lay.new.exists()
    assert not any(DL + update.ASSET_PORTABLE == url for url, _h in gh.calls)  # the ZIP was never fetched


def test_without_release_keys_the_app_only_points_to_the_releases_page(
    gh: GitHub, tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.setattr(update, "PUBLIC_KEYS", ())
    lay = portable(tmp_path / "apps")
    rel = update.Release(NEW, TAG, assets={n: (DL + n, 1) for n in (update.ASSET_PORTABLE, update.SUMS_NAME,
                                                                      update.SIG_NAME)})
    assert not update.can_install(lay, rel)
    with pytest.raises(UpdateError, match="no release key"):
        update.prepare(rel, lay, current="0.4.2")
    assert gh.calls == []


# ------------------------------------------------------------------ Hand-over to the helper


def test_swap_job_names_every_path_and_waits_for_the_right_processes(tmp_path: Path) -> None:
    lay = portable(tmp_path / "apps")
    lay.new.mkdir()
    started: list[tuple[Path, Path]] = []
    ready = update.start_swap(update.Prepared(lay, NEW), pids=(11,), names=("OpenN3Display",),
                              launch=lambda s, j: started.append((s, j)))
    script, job_path = started[0]
    job = json.loads(job_path.read_text(encoding="utf-8"))
    assert script.read_bytes() == (REPO / "src/openn3display/update_swap.ps1").read_bytes()
    assert (job["mode"], job["kind"], job["version"], job["old_version"]) == ("update", "portable", NEW, __version__)
    assert job["target"] == str(lay.target) and job["new"] == str(lay.new) and job["prev"] == str(lay.prev)
    assert job["exe"] == str(lay.target / "OpenN3Display.exe") and job["pids"] == [11]
    assert job["state_dir"] == str(update.state_dir()) and ready == update.state_dir() / "ready"


def test_single_exe_waits_for_the_starter_too(tmp_path: Path) -> None:
    exe = tmp_path / "OpenN3Display.exe"
    assert update.app_pids(update.Layout("single", exe, exe)) == (os.getpid(), os.getppid())
    assert update.app_pids(update.Layout("portable", tmp_path, exe)) == (os.getpid(),)


def test_new_app_reports_healthy_once_and_old_app_reads_the_result(monkeypatch: pytest.MonkeyPatch) -> None:
    d = update.state_dir()
    assert not update.mark_healthy()  # no update waiting
    (d / update.JOB_NAME).write_text(json.dumps({"mode": "update", "version": __version__}), encoding="utf-8")
    assert update.mark_healthy()
    assert (d / update.HEALTHY_NAME).read_text(encoding="utf-8") == __version__
    assert not update.mark_healthy()  # the next start shows nothing
    (d / update.RESULT_NAME).write_text(json.dumps({"status": "rolled_back", "version": NEW}), encoding="utf-8")
    assert update.take_result() == {"status": "rolled_back", "version": NEW}
    assert update.take_result() is None


def test_an_old_app_is_not_taken_for_the_new_one() -> None:
    d = update.state_dir()
    (d / update.JOB_NAME).write_text(json.dumps({"mode": "update", "version": NEW}), encoding="utf-8")
    assert not update.mark_healthy() and not (d / update.HEALTHY_NAME).exists()


# ------------------------------------------------------------------ Never the goggles


def test_update_never_imports_the_goggles_installer() -> None:
    tree = ast.parse((REPO / "src/openn3display/update.py").read_text(encoding="utf-8"))
    names = set()
    for node in ast.walk(tree):
        if isinstance(node, ast.ImportFrom):
            names |= {node.module or ""} | {a.name for a in node.names}
        elif isinstance(node, ast.Import):
            names |= {a.name for a in node.names}
    assert not names & {"install", "analog", "device", "Installer", "AnalogController", "bundle", "mod_manager"}
    code = ("import sys, openn3display.update; "
            "print(sorted(m for m in sys.modules if m.startswith('openn3display')))")
    out = subprocess.run([sys.executable, "-c", code], capture_output=True, text=True, cwd=REPO, check=True,
                         env={**os.environ, "PYTHONPATH": str(REPO / "src")}).stdout
    assert "openn3display.install" not in out and "openn3display.analog" not in out
    assert "openn3display.device" not in out and "openn3display.update" in out


# ------------------------------------------------------------------ Window wording and settings


def test_app_update_buttons_never_say_update_now() -> None:
    from openn3display.flow import Model

    for state in ("none", "checking", "available", "downloading", "ready", "failed"):
        for can in (True, False):
            m = Model(app_update=state, app_new_version=NEW, app_can_install=can)  # type: ignore[arg-type]
            row = flow.app_version_row(m)
            banner = flow.update_banner(m)
            labels = [b[0] for b in banner.buttons] if banner else []
            labels += [row.button[0]] if row.button else []
            assert "Update now" not in labels
            if state == "available":
                assert row.button == (("Update app", "app_update") if can else ("Open releases", "open_releases"))
                assert banner and [b[1] for b in banner.buttons] == (
                    ["open_releases", "app_update_later", "app_update"] if can else ["app_update_later", "open_releases"])


def test_downloading_blocks_a_second_update_but_not_reading() -> None:
    from openn3display.flow import Model

    m = Model(app_update="downloading")
    assert not flow.allowed(m, "app_update") and flow.allowed(m, "open_releases")
    assert flow.allowed(Model(stream="live"), "app_update_check")


def test_update_settings_fall_back_when_wrong(tmp_path: Path) -> None:
    assert (StreamConfig().update_checks, StreamConfig().update_channel) == (True, "stable")
    path = tmp_path / "settings.json"
    path.write_text(json.dumps({"update_channel": "nightly", "update_checks": "yes", "fps": 90}), encoding="utf-8")
    warned: list[str] = []
    cfg = load_settings(path, on_warn=warned.append)
    assert (cfg.update_channel, cfg.update_checks, cfg.fps) == ("stable", True, 90)
    assert "update_channel" in warned[0] and "update_checks" in warned[0]
    path.write_text(json.dumps({"update_channel": "prerelease", "update_checks": False}), encoding="utf-8")
    cfg = load_settings(path)
    assert (cfg.update_channel, cfg.update_checks) == ("prerelease", False)


# ------------------------------------------------------------------ The app


def _app(**model: Any) -> Any:
    from fake_app import headless_app

    a = headless_app()
    for k, v in model.items():
        setattr(a.m, k, v)
    a._app_layout = update.Layout("portable", Path("C:/Apps/OpenN3Display"), Path("C:/Apps/OpenN3Display/OpenN3Display.exe"))
    a._app_release, a._app_prepared = None, None
    a.notified = []
    a._notify = lambda title, text, *b, page="": a.notified.append((title, text, b))
    return a


def test_a_new_version_is_announced_every_time_the_app_opens(monkeypatch: pytest.MonkeyPatch) -> None:
    """User, 2026-12-24: nobody should have to open Device and click Check for updates."""
    monkeypatch.setattr(update, "can_install", lambda *a, **k: True)
    rel = update.Release(NEW, TAG, "Faster", assets={})
    for _start in range(2):  # the second start of the same version must announce it again
        a = _app()
        a._app_update_checked(update.Check("available", rel), manual=False)
        banner = flow.update_banner(a.m)
        assert banner and banner.title == f"OpenN3Display {NEW} is available" and banner.text.startswith("Faster.")
        assert a.m.notices == {}  # one place, not also a card on one page
    a._on_app_update_later()
    assert flow.update_banner(a.m) is None
    a._app_update_checked(update.Check("available", rel), manual=False)
    assert flow.update_banner(a.m) is None  # Later lasts until the next start
    a._app_update_checked(update.Check("available", update.Release("9.0.1", "v9.0.1", assets={})), manual=False)
    assert flow.update_banner(a.m)  # an even newer version is news
    a._on_app_update_later()
    a._app_update_checked(update.Check("available", rel), manual=True)
    assert flow.update_banner(a.m)  # asked for
    b = _app()
    b._app_update_checked(update.Check("offline", None, "GitHub can't be reached (x)."), manual=False)
    assert b.notified == [] and b.logged == ["App update check: GitHub can't be reached (x)."]
    assert flow.update_banner(b.m) is None


@pytest.mark.parametrize(("notes", "shown"), [
    ("Smoother 4-antenna picture.\n\n## Details\n- x", "Smoother 4-antenna picture. Your settings are kept."),
    ("**Smoother** picture with `QUAD`\n", "Smoother picture with QUAD. Your settings are kept."),
    # How our own releases really begin (GitHub, read 2026-12-24)
    ("## Highlights — What Improved from v0.6.2\r\n\r\n| Area | v0.6.2 | v0.6.3 |\r\n|---|---|---|", ""),
    ("## What's Changed\r\n* Analog: new simple screen by @x in https://github.com/x/y/pull/48", ""),
    ("**Full Changelog**: https://github.com/nitinbngowda/OpenN3Display/compare/v0.3.3...v0.3.4", ""),
    ("Analog FPV and PC streaming for the DJI Goggles N3, now with a new goggles menu, channel search and more.", ""),
    ("", ""),
])
def test_the_banner_quotes_the_notes_only_when_they_open_with_a_sentence(notes: str, shown: str) -> None:
    from openn3display.flow import Model

    banner = flow.update_banner(Model(app_update="available", app_new_version=NEW, app_notes=notes, app_can_install=True))
    assert banner and banner.text == (shown or "Your settings are kept. The app restarts once.")


def test_the_banner_follows_the_whole_update() -> None:
    from openn3display.flow import Model

    m = Model(app_update="available", app_new_version=NEW, app_can_install=True)
    for busy in ({"stream": "live"}, {"stream": "checking"}, {"setup": "install"}, {"uninstall": "run"}):
        assert flow.update_banner(replace(m, **busy)) is None  # no offer over a stream or an install
    down = flow.update_banner(replace(m, app_update="downloading", app_progress=42, stream="live"))
    assert down and down.progress == 42 and "42%" in down.title and down.buttons == ()
    ready = flow.update_banner(replace(m, app_update="ready", stream="live"))
    assert ready and ("Stop and update", "app_update_stop", "main") in ready.buttons and "Stop streaming" in ready.text
    free = flow.update_banner(replace(m, app_update="ready"))
    assert free and free.buttons[-1][1] == "app_update"
    failed = flow.update_banner(replace(m, app_update="failed", app_update_error="x\nThe download stopped."))
    assert failed and failed.mark == "warn" and failed.text == "The download stopped. Nothing was changed."
    assert failed.buttons[-1] == ("Try again", "app_update", "main")
    going = flow.update_banner(replace(m, app_update="ready", app_restarting=True))
    assert going and going.buttons == () and not flow.allowed(replace(m, app_restarting=True), "app_update")
    done = flow.update_banner(Model(app_updated=True))
    assert done and done.title == f"Updated to {__version__}" and done.buttons == (("Close", "app_update_later", "ghost"),)
    assert flow.update_banner(Model()) is None


def test_stop_and_update_waits_for_the_stream_to_end(monkeypatch: pytest.MonkeyPatch) -> None:
    a = _app(stream="live", app_update="ready", app_new_version=NEW)
    swaps: list[str] = []
    a._on_stop_stream = lambda: a._set(stream="stopping")
    a._app_swap = lambda: swaps.append(a.m.stream)
    waits: list[int] = []

    def after(ms: int, fn: Any) -> None:
        waits.append(ms)
        if len(waits) == 3:
            a.m.stream = ""
        fn()

    a._safe_after = after
    a._on_app_update_stop()
    assert swaps == [""] and len(waits) == 3
    b = _app(stream="live", app_update="ready", app_new_version=NEW)  # started again meanwhile: leave it alone
    b._on_stop_stream = lambda: None
    b._app_swap = lambda: swaps.append("b")
    b._on_app_update_stop()
    assert swaps == [""]


def test_update_app_waits_while_the_goggles_are_busy(monkeypatch: pytest.MonkeyPatch, tmp_path: Path) -> None:
    a = _app(stream="live", app_update="available", app_can_install=True)
    a._app_release = update.Release(NEW, TAG)
    called: list[Any] = []
    monkeypatch.setattr(update, "prepare", lambda *x, **k: called.append(x))
    monkeypatch.setattr(update, "preflight", lambda lay, **k: (not k["busy"], k["busy"]))
    a._on_app_update()
    assert called == [] and a.notified[0][1] == "Stop streaming first, then update the app."


def test_automatic_checks_wait_for_idle(monkeypatch: pytest.MonkeyPatch) -> None:
    a = _app(stream="live")
    a._safe_after = lambda ms, fn: a.__dict__.setdefault("next", ms)
    checks: list[bool] = []
    a._check_app_update = lambda manual: checks.append(manual)
    a._app_update_tick()
    assert checks == [] and a.next == 60_000
    b = _app()
    b._safe_after = lambda ms, fn: b.__dict__.setdefault("next", ms)
    b._check_app_update = lambda manual: checks.append(manual)
    b._app_update_tick()
    assert checks == [False] and b.next == update.CHECK_EVERY_MS
    c = _app(connect="read")  # the app just opened and reads the goggles: that takes seconds, not a minute
    c._safe_after = lambda ms, fn: c.__dict__.setdefault("next", ms)
    c._check_app_update = lambda manual: checks.append(manual)
    c._app_update_tick()
    assert checks == [False] and c.next == 5_000


def test_startup_reports_what_the_last_update_did() -> None:
    d = update.state_dir()
    (d / update.RESULT_NAME).write_text(json.dumps({"status": "rolled_back", "version": NEW,
                                                    "message": "Version 9.0.0 closed before its window opened."}),
                                        encoding="utf-8")
    a = _app()
    a._app_update_startup()
    assert a.notified[0][0] == "The app update was undone" and "9.0.0 closed" in a.notified[0][1]
    (d / update.JOB_NAME).write_text(json.dumps({"mode": "update", "version": __version__}), encoding="utf-8")
    b = _app()
    b._app_update_startup()
    banner = flow.update_banner(b.m)
    assert banner and banner.title == f"Updated to {__version__}" and b.notified == []


@pytest.mark.parametrize("kind", ["swap", "recover"])
def test_our_adb_server_is_stopped_before_the_helper_starts(monkeypatch: pytest.MonkeyPatch, kind: str) -> None:
    """A running bin\\adb.exe server keeps the app folder locked, so the swap couldn't replace it."""
    from unittest.mock import MagicMock

    from openn3display import app as app_mod

    order: list[str] = []
    a = _app()
    a._tasks = MagicMock()
    a._tasks.submit_background.side_effect = lambda _name, work: work() or True
    a._tasks.has_active_exclusive = False
    a._on_close = lambda: order.append("close")
    monkeypatch.setattr(app_mod, "stop_bundled_adb_server", lambda: order.append("stop adb"))
    monkeypatch.setattr(update, "wait_ready", lambda *_a, **_k: True)
    if kind == "swap":
        a._app_prepared = update.Prepared(a._app_layout, NEW)
        monkeypatch.setattr(update, "start_swap", lambda *_a, **_k: order.append("helper"))
        a._app_swap()
    else:
        a._app_layout = update.Layout("portable", Path("C:/Apps/OpenN3Display.prev"),
                                      Path("C:/Apps/OpenN3Display.prev/OpenN3Display.exe"))
        monkeypatch.setattr(update.Layout, "recovery_target", lambda self: Path("C:/Apps/OpenN3Display"))
        monkeypatch.setattr(update, "start_recover", lambda *_a, **_k: order.append("helper"))
        a._on_app_recover()
    assert order == ["stop adb", "helper", "close"]
