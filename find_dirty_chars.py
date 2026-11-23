#!/usr/bin/env python3
"""Find dirty (invisible / zero-width / non-printing) characters in source files.

Why: a U+200B, U+FEFF, U+00A0 or a stray control byte inside a C file is invisible
in every editor, survives copy-paste, and can silently break a macro, a string
literal or a `#define`. This walks a directory recursively and reports
`path:line:col  U+XXXX  NAME  <context>` for every character that should not be
there.

What counts as dirty:
  * Unicode categories Cf (format), Cc (control), Zl, Zp, Zs
    - except TAB, LF, CR which are legitimate in source
  * a list of known sneaky code points (zero-width spaces, BOM, NBSP, soft hyphen,
    line/paragraph separators, hangul filler, braille blank, ...)
  * invalid UTF-8 byte sequences (reported with the byte offset)
  * optionally: a stray CR (old-Mac line ending) via --crlf

Usage:
  python3 find_dirty_chars.py                     # scan the current directory
  python3 find_dirty_chars.py path/to/dir
  python3 find_dirty_chars.py . --all             # include binary-looking files
  python3 find_dirty_chars.py . --crlf            # also report bare CR
  python3 find_dirty_chars.py . --ext .c,.h,.cpp  # restrict by extension

Exit code: 0 when clean, 1 when something was found, 2 on a usage error.
"""
from __future__ import annotations

import argparse
import os
import sys
import unicodedata
from collections import Counter

SKIP_DIRS = {".git", ".hg", ".svn", "node_modules", "out", "build", ".cache",
             "__pycache__", ".venv", "venv", "dist", ".idea", ".vscode"}

BINARY_EXT = {".o", ".a", ".so", ".dylib", ".bin", ".img", ".png", ".jpg", ".jpeg",
              ".gif", ".zip", ".gz", ".xz", ".zst", ".pdf", ".macho", ".elf",
              ".dtb", ".fdt", ".mbn", ".fw", ".cpio", ".lock"}

# Invisible code points that are never legitimate in source.
SNEAKY = {
    0x00A0: "NO-BREAK SPACE",
    0x00AD: "SOFT HYPHEN",
    0x034F: "COMBINING GRAPHEME JOINER",
    0x061C: "ARABIC LETTER MARK",
    0x115F: "HANGUL CHOSEONG FILLER",
    0x1160: "HANGUL JUNGSEONG FILLER",
    0x17B4: "KHMER VOWEL INHERENT AQ",
    0x17B5: "KHMER VOWEL INHERENT AA",
    0x180E: "MONGOLIAN VOWEL SEPARATOR",
    0x2000: "EN QUAD",
    0x2001: "EM QUAD",
    0x2002: "EN SPACE",
    0x2003: "EM SPACE",
    0x2004: "THREE-PER-EM SPACE",
    0x2005: "FOUR-PER-EM SPACE",
    0x2006: "SIX-PER-EM SPACE",
    0x2007: "FIGURE SPACE",
    0x2008: "PUNCTUATION SPACE",
    0x2009: "THIN SPACE",
    0x200A: "HAIR SPACE",
    0x200B: "ZERO WIDTH SPACE",
    0x200C: "ZERO WIDTH NON-JOINER",
    0x200D: "ZERO WIDTH JOINER",
    0x200E: "LEFT-TO-RIGHT MARK",
    0x200F: "RIGHT-TO-LEFT MARK",
    0x2028: "LINE SEPARATOR",
    0x2029: "PARAGRAPH SEPARATOR",
    0x202A: "LEFT-TO-RIGHT EMBEDDING",
    0x202B: "RIGHT-TO-LEFT EMBEDDING",
    0x202C: "POP DIRECTIONAL FORMATTING",
    0x202D: "LEFT-TO-RIGHT OVERRIDE",
    0x202E: "RIGHT-TO-LEFT OVERRIDE",
    0x202F: "NARROW NO-BREAK SPACE",
    0x205F: "MEDIUM MATHEMATICAL SPACE",
    0x2060: "WORD JOINER",
    0x2061: "FUNCTION APPLICATION",
    0x2062: "INVISIBLE TIMES",
    0x2063: "INVISIBLE SEPARATOR",
    0x2064: "INVISIBLE PLUS",
    0x2066: "LEFT-TO-RIGHT ISOLATE",
    0x2067: "RIGHT-TO-LEFT ISOLATE",
    0x2068: "FIRST STRONG ISOLATE",
    0x2069: "POP DIRECTIONAL ISOLATE",
    0x206A: "INHIBIT SYMMETRIC SWAPPING",
    0x206F: "NOMINAL DIGIT SHAPES",
    0x2800: "BRAILLE PATTERN BLANK",
    0x3000: "IDEOGRAPHIC SPACE",
    0x3164: "HANGUL FILLER",
    0xFEFF: "ZERO WIDTH NO-BREAK SPACE / BOM",
    0xFFA0: "HALFWIDTH HANGUL FILLER",
    0xFFF9: "INTERLINEAR ANNOTATION ANCHOR",
    0xFFFA: "INTERLINEAR ANNOTATION SEPARATOR",
    0xFFFB: "INTERLINEAR ANNOTATION TERMINATOR",
}


def suspicious(ch: str, report_cr: bool) -> bool:
    cp = ord(ch)
    if ch in "\t\n":
        return False
    if ch == "\r":
        return report_cr
    if cp in SNEAKY:
        return True
    cat = unicodedata.category(ch)
    if cat in ("Cf", "Cc", "Zl", "Zp"):
        return True
    if cat == "Zs" and cp != 0x20:
        return True
    return False


def name_of(cp: int) -> str:
    return SNEAKY.get(cp) or unicodedata.name(chr(cp), "UNKNOWN")


def context(text: str, index: int, width: int = 24) -> str:
    """ASCII-only neighbourhood, so the report survives any console encoding."""
    lo = max(0, index - width)
    hi = min(len(text), index + width)
    out = []
    for ch in text[lo:hi]:
        if ch == "\n":
            out.append("\\n")
        elif ch == "\t":
            out.append("\\t")
        elif ch == "\r":
            out.append("\\r")
        elif " " <= ch <= "~":
            out.append(ch)
        else:
            out.append("\\u%04x" % ord(ch))
    return "".join(out)


def scan_file(path: str, report_cr: bool) -> tuple[list[str], Counter]:
    findings: list[str] = []
    tally: Counter = Counter()
    with open(path, "rb") as fh:
        raw = fh.read()
    if not raw:
        return findings, tally

    try:
        text = raw.decode("utf-8")
    except UnicodeDecodeError as exc:
        findings.append("%s: byte %d: invalid UTF-8 (%s); bytes %s"
                        % (path, exc.start, exc.reason, raw[exc.start:exc.start + 8].hex(" ")))
        tally["invalid-utf8"] += 1
        text = raw.decode("utf-8", errors="replace")

    line = 1
    col = 1
    for i, ch in enumerate(text):
        if suspicious(ch, report_cr):
            cp = ord(ch)
            findings.append("%s:%d:%d: U+%04X %s  <%s>"
                            % (path, line, col, cp, name_of(cp), context(text, i)))
            tally["U+%04X" % cp] += 1
        if ch == "\n":
            line += 1
            col = 1
        else:
            col += 1
    return findings, tally


def main() -> int:
    ap = argparse.ArgumentParser(description="Find invisible/dirty characters in source files.")
    ap.add_argument("path", nargs="?", default=".", help="directory (or file) to scan")
    ap.add_argument("--ext", default="", help="comma separated extension filter, e.g. .c,.h,.cpp")
    ap.add_argument("--all", action="store_true", help="do not skip binary-looking files")
    ap.add_argument("--crlf", action="store_true", help="also report bare CR characters")
    ap.add_argument("--quiet", action="store_true", help="only print the summary")
    args = ap.parse_args()

    root = args.path
    if not os.path.exists(root):
        print("no such path: %s" % root, file=sys.stderr)
        return 2

    ext_filter = tuple(e.strip() for e in args.ext.split(",") if e.strip()) or None

    files = []
    if os.path.isfile(root):
        files.append(root)
    else:
        for dirpath, dirnames, filenames in os.walk(root):
            dirnames[:] = sorted(d for d in dirnames if d not in SKIP_DIRS)
            for name in sorted(filenames):
                full = os.path.join(dirpath, name)
                if ext_filter:
                    if not name.lower().endswith(ext_filter):
                        continue
                elif not args.all:
                    if os.path.splitext(name)[1].lower() in BINARY_EXT:
                        continue
                files.append(full)

    all_findings: list[str] = []
    total: Counter = Counter()
    scanned = 0
    skipped_binary = 0

    for path in files:
        try:
            with open(path, "rb") as fh:
                head = fh.read(8192)
            if not args.all and b"\x00" in head:
                skipped_binary += 1
                continue
            findings, tally = scan_file(path, args.crlf)
        except OSError as exc:
            print("cannot read %s: %s" % (path, exc), file=sys.stderr)
            continue
        scanned += 1
        if findings:
            all_findings.extend(findings)
            total.update(tally)

    if not args.quiet:
        for line in all_findings:
            print(line)

    print()
    print("scanned %d files, skipped %d binary, %d finding(s)"
          % (scanned, skipped_binary, sum(total.values())))
    for key, count in total.most_common():
        print("  %-12s %d" % (key, count))
    return 1 if total else 0


if __name__ == "__main__":
    sys.exit(main())
