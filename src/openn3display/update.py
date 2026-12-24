# SPDX-License-Identifier: GPL-3.0-or-later
"""Updates of this PC app from GitHub Releases: find, check, download, unpack and hand over.

Nothing here talks to the goggles. After the new app has started, its own Update now
button on the Analog page updates the goggles, as after any manual download.

The order is:
1. ``check`` asks GitHub for the newest release (with an ETag, so a repeat costs nothing).
2. ``prepare`` downloads ``SHA256SUMS.txt`` and its signature, checks the signature with
   ``PUBLIC_KEYS``, downloads the ZIP, checks its SHA-256, unpacks it next to the app as
   ``<app>.new`` and checks every file against ``FILES.sha256`` from the ZIP.
3. ``start_swap`` starts ``update_swap.ps1``, which waits for this app to close, renames
   ``<app>`` to ``<app>.prev`` and ``<app>.new`` to ``<app>``, starts the new app and goes back
   to the old one if the new one closes before it has drawn its window.
"""

from __future__ import annotations

from dataclasses import asdict, dataclass, field
import hashlib
import hmac
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time
from typing import Any, Callable, Literal, Sequence
import urllib.error
import urllib.parse
import urllib.request

from . import __version__

REPO = "nitinbngowda/OpenN3Display"
API = f"https://api.github.com/repos/{REPO}"
LATEST_URL = f"{API}/releases/latest"
LIST_URL = f"{API}/releases?per_page=10"
RELEASES_PAGE = f"https://github.com/{REPO}/releases"
DOWNLOAD_PREFIX = f"https://github.com/{REPO}/releases/download/"

ASSET_PORTABLE = "OpenN3Display-Portable-Windows-x64.zip"
ASSET_SINGLE = "OpenN3Display-SingleExe-Windows-x64.zip"
SUMS_NAME = "SHA256SUMS.txt"
SIG_NAME = "SHA256SUMS.txt.sig"
FILES_NAME = "FILES.sha256"
EXE_NAME = "OpenN3Display.exe"
ZIP_PREFIX = "OpenN3Display/"  # every file in both ZIPs sits in this folder

CHANNELS = ("stable", "prerelease")
FIRST_CHECK_MS = 5_000  # after the window opens
CHECK_EVERY_MS = 4 * 3600 * 1000
MANUAL_GAP_SEC = 60.0
META_TIMEOUT = 5.0
DOWNLOAD_TIMEOUT = 30.0  # per read, not for the whole file
MAX_META = 2 * 1024 * 1024
MAX_SUMS = 64 * 1024
MAX_SIG = 4096
MAX_ASSET = 512 * 1024 * 1024
MAX_UNPACKED = 2 * 1024 * 1024 * 1024
FREE_NEEDED = 500 * 1024 * 1024
MAX_WAIT_SEC = 24 * 3600  # the longest GitHub may make us wait

# Release keys: the moduli of RSA-3072 keys, exponent 65537. tools/sign_release.ps1 -GenerateKeys
# prints this tuple. Empty means this build trusts no download and only points to the releases page.
PUBLIC_KEYS: tuple[int, ...] = (
    0xc4969ba24596f8dc3efcff47ce0e76fe58937634a7eedee29b77039a72f0808dce438f6e8c1ff7dc9ae55e8ab70d699b4395360e7888f2f8df02f8146b7e2457afbd0dfd742659bd80afa7e7577f310fb8bfd4b5fa5fe8d06d7b4738a012a50b05c124942115973961c351b5de7d887c6ea897717899ad27200331c0aa78cf7fb074a587f8642e72f765570b3edbb3c653675e1b51683ac3d69eb79016c3b561c0995ffff89133298f791feaa98bb02e142142cdefebccd1a1dc4d6d30fc3c9eb45e722885fa356c1c9c33edc4e7864275817d87e8ac8a3d4da2c52d93ef6d93e487b1f7cad236fbe493a155d49a66f6f1b5e621032f3aff7dad9bd2a1b73e1a48dbfd49c604518b966c33f83664293d6c558dd086a7bf3ec1bac4cf666c6ecda7fd4ec56189586c549ce11724d49e4f8f2298a055bb615be6116b69d51f17c79eb43e7d047c79327d07371f5988355cc0c99d48231b0d6a8de72376a9a10707988cc02cf675b3241fe89fb7ed5180420ccdc1c3cbeeaf600dfe8939c5c18957,  # primary: openn3display-release-primary.pem
    0xdb6aff0850ba3985da162ee9d558c7e32c4d496353a9caa3bb2d351e659f4d75e1a57f4cb6f6e3cb2b81398db6b1c127e5f3341b36fd8b8855661ab9f249f9b403b99ea76c4dd60cb478016fafe77965ac4004d16fc882603b47f41e4186dfa90f95279282b6ec8d87a369359d3988fa700782030b4b0e57b2b23d2bc8f6988d037689c1c60c216f24385a02dc80813b6c4deeff9ca3fcb3188d26d42b57621618ab9755a46ae502609ff35066992a767e861cf87658590f4fbc611c34d85d2f0201828ef97c001a62b620803b9d43dfe3d5495a8725f37eb6eb307808123384f4912528cc3ae96fad2eebfae3e861900c2430f7076bacadc2e10c5eb2cb01ea3d714b0442bad0207ca841940d36abc4093d3ca63267bbcce948124ab94a9b5d84b0bf87bcc018465246f7af57ece42c521626de09cfb7de598409da9e3b71bb0676eb34fa83f8f621bb678347685147271c4b88ce661f6b84562f01b40e44255f753beb63a9f7a3408765bdfd70ff65d2ff421a0626b21806d7bdd81c5c2d3d,  # spare: openn3display-release-spare.pem
)
KEY_EXPONENT = 65537
MIN_KEY_BITS = 3072
_SHA256_DIGEST_INFO = bytes.fromhex("3031300d060960864801650304020105000420")

SCRIPT_NAME = "update_swap.ps1"
JOB_NAME = "job.json"
READY_NAME = "ready"
HEALTHY_NAME = "healthy"
RESULT_NAME = "result.json"
STATE_NAME = "state.json"

Status = Literal["available", "current", "none", "offline", "limited", "error"]


class UpdateError(Exception):
    """Something about the update is wrong. The message is meant for the user."""


# ------------------------------------------------------------------ Versions

_VERSION_RE = re.compile(r"^[vV]?(\d+(?:\.\d+){0,3})(?:(a|b|rc)(\d+))?$")
_STAGES = {"a": 0, "b": 1, "rc": 2}
_FINAL = 3


def version_key(v: str) -> tuple[int, ...]:
    """Sort key for versions like 0.5.0, 0.5.0a1, 0.5.0b2 and 0.5.0rc1.

    A prerelease sorts below its final release: 0.5.0a1 < 0.5.0b1 < 0.5.0rc1 < 0.5.0.
    Text that is no version sorts below every version.
    """
    m = _VERSION_RE.match((v or "").strip())
    if not m:
        return (-1,)
    nums = [int(x) for x in m[1].split(".")] + [0, 0, 0]
    stage = (_STAGES[m[2]], int(m[3])) if m[2] else (_FINAL, 0)
    return (*nums[:4], *stage)


def is_version(v: str) -> bool:
    return version_key(v) != (-1,)


# ------------------------------------------------------------------ Signatures


def _rsa_verify(n: int, sig: bytes, digest: bytes) -> bool:
    """RSASSA-PKCS1-v1_5 with SHA-256 (RFC 8017 8.2.2), the format of ``openssl dgst -sha256 -sign``."""
    if not isinstance(n, int) or isinstance(n, bool) or n.bit_length() < MIN_KEY_BITS:
        return False
    k = (n.bit_length() + 7) // 8
    if len(sig) != k:
        return False
    s = int.from_bytes(sig, "big")
    if s >= n:
        return False
    em = pow(s, KEY_EXPONENT, n).to_bytes(k, "big")
    t = _SHA256_DIGEST_INFO + digest
    want = b"\x00\x01" + b"\xff" * (k - len(t) - 3) + b"\x00" + t
    return hmac.compare_digest(em, want)


def signed_by_us(data: bytes, sig: bytes, keys: Sequence[int] | None = None) -> bool:
    """True if ``sig`` is a signature of ``data`` by one of our release keys. False without keys."""
    keys = PUBLIC_KEYS if keys is None else keys
    digest = hashlib.sha256(data).digest()
    return any(_rsa_verify(n, sig, digest) for n in keys)


_SUM_LINE = re.compile(r"^([0-9a-f]{64}) [ *]([^\r\n]+)$")


def verify_sums(data: bytes, sig: bytes, version: str, current: str = __version__,
                keys: Sequence[int] | None = None) -> dict[str, str]:
    """Check the signed checksum list of a release. Returns {file name: SHA-256}.

    The first line names the version, so an old signed list can't be passed off as a
    new release, and a release that isn't newer than this app is refused.
    """
    if not signed_by_us(data, sig, keys):
        raise UpdateError("The release's checksum list isn't signed with the OpenN3Display release key.")
    try:
        text = data.decode("utf-8")
    except UnicodeDecodeError as exc:
        raise UpdateError("The release's checksum list can't be read.") from exc
    lines = text.split("\n")
    if lines[0] != f"# OpenN3Display {version}":
        raise UpdateError(f"The checksum list is for another version ({lines[0][:60]!r}), not {version}.")
    if version_key(version) <= version_key(current):
        raise UpdateError(f"Version {version} isn't newer than this app ({current}).")
    out: dict[str, str] = {}
    for line in lines[1:]:
        if not line:
            continue
        m = _SUM_LINE.match(line)
        if not m:
            raise UpdateError(f"The checksum list has a line that isn't a checksum: {line[:60]!r}")
        out[m[2]] = m[1]
    return out


# ------------------------------------------------------------------ GitHub


@dataclass(frozen=True)
class Release:
    version: str
    tag: str
    notes: str = ""
    url: str = RELEASES_PAGE
    prerelease: bool = False
    assets: dict[str, tuple[str, int]] = field(default_factory=dict)  # name: (download URL, size)

    @classmethod
    def from_dict(cls, d: Any) -> "Release | None":
        """From the state file. None for anything that doesn't look right."""
        try:
            assets = {str(k): (str(v[0]), int(v[1])) for k, v in dict(d["assets"]).items()}
            rel = cls(str(d["version"]), str(d["tag"]), str(d.get("notes", "")), str(d.get("url", RELEASES_PAGE)),
                      bool(d.get("prerelease", False)), assets)
        except (KeyError, TypeError, ValueError, IndexError):
            return None
        return rel if is_version(rel.version) else None


@dataclass(frozen=True)
class Check:
    status: Status
    release: Release | None = None
    message: str = ""


class _HttpsOnlyRedirect(urllib.request.HTTPRedirectHandler):
    """Follow redirects to HTTPS only. GitHub sends downloads to its own HTTPS storage."""

    def redirect_request(self, req, fp, code, msg, headers, newurl):  # type: ignore[no-untyped-def]
        if urllib.parse.urlsplit(newurl).scheme.lower() != "https":
            raise UpdateError(f"Refused a redirect to {newurl.split('?')[0]}: only HTTPS is allowed.")
        return super().redirect_request(req, fp, code, msg, headers, newurl)


def _urlopen(url: str, headers: dict[str, str], timeout: float) -> Any:
    """Open an HTTPS URL with certificate checks. Tests replace this function."""
    import ssl

    if urllib.parse.urlsplit(url).scheme.lower() != "https":
        raise UpdateError(f"Refused {url.split('?')[0]}: only HTTPS is allowed.")
    opener = urllib.request.build_opener(
        urllib.request.HTTPSHandler(context=ssl.create_default_context()), _HttpsOnlyRedirect()
    )
    return opener.open(urllib.request.Request(url, headers=headers), timeout=timeout)


def _headers(accept: str) -> dict[str, str]:
    return {"User-Agent": f"OpenN3Display/{__version__}", "Accept": accept, "X-GitHub-Api-Version": "2022-11-28"}


def _read_capped(resp: Any, limit: int) -> bytes:
    data = resp.read(limit + 1)
    if len(data) > limit:
        raise UpdateError(f"GitHub's answer is larger than {limit // 1024} KiB.")
    return data


def _release(item: Any) -> Release | None:
    """One release from the GitHub API, or None for a draft or a tag that is no version."""
    if not isinstance(item, dict) or item.get("draft"):
        return None
    tag = str(item.get("tag_name") or "")
    version = tag[1:] if tag[:1] in ("v", "V") else tag
    if not is_version(version):
        return None
    assets: dict[str, tuple[str, int]] = {}
    for a in item.get("assets") or ():
        if not isinstance(a, dict):
            continue
        url, name, size = str(a.get("browser_download_url") or ""), str(a.get("name") or ""), a.get("size")
        if url.startswith(DOWNLOAD_PREFIX) and name and isinstance(size, int) and size >= 0:
            assets[name] = (url, size)
    page = str(item.get("html_url") or "")
    return Release(version, tag, str(item.get("body") or "")[:4000],
                   page if page.startswith("https://github.com/") else RELEASES_PAGE,
                   bool(item.get("prerelease")), assets)


def pick_release(channel: str, data: Any) -> Release | None:
    """The newest usable release in an API answer. Prereleases only on the prerelease channel."""
    items = data if channel == "prerelease" else [data]
    if not isinstance(items, list):
        raise ValueError("expected a list of releases")
    best: Release | None = None
    for item in items:
        rel = _release(item)
        if rel is None or (channel != "prerelease" and rel.prerelease):
            continue
        if best is None or version_key(rel.version) > version_key(best.version):
            best = rel
    return best


def _retry_at(headers: Any, now: float) -> float:
    """When GitHub lets us ask again, from Retry-After or X-RateLimit-Reset. 15 minutes if neither says."""
    wait = 15 * 60.0
    retry = (headers.get("Retry-After") or "").strip() if headers is not None else ""
    reset = (headers.get("X-RateLimit-Reset") or "").strip() if headers is not None else ""
    if retry.isdigit():
        wait = float(retry)
    elif retry:
        from email.utils import parsedate_to_datetime

        try:
            wait = parsedate_to_datetime(retry).timestamp() - now
        except (TypeError, ValueError):
            pass
    elif reset.isdigit():
        wait = float(reset) - now
    return now + min(max(wait, 60.0), MAX_WAIT_SEC)


# ------------------------------------------------------------------ State on this PC


def state_dir() -> Path:
    """Where the update keeps its state, downloads and the swap helper. Tests replace this."""
    return Path.home() / ".openn3display" / "update"


def _write_atomic(path: Path, text: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_name(path.name + ".tmp")
    tmp.write_text(text, encoding="utf-8", newline="\n")
    tmp.replace(path)


def _read_json(path: Path) -> Any:
    try:
        return json.loads(path.read_text(encoding="utf-8-sig"))
    except (OSError, ValueError):
        return None


def load_state() -> dict[str, Any]:
    raw = _read_json(state_dir() / STATE_NAME)
    st: dict[str, Any] = raw if isinstance(raw, dict) else {}
    for key in ("etag", "cache", "checked_at"):
        if not isinstance(st.get(key), dict):
            st[key] = {}
    for key in ("not_before", "manual_at"):
        if not isinstance(st.get(key), (int, float)) or isinstance(st.get(key), bool):
            st[key] = 0.0
    return st


def save_state(st: dict[str, Any]) -> None:
    _write_atomic(state_dir() / STATE_NAME, json.dumps(st, indent=1))


# ------------------------------------------------------------------ Check


def check(channel: str = "stable", current: str = __version__, *, manual: bool = False,
          now: float | None = None) -> Check:
    """Ask GitHub for the newest release. Never raises; offline and rate limits are statuses."""
    now = time.time() if now is None else now
    channel = channel if channel in CHANNELS else "stable"
    st = load_state()
    cached = Release.from_dict(st["cache"].get(channel)) if st["cache"].get(channel) else None

    def done(status: Status, release: Release | None = cached, message: str = "") -> Check:
        try:
            save_state(st)
        except OSError:
            pass
        return Check(status, release, message)

    if now < st["not_before"]:
        when = time.strftime("%H:%M", time.localtime(st["not_before"]))
        return Check("limited", cached, f"GitHub asked the app to wait. It checks again after {when}.")
    if manual:
        if 0 <= now - st["manual_at"] < MANUAL_GAP_SEC:
            return Check("limited", cached, "The app checked less than a minute ago. Try again in a minute.")
        st["manual_at"] = now
    headers = _headers("application/vnd.github+json")
    etag = st["etag"].get(channel)
    if etag and channel in st["cache"]:
        headers["If-None-Match"] = str(etag)
    try:
        with _urlopen(LATEST_URL if channel == "stable" else LIST_URL, headers, META_TIMEOUT) as resp:
            body = _read_capped(resp, MAX_META)
            new_etag = resp.headers.get("ETag") or ""
        release = pick_release(channel, json.loads(body.decode("utf-8")))
        st["etag"][channel] = new_etag
        st["cache"][channel] = asdict(release) if release else None
    except urllib.error.HTTPError as exc:
        if exc.code == 304:
            release = cached
        elif exc.code == 404 and channel == "stable":
            release = None  # nothing published yet
            st["etag"].pop(channel, None)
            st["cache"][channel] = None
        elif exc.code in (403, 429):
            st["not_before"] = _retry_at(exc.headers, now)
            when = time.strftime("%H:%M", time.localtime(st["not_before"]))
            return done("limited", message=f"GitHub limits how often the app may ask. It checks again after {when}.")
        else:
            return done("error", message=f"GitHub answered {exc.code} {exc.reason}.")
    except UpdateError as exc:
        return done("error", message=str(exc))
    except (urllib.error.URLError, OSError) as exc:
        reason = getattr(exc, "reason", None) or exc
        return done("offline", message=f"GitHub can't be reached ({reason}).")
    except ValueError:
        return done("error", message="GitHub's answer couldn't be read.")
    st["checked_at"][channel] = now
    if release is None:
        return done("none", None, "No release has been published yet.")
    if version_key(release.version) > version_key(current):
        return done("available", release)
    return done("current", release)


# ------------------------------------------------------------------ Where this app lives


@dataclass(frozen=True)
class Layout:
    """How this copy of the app was installed."""

    kind: Literal["source", "portable", "single"]
    target: Path  # the app folder (portable), the .exe (single), the checkout (source)
    exe: Path

    def _with(self, suffix: str) -> Path:
        return self.target.with_name(self.target.name + suffix)

    @property
    def new(self) -> Path:
        return self._with(".new")

    @property
    def prev(self) -> Path:
        return self._with(".prev")

    @property
    def failed(self) -> Path:
        return self._with(".failed")

    @property
    def asset(self) -> str | None:
        return {"portable": ASSET_PORTABLE, "single": ASSET_SINGLE}.get(self.kind)

    def recovery_target(self) -> Path | None:
        """The usual place, when this copy runs from ``<app>.prev`` and the usual place is empty."""
        if self.kind == "source" or not self.target.name.lower().endswith(".prev"):
            return None
        usual = self.target.with_name(self.target.name[: -len(".prev")])
        return None if os.path.lexists(usual) else usual


def detect_layout(*, frozen: bool | None = None, executable: str | None = None,
                  meipass: str | None = None) -> Layout:
    frozen = bool(getattr(sys, "frozen", False)) if frozen is None else frozen
    if not frozen:
        return Layout("source", Path(__file__).resolve().parents[2], Path(sys.executable))
    exe = Path(executable or sys.executable).resolve()
    inside = Path(meipass or getattr(sys, "_MEIPASS", "") or exe.parent).resolve()
    if inside == exe.parent or exe.parent in inside.parents:
        return Layout("portable", exe.parent, exe)  # --onedir: the files sit next to the exe
    return Layout("single", exe, exe)  # --onefile: unpacked to a temporary folder


def app_pids(layout: Layout) -> tuple[int, ...]:
    """The processes that must end before the swap. A single .exe is a starter and the app."""
    if layout.kind == "single":
        return (os.getpid(), os.getppid())
    return (os.getpid(),)


def can_install(layout: Layout, release: Release | None) -> bool:
    """Whether Update app can install ``release`` here, or only the releases page can help."""
    if release is None or layout.kind == "source" or not PUBLIC_KEYS or layout.recovery_target():
        return False
    return all(n in release.assets for n in (layout.asset, SUMS_NAME, SIG_NAME))


def _inside(path: Path, folder: Path) -> bool:
    p = os.path.normcase(os.path.abspath(str(path))).rstrip("\\/")
    f = os.path.normcase(os.path.abspath(str(folder))).rstrip("\\/")
    return p == f or p.startswith(f + os.sep)


def preflight(layout: Layout, *, backup_dir: str = "", busy: str = "") -> tuple[bool, str]:
    """Everything that can be known before downloading. ``busy`` says why the goggles aren't free."""
    if layout.kind == "source":
        return False, "This copy runs from source code. Get the new version from the releases page."
    if layout.recovery_target():
        return False, f"This copy runs from {layout.target.name}. Move it back to {layout.target.name[:-5]} first."
    if busy:
        return False, busy
    if layout.kind == "portable" and backup_dir and _inside(Path(backup_dir), layout.target):
        return False, (f"Your goggles backup ({backup_dir}) is inside the app folder. "
                       "Move it out of the folder first, so the update can't take it away.")
    parent = layout.target.parent
    try:
        with tempfile.NamedTemporaryFile(dir=parent, prefix=".odji-update-"):
            pass
    except OSError:
        return False, f"Windows doesn't let the app write to {parent}. Move the app to a folder of your own."
    try:
        free = shutil.disk_usage(parent).free
    except OSError:
        free = FREE_NEEDED
    if free < FREE_NEEDED:
        return False, f"The update needs {FREE_NEEDED // 2**20} MB free next to the app; there are {free // 2**20} MB."
    return True, ""


# ------------------------------------------------------------------ Download


def _fetch(url: str, limit: int) -> bytes:
    with _urlopen(url, _headers("application/octet-stream"), DOWNLOAD_TIMEOUT) as resp:
        return _read_capped(resp, limit)


def download(url: str, dest: Path, sha256: str, *, size: int = 0, limit: int = MAX_ASSET,
             progress: Callable[[int], None] | None = None) -> None:
    """Download to ``dest.part``, check the SHA-256, then rename to ``dest``."""
    part = dest.with_name(dest.name + ".part")
    h, done, shown = hashlib.sha256(), 0, -1
    try:
        with _urlopen(url, _headers("application/octet-stream"), DOWNLOAD_TIMEOUT) as resp, open(part, "wb") as f:
            while True:
                chunk = resp.read(1 << 20)
                if not chunk:
                    break
                done += len(chunk)
                if done > limit:
                    raise UpdateError(f"The download is larger than {limit // 2**20} MB.")
                h.update(chunk)
                f.write(chunk)
                pct = min(99, done * 100 // size) if size else 0
                if progress is not None and pct != shown:
                    shown = pct
                    progress(pct)
        if size and done != size:
            raise UpdateError(f"The download has {done:,} bytes, not the {size:,} that GitHub listed.")
        if not hmac.compare_digest(h.hexdigest(), sha256.lower()):
            raise UpdateError("The download doesn't match its checksum. Nothing was changed.")
        part.replace(dest)
    except BaseException:
        part.unlink(missing_ok=True)
        raise


# ------------------------------------------------------------------ Unpack and check

_RESERVED = {"CON", "PRN", "AUX", "NUL", *(f"COM{i}" for i in range(1, 10)), *(f"LPT{i}" for i in range(1, 10))}


def check_relpath(path: str) -> str:
    """Refuse a relative path that could leave its folder or mean something else to Windows."""
    if not path or path.startswith("/") or "\\" in path or ":" in path or any(ord(c) < 32 for c in path):
        raise UpdateError(f"Unsafe path in the update: {path[:80]!r}")
    for part in path.rstrip("/").split("/"):
        if part in ("", ".", "..") or part != part.rstrip(". ") or part.split(".")[0].upper() in _RESERVED:
            raise UpdateError(f"Unsafe path in the update: {path[:80]!r}")
    return path


def member_path(info: Any, prefix: str = ZIP_PREFIX) -> str:
    """Path of a ZIP member inside ``prefix``, "" for the prefix folder itself. Raises if unsafe."""
    name = str(info.filename).replace("\\", "/")
    if info.flag_bits & 0x1:
        raise UpdateError(f"Encrypted file in the update: {name[:80]!r}")
    if (info.external_attr >> 16) & 0o170000 == 0o120000:
        raise UpdateError(f"Link in the update: {name[:80]!r}")
    check_relpath(name)
    if name.rstrip("/") == prefix.rstrip("/"):
        return ""
    if not name.startswith(prefix):
        raise UpdateError(f"File outside {prefix} in the update: {name[:80]!r}")
    return name[len(prefix):]


def parse_files(text: str) -> dict[str, str]:
    """``FILES.sha256``: one ``<sha256>  <path>`` line per file, paths with forward slashes."""
    out: dict[str, str] = {}
    seen: set[str] = set()
    for line in text.split("\n"):
        if not line:
            continue
        m = re.fullmatch(r"([0-9a-f]{64})  ([^\r\n]+)", line)
        if not m:
            raise UpdateError(f"{FILES_NAME} has a line that isn't a checksum: {line[:60]!r}")
        rel = check_relpath(m[2])
        if rel.lower() in seen:
            raise UpdateError(f"{FILES_NAME} names {rel} twice.")
        seen.add(rel.lower())
        out[rel] = m[1]
    return out


def _sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def _walk_files(root: Path) -> list[str]:
    out = []
    for dirpath, _dirs, files in os.walk(root):
        for name in files:
            p = Path(dirpath) / name
            if not p.is_symlink():
                out.append(p.relative_to(root).as_posix())
    return out


def verify_tree(root: Path) -> dict[str, str]:
    """Every file under ``root`` is in its FILES.sha256 with the right checksum, and nothing else is there."""
    listing = root / FILES_NAME
    if not listing.is_file():
        raise UpdateError(f"The update has no {FILES_NAME}.")
    want = parse_files(listing.read_text(encoding="utf-8"))
    have = set(_walk_files(root)) - {FILES_NAME}
    extra, missing = sorted(have - set(want)), sorted(set(want) - have)
    if extra or missing:
        raise UpdateError(f"The update's files don't match {FILES_NAME} (extra: {extra[:3]}, missing: {missing[:3]}).")
    for rel, sha in want.items():
        if _sha256_file(root / rel) != sha:
            raise UpdateError(f"{rel} in the update doesn't match its checksum.")
    return want


def extract(zip_path: Path, dest: Path, prefix: str = ZIP_PREFIX) -> dict[str, str]:
    """Unpack the files under ``prefix`` to the new folder ``dest`` and check them. Returns FILES.sha256."""
    import zipfile

    if os.path.lexists(dest):
        raise UpdateError(f"{dest} is in the way.")
    try:
        zf = zipfile.ZipFile(zip_path)
    except (zipfile.BadZipFile, OSError) as exc:
        raise UpdateError(f"The download isn't a readable ZIP ({exc}).") from exc
    with zf:
        plan: list[tuple[str, Any]] = []
        seen: set[str] = set()
        total = 0
        for info in zf.infolist():
            rel = member_path(info, prefix)
            if not rel:
                continue
            key = rel.rstrip("/").lower()
            if key in seen:
                raise UpdateError(f"The update names {rel} twice.")
            seen.add(key)
            if rel.endswith("/"):
                plan.append((rel.rstrip("/"), None))
                continue
            total += info.file_size
            if total > MAX_UNPACKED:
                raise UpdateError(f"The update unpacks to more than {MAX_UNPACKED // 2**20} MB.")
            plan.append((rel, info))
        dest.mkdir()
        root = dest.resolve()
        for rel, info in plan:
            out = dest / rel
            if root not in out.resolve().parents:
                raise UpdateError(f"Unsafe path in the update: {rel[:80]!r}")
            if info is None:
                out.mkdir(parents=True, exist_ok=True)
                continue
            out.parent.mkdir(parents=True, exist_ok=True)
            with zf.open(info) as src, open(out, "xb") as dst:
                shutil.copyfileobj(src, dst, 1 << 20)
    return verify_tree(dest)


def copy_user_files(old: Path, new: Path) -> list[str]:
    """Copy files that the user added to the old folder (not in its FILES.sha256) into the new one."""
    try:
        known = {p.lower() for p in parse_files((old / FILES_NAME).read_text(encoding="utf-8"))}
    except (OSError, UnicodeDecodeError, UpdateError):
        return []  # without the old list nothing is known to be the user's; it stays in <app>.prev
    copied = []
    for rel in _walk_files(old):
        if rel == FILES_NAME or rel.lower() in known:
            continue
        dst = new / rel
        if dst.exists():
            continue
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(old / rel, dst)
        copied.append(rel)
    return copied


def _remove(p: Path) -> None:
    if p.is_dir() and not p.is_symlink():
        shutil.rmtree(p)
    else:
        p.unlink()


def clear_leftovers(layout: Layout) -> None:
    """Remove ``.new``, ``.prev`` and ``.failed`` from an earlier update. Refuse anything not ours."""
    for p in (layout.new, layout.prev, layout.failed):
        if not os.path.lexists(p):
            continue
        if layout.kind == "portable":
            ours = p.is_dir() and not p.is_symlink() and ((p / FILES_NAME).is_file() or (p / EXE_NAME).is_file())
        else:
            ours = p.is_file() and not p.is_symlink()
        if not ours:
            raise UpdateError(f"{p} is in the way. Move or delete it, then try again.")
        _remove(p)


@dataclass(frozen=True)
class Prepared:
    """A checked new version next to the app, ready for the swap."""

    layout: Layout
    version: str
    user_files: tuple[str, ...] = ()


def prepare(release: Release, layout: Layout, *, current: str = __version__,
            on_log: Callable[[str], None] | None = None,
            progress: Callable[[int], None] | None = None) -> Prepared:
    """Download, check and unpack ``release`` to ``<app>.new``. Changes nothing else."""
    log = on_log or (lambda _t: None)
    asset = layout.asset
    if layout.kind == "source" or asset is None:
        raise UpdateError("This copy runs from source code. Get the new version from the releases page.")
    if not PUBLIC_KEYS:
        raise UpdateError("This build has no release key, so it can't check a download. Use the releases page.")
    missing = [n for n in (asset, SUMS_NAME, SIG_NAME) if n not in release.assets]
    if missing:
        raise UpdateError(f"Release {release.version} has no {', '.join(missing)}.")
    url, size = release.assets[asset]
    if size > MAX_ASSET:
        raise UpdateError(f"The download is larger than {MAX_ASSET // 2**20} MB.")
    clear_leftovers(layout)
    work = state_dir() / "download"
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True)
    try:
        if shutil.disk_usage(work).free < size + 64 * 2**20:
            raise UpdateError(f"There isn't enough free space in {work.parent} for the download.")
        hashes = verify_sums(_fetch(release.assets[SUMS_NAME][0], MAX_SUMS),
                             _fetch(release.assets[SIG_NAME][0], MAX_SIG), release.version, current)
        if asset not in hashes:
            raise UpdateError(f"The signed checksum list doesn't name {asset}.")
        log(f"App update: the checksum list of {release.version} is signed. Downloading {asset}.")
        zip_path = work / asset
        download(url, zip_path, hashes[asset], size=size, progress=progress)
        log("App update: the download matches its checksum. Unpacking.")
        user: list[str] = []
        try:
            if layout.kind == "portable":
                files = extract(zip_path, layout.new)
                if EXE_NAME not in files:
                    raise UpdateError(f"The update has no {EXE_NAME}.")
                user = copy_user_files(layout.target, layout.new)
            else:
                files = extract(zip_path, work / "unpacked")
                if EXE_NAME not in files:
                    raise UpdateError(f"The update has no {EXE_NAME}.")
                part = layout.new.with_name(layout.new.name + ".part")
                shutil.copyfile(work / "unpacked" / EXE_NAME, part)
                if _sha256_file(part) != files[EXE_NAME]:
                    part.unlink(missing_ok=True)
                    raise UpdateError(f"{EXE_NAME} changed while it was copied next to the app.")
                part.replace(layout.new)
        except BaseException:
            if os.path.lexists(layout.new):
                _remove(layout.new)
            raise
    finally:
        shutil.rmtree(work, ignore_errors=True)
    if user:
        log(f"App update: kept {len(user)} file(s) you added to the app folder: {', '.join(user[:5])}")
    log(f"App update: {release.version} is checked and ready at {layout.new}.")
    return Prepared(layout, release.version, tuple(user))


# ------------------------------------------------------------------ Swap


def swap_script_source() -> Path:
    here = Path(__file__).with_name(SCRIPT_NAME)
    if here.is_file():
        return here
    return Path(getattr(sys, "_MEIPASS", "")) / "openn3display" / SCRIPT_NAME


def powershell_exe() -> str:
    root = os.environ.get("SystemRoot") or r"C:\Windows"
    return str(Path(root) / "System32" / "WindowsPowerShell" / "v1.0" / "powershell.exe")


def _launch(script: Path, job: Path) -> None:
    """Start the helper on its own: outside this app's job object, with no window and no PyInstaller state."""
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith(("_PYI_", "_MEIPASS"))}
    env["PYINSTALLER_RESET_ENVIRONMENT"] = "1"
    args = [powershell_exe(), "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
            "-WindowStyle", "Hidden", "-File", str(script), "-Job", str(job)]
    flags = getattr(subprocess, "CREATE_NEW_PROCESS_GROUP", 0) | getattr(subprocess, "CREATE_NO_WINDOW", 0)
    kw: dict[str, Any] = dict(cwd=os.environ.get("SystemRoot") or None, env=env, stdin=subprocess.DEVNULL,
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, close_fds=True)
    try:
        subprocess.Popen(args, creationflags=flags | getattr(subprocess, "CREATE_BREAKAWAY_FROM_JOB", 0), **kw)
    except OSError:  # this app's own job doesn't allow breaking away; the helper then still outlives us
        subprocess.Popen(args, creationflags=flags, **kw)


def write_job(job: dict[str, Any]) -> Path:
    d = state_dir()
    d.mkdir(parents=True, exist_ok=True)
    for name in (READY_NAME, HEALTHY_NAME, RESULT_NAME):
        (d / name).unlink(missing_ok=True)
    shutil.copyfile(swap_script_source(), d / SCRIPT_NAME)
    path = d / JOB_NAME
    _write_atomic(path, json.dumps({**job, "state_dir": str(d)}, indent=1))
    return path


def _job(layout: Layout, mode: str, target: Path, prev: Path, new: Path, exe: Path, old_exe: Path,
         version: str, pids: Sequence[int], names: Sequence[str]) -> dict[str, Any]:
    return {
        "mode": mode, "kind": layout.kind, "target": str(target), "new": str(new), "prev": str(prev),
        "failed": str(target.with_name(target.name + ".failed")), "exe": str(exe), "old_exe": str(old_exe),
        "version": version, "old_version": __version__, "pids": [int(p) for p in pids],
        "pid_names": list(names), "wait_timeout": 60, "health_timeout": 180, "retries": 40, "retry_ms": 500,
    }


def start_swap(p: Prepared, *, pids: Sequence[int], names: Sequence[str] = (),
               launch: Callable[[Path, Path], None] | None = None) -> Path:
    """Start the helper that swaps in ``p`` once this app has closed. Returns the path of its ``ready`` file."""
    lay = p.layout
    exe = lay.target / EXE_NAME if lay.kind == "portable" else lay.target
    job = write_job(_job(lay, "update", lay.target, lay.prev, lay.new, exe, lay.exe, p.version, pids, names))
    (launch or _launch)(state_dir() / SCRIPT_NAME, job)
    return state_dir() / READY_NAME


def start_recover(layout: Layout, *, pids: Sequence[int], names: Sequence[str] = (),
                  launch: Callable[[Path, Path], None] | None = None) -> Path:
    """Move this copy from ``<app>.prev`` back to ``<app>`` once it has closed, and start it there."""
    usual = layout.recovery_target()
    if usual is None:
        raise UpdateError("There is nothing to move back.")
    exe = usual / layout.exe.name if layout.kind == "portable" else usual
    job = write_job(_job(layout, "recover", usual, layout.target, layout.new, exe, exe, __version__, pids, names))
    (launch or _launch)(state_dir() / SCRIPT_NAME, job)
    return state_dir() / READY_NAME


def wait_ready(path: Path | None = None, timeout: float = 15.0) -> bool:
    path = path or state_dir() / READY_NAME
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if path.is_file():
            return True
        time.sleep(0.1)
    return path.is_file()


def mark_healthy() -> bool:
    """Tell a waiting helper that this new version has drawn its window. True if one was waiting for it."""
    d = state_dir()
    job = _read_json(d / JOB_NAME)
    if not isinstance(job, dict) or job.get("mode") != "update" or job.get("version") != __version__:
        return False
    _write_atomic(d / HEALTHY_NAME, __version__)
    (d / JOB_NAME).unlink(missing_ok=True)
    return True


def take_result() -> dict[str, Any] | None:
    """The helper's last result, once. None if there is none."""
    path = state_dir() / RESULT_NAME
    res = _read_json(path)
    if path.exists():
        try:
            path.replace(path.with_name("result.seen.json"))
        except OSError:
            pass
    return res if isinstance(res, dict) else None
