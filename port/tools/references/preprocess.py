"""A source of the game's side preprocessed as the build compiles it (the platform's preprocessor --
MSVC's on Windows, clang or gcc elsewhere -- with the target's includes, definitions and forced
include, line markers kept), its dialect mapped to ISO C for the parser; of the pragmas, pack and
optimize stay.
"""

from __future__ import annotations

import re
import shutil
import subprocess
import sys
from dataclasses import dataclass, field
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
PORT = ROOT / "port"
DECOMP = ROOT / "external" / "khdays-decomp"

WINDOWS = sys.platform == "win32"


def decomp_defines() -> list[str]:
    """compat/decomp_defines.txt: the definitions, one per line."""
    text = (PORT / "compat" / "decomp_defines.txt").read_text(encoding="utf-8")
    return [line.strip() for line in text.splitlines() if line.strip() and not line.lstrip().startswith("#")]


@dataclass
class Flags:
    """What the khdays-decomp target compiles a source with (port/CMakeLists.txt)."""

    includes: list[Path] = field(default_factory=list)
    defines: list[str] = field(default_factory=list)
    forced: list[Path] = field(default_factory=list)

    @staticmethod
    def game_side() -> "Flags":
        dsprot = next((DECOMP / "src").rglob("dsprot_types.h")).parent
        return Flags(
            includes=[PORT / "compat" / "include", DECOMP / "include", dsprot],
            defines=decomp_defines(),
            forced=[PORT / "compat" / "decomp_compat.h"],
        )

    def arguments(self) -> list[str]:
        if WINDOWS:
            return [f"/I{p}" for p in self.includes] + [f"/D{d}" for d in self.defines] + [
                f"/FI{p}" for p in self.forced
            ]
        args = [f"-I{p}" for p in self.includes] + [f"-D{d}" for d in self.defines]
        for p in self.forced:  # clang and gcc take the file as its own argument here
            args += ["-include", str(p)]
        return args


PRAGMA = re.compile(r"^[ \t]*#[ \t]*pragma\b(?![ \t]+(?:pack|optimize)\b).*$", re.M)
DECLSPEC = re.compile(r"__declspec\s*\(\s*\w+(?:\s*\([^)]*\))?\s*\)")
INLINE = re.compile(r"\b__(?:force)?inline\b")
INT64 = re.compile(r"\b__int64\b")
# C's own calling convention, written out (prepare.py's C of the decomp's
# C++); any other one is no ISO C, and stops the parser
CDECL = re.compile(r"\b__cdecl\b")
# The DS was a 32-bit machine, so on the game's side `long` never means the host's long:
# nitro/types.h keeps u32/s32 as int off mwcc for exactly this reason ("which stays 32 bits
# on a 64-bit host") and layout.py models every DS word at four bytes. On Windows (LLP64)
# sizeof(long)==4 hides the difference; on Linux (LP64) it is eight, and anything that steps
# by sizeof(type) then reads the wrong storage -- above all the hand-inlined APCS varargs
# macros: Text_VSNPrintf_2/Wide's va_arg advances one four-byte slot per argument as on the
# DS, so an eight-byte long desynchronises every argument after it (the camp menu's status
# values came out as garbage). Map bare long to int here, once, for both hosts; `long long`
# (u64/s64) stays: eight bytes and two varargs slots everywhere, as on the DS.
LONG_LONG = re.compile(r"\blong\s+long\b")
UNSIGNED_LONG = re.compile(r"\bunsigned\s+long\b")
BARE_LONG = re.compile(r"\blong\b")
# GCC/Clang's attributes (the mwcc heritage's alignment hints): on Windows compat/decomp_compat.h
# defines them away before the preprocessor writes them out; elsewhere they are stripped here, so
# what the parser sees is the same dialect on both platforms. The parentheses nest (`aligned(32)`
# inside `((...))`), so a lazy regex would stop at the inner one's closing paren and leave an extra
# behind: walk the depth instead.
def _strip_attributes(text: str) -> str:
    out = []
    i = 0
    while True:
        j = text.find("__attribute__", i)
        if j < 0:
            break
        k = j + len("__attribute__")
        while k < len(text) and text[k].isspace():
            k += 1
        out.append(text[i:j])
        if k >= len(text) or text[k] != "(":  # not a use of the attribute after all
            i = j + len("__attribute__")
            continue
        depth = 0
        while k < len(text):
            c = text[k]
            if c == "(":
                depth += 1
            elif c == ")":
                depth -= 1
                if depth == 0:
                    break
            k += 1
        i = k + 1  # past the attribute's own closing paren
    out.append(text[i:])
    return "".join(out)


def _ds_word_widths(text: str) -> str:
    """Bare `long`/`unsigned long` as the DS's 32-bit words (see LONG_LONG above); `long long`
    is kept whole -- its two words must not become two ints for the layout pass either."""
    text = LONG_LONG.sub("\x00ll\x00", text)
    text = UNSIGNED_LONG.sub("unsigned int", text)
    text = BARE_LONG.sub("int", text)
    return text.replace("\x00ll\x00", "long long")


def iso_dialect(text: str) -> str:
    """The preprocessor's dialect in the text mapped to ISO C for the parser."""
    text = PRAGMA.sub("", text)
    text = DECLSPEC.sub("", text)
    text = _strip_attributes(text)
    text = INLINE.sub("inline", text)
    text = CDECL.sub("", text)
    return _ds_word_widths(INT64.sub("long long", text))


class PreprocessError(Exception):
    pass


def compiler(env: dict[str, str]) -> str:
    if WINDOWS:
        cl = shutil.which("cl", path=env.get("PATH") or env.get("Path"))
        if cl is None:
            raise PreprocessError("no cl in the Visual Studio environment")
        return cl
    for name in ("clang", "gcc", "cc"):
        found = shutil.which(name)
        if found is not None:
            return found
    raise PreprocessError("no C preprocessor: install clang or gcc")


def preprocess(source: Path, flags: Flags, env: dict[str, str], cl: str | None = None, raw: bool = False) -> str:
    """`source` preprocessed (line markers kept), in ISO C's dialect -- or as
    the preprocessor wrote it, `raw`."""
    if WINDOWS:
        args = [cl or compiler(env), "/nologo", "/E", "/Zp4"] + flags.arguments()
    else:
        # The packing of the game's structs is emit.py's business (its prelude packs 4, as
        # /Zp4 does on Windows); here only the parser's view matters.
        args = [cl or compiler(env), "-E", "-std=gnu17"] + flags.arguments()
    if source.suffix == ".cpp":
        raise PreprocessError(f"{source}: C++ is not the type pass's")
    r = subprocess.run(
        args + [str(source)], env=env, capture_output=True, text=True, encoding="utf-8", errors="replace"
    )
    if r.returncode:
        raise PreprocessError(f"{source}: the preprocessor failed:\n{r.stderr.strip()[:2000]}")
    return r.stdout if raw else iso_dialect(r.stdout)
