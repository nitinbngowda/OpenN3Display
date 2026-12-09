"""Bounded offline ELF64/AArch64 shared-library validator for OpenN3Display mods.

Adapted from OpenDJI (`mods/host/elf_validate.py`, commit `f528130`, MIT License).
Performs structural validation strictly offline before any ADB or `/vendor` I/O.
"""

from __future__ import annotations

from dataclasses import dataclass
from pathlib import Path
import struct

MAX_LIBRARY_BYTES = 64 * 1024 * 1024
ENTRY_SYMBOL = b"odji_mod_entry"
EM_AARCH64 = 183


class ElfValidationError(ValueError):
    """Raised when a file is not a valid AArch64 OpenDJI/OpenN3Display plugin .so."""


@dataclass(frozen=True)
class ElfReport:
    machine: int
    entry_found: bool
    size_bytes: int


def _slice(data: bytes, offset: int, length: int, label: str) -> bytes:
    if offset < 0 or length < 0 or offset > len(data) or length > len(data) - offset:
        raise ElfValidationError(f"{label} extends beyond the file")
    return data[offset : offset + length]


def validate_bytes(data: bytes, *, require_entry: bool = True) -> ElfReport:
    """Verify ELF64 little-endian AArch64 ET_DYN, no PT_INTERP/DF_1_PIE, and exported entry symbol."""
    if len(data) > MAX_LIBRARY_BYTES:
        raise ElfValidationError("library exceeds 64 MiB host size bound")
    header = _slice(data, 0, 64, "ELF header")
    ident = header[:16]
    if ident[:4] != b"\x7fELF":
        raise ElfValidationError("not an ELF file")
    if ident[4:7] != b"\x02\x01\x01":
        raise ElfValidationError("requires ELF64, little-endian, ELF version 1")

    (
        _,
        kind,
        machine,
        version,
        _,
        phoff,
        shoff,
        _,
        ehsize,
        phentsize,
        phnum,
        shentsize,
        shnum,
        _,
    ) = struct.unpack("<16sHHIQQQIHHHHHH", header)
    if kind != 3 or machine != EM_AARCH64 or version != 1 or ehsize != 64:
        raise ElfValidationError("requires an AArch64 ET_DYN shared library")
    if phnum == 0xFFFF or (shoff != 0 and shnum == 0):
        raise ElfValidationError("extended ELF table numbering is unsupported")

    if phnum:
        if phentsize != 56 or phoff < 64:
            raise ElfValidationError("invalid program-header table")
        _slice(data, phoff, phnum * phentsize, "program-header table")
    for idx in range(phnum):
        ptype, _, offset, _, _, filesz, memsz, _ = struct.unpack_from(
            "<IIQQQQQQ", data, phoff + idx * phentsize
        )
        if ptype == 3:  # PT_INTERP
            raise ElfValidationError("PT_INTERP executable is not a plugin library")
        payload = _slice(data, offset, filesz, "program segment")
        if ptype == 1 and filesz > memsz:  # PT_LOAD
            raise ElfValidationError("load segment file size exceeds memory size")
        if ptype == 2:  # PT_DYNAMIC
            if filesz % 16:
                raise ElfValidationError("truncated dynamic table")
            for pos in range(0, filesz, 16):
                tag, value = struct.unpack_from("<qQ", payload, pos)
                if tag == 0:
                    break
                if tag == 0x6FFFFFFB and value & 0x08000000:  # DT_FLAGS_1 / DF_1_PIE
                    raise ElfValidationError("DF_1_PIE executable is not a plugin library")

    sections = []
    if shnum:
        if shentsize != 64 or shoff < 64:
            raise ElfValidationError("invalid section-header table")
        _slice(data, shoff, shnum * shentsize, "section-header table")
        for idx in range(shnum):
            sec = struct.unpack_from("<IIQQQQIIQQ", data, shoff + idx * shentsize)
            if sec[1] not in (0, 8):  # SHT_NULL, SHT_NOBITS
                _slice(data, sec[4], sec[5], "section payload")
            sections.append(sec)
    elif require_entry:
        raise ElfValidationError("dynamic entry cannot be verified without section headers")

    found = False
    for sec in sections:
        if sec[1] != 11:  # SHT_DYNSYM
            continue
        offset, size, link, entsize = sec[4], sec[5], sec[6], sec[9]
        if entsize != 24 or size % entsize or link >= len(sections):
            raise ElfValidationError("invalid dynamic symbol table")
        str_sec = sections[link]
        if str_sec[1] != 3:  # SHT_STRTAB
            raise ElfValidationError("dynamic symbols must link to a string table")
        strings = _slice(data, str_sec[4], str_sec[5], "dynamic strings")
        for pos in range(offset, offset + size, entsize):
            name, info, other, shndx, _, _ = struct.unpack_from("<IBBHQQ", data, pos)
            if name >= len(strings):
                raise ElfValidationError("symbol name is outside its string table")
            end = strings.find(b"\x00", name)
            if end < 0:
                raise ElfValidationError("unterminated dynamic symbol name")
            if (
                strings[name:end] == ENTRY_SYMBOL
                and (info >> 4) in (1, 2)  # STB_GLOBAL / STB_WEAK
                and (info & 15) == 2  # STT_FUNC
                and (other & 3) in (0, 3)  # STV_DEFAULT / STV_PROTECTED
                and 0 < shndx < len(sections)
            ):
                found = True
    if require_entry and not found:
        raise ElfValidationError("missing defined, exported odji_mod_entry function in .dynsym")
    return ElfReport(machine=machine, entry_found=found, size_bytes=len(data))


def validate_library(path: str | Path, *, require_entry: bool = True) -> ElfReport:
    """Read and validate an on-disk shared library before any device I/O."""
    with Path(path).open("rb") as f:
        data = f.read(MAX_LIBRARY_BYTES + 1)
    return validate_bytes(data, require_entry=require_entry)


def validate_executable_bytes(data: bytes) -> ElfReport:
    """Verify ELF64 little-endian AArch64 executable (ET_DYN PIE or ET_EXEC) bounds."""
    if len(data) > MAX_LIBRARY_BYTES:
        raise ElfValidationError("executable exceeds 64 MiB host size bound")
    header = _slice(data, 0, 64, "ELF header")
    ident = header[:16]
    if ident[:4] != b"\x7fELF":
        raise ElfValidationError("not an ELF file")
    if ident[4:7] != b"\x02\x01\x01":
        raise ElfValidationError("requires ELF64, little-endian, ELF version 1")

    (
        _,
        kind,
        machine,
        version,
        _,
        phoff,
        shoff,
        _,
        ehsize,
        phentsize,
        phnum,
        _,
        shnum,
        _,
    ) = struct.unpack("<16sHHIQQQIHHHHHH", header)
    if kind not in (2, 3) or machine != EM_AARCH64 or version != 1 or ehsize != 64:
        raise ElfValidationError("requires an AArch64 ELF64 executable")
    if phnum == 0 or phnum == 0xFFFF or (shoff != 0 and shnum == 0):
        raise ElfValidationError("invalid or extended ELF program-header count")
    if phentsize != 56 or phoff < 64:
        raise ElfValidationError("invalid program-header table")

    _slice(data, phoff, phnum * phentsize, "program-header table")
    has_load = False
    for idx in range(phnum):
        ptype, _, offset, _, _, filesz, memsz, _ = struct.unpack_from(
            "<IIQQQQQQ", data, phoff + idx * phentsize
        )
        _slice(data, offset, filesz, "program segment")
        if ptype == 1:  # PT_LOAD
            if filesz > memsz:
                raise ElfValidationError("load segment file size exceeds memory size")
            has_load = True
    if not has_load:
        raise ElfValidationError("executable has no PT_LOAD segments")

    return ElfReport(machine=machine, entry_found=False, size_bytes=len(data))


def validate_executable(path: str | Path) -> ElfReport:
    """Read and validate an on-disk AArch64 executable before any device I/O."""
    with Path(path).open("rb") as f:
        data = f.read(MAX_LIBRARY_BYTES + 1)
    return validate_executable_bytes(data)
