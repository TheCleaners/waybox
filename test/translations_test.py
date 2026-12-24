#!/usr/bin/env python3
"""The translations' files (po/), read without gettext's tools:

1. a translated format has the original's conversions (% for %s and the
   like crash or print rubbish), whatever their order (%2$s);
2. po/POTFILES.in lists every source with a text to translate, each once,
   and nothing else.

Usage: translations_test.py <source root>
"""
import ast
import glob
import os
import re
import sys

FORMAT = re.compile(r"%(?:(\d+)\$)?[-+ #0']*(?:\*|\d+)?(?:\.(?:\*|\d+))?"
                    r"(hh|h|ll|l|j|z|t|L)?([diouxXeEfFgGaAcspn%])?")
MARKED = re.compile(r'(?<!\w)(?:_|N_|ngettext)\(\s*"')
DIRS = ("waybox", "wbconf", "agent", "msg")


def conversions(text):
    """{argument number: conversion}; None if one isn't a conversion."""
    out = {}
    following = 1
    for m in FORMAT.finditer(text):
        if m.group(3) is None:
            return None
        if m.group(3) == "%":
            continue
        n = int(m.group(1) or following)
        following = n + 1
        out[n] = (m.group(1) or "", m.group(2) or "", m.group(3))
    return {n: c[1:] for n, c in out.items()}


def entries(path):
    """(line, flags, {"msgid": ..., "msgstr[0]": ...}) of each entry."""
    line_of, flags, fields, last = 0, set(), {}, None
    with open(path, "rb") as f:
        data = f.read()
    charset = re.search(rb"charset=([\w-]+)", data)
    with open(path, encoding=charset.group(1).decode() if charset else "utf-8") as f:
        for n, line in enumerate(f, 1):
            line = line.strip()
            m = re.match(r'(msgctxt|msgid_plural|msgid|msgstr(?:\[\d+\])?)\s+(".*")$', line)
            if (line.startswith("#") or not line or (m and m.group(1) in ("msgid", "msgctxt"))) and \
                    any(k.startswith("msgstr") for k in fields):
                yield line_of, flags, fields
                flags, fields, last = set(), {}, None
            if line.startswith("#,"):
                flags |= {x.strip() for x in line[2:].split(",")}
            elif m:
                last = m.group(1)
                line_of = n
                fields[last] = ast.literal_eval(m.group(2))
            elif line.startswith('"') and last:
                fields[last] += ast.literal_eval(line)
    if fields:
        yield line_of, flags, fields


def main():
    root = sys.argv[1]
    failures = []
    formats = 0
    catalogs = sorted(glob.glob(os.path.join(root, "po", "*.po")))
    for path in catalogs:
        for line, flags, fields in entries(path):
            if "c-format" not in flags or "fuzzy" in flags:
                continue
            of = fields.get("msgid_plural", fields.get("msgid", ""))
            want = conversions(of)
            for key, text in fields.items():
                if not key.startswith("msgstr") or not text:
                    continue
                formats += 1
                got = conversions(text)
                # (a plural form may leave out the number: "one change")
                fewer = "msgid_plural" in fields and got is not None and want is not None and \
                    got.items() <= want.items()
                if got != want and not fewer:
                    failures.append(f"{os.path.basename(path)}:{line}: {text!r} for {of!r}")
    if len(catalogs) < 10 or formats < 10:
        failures.append(f"too little read: {len(catalogs)} catalogs, {formats} formats")

    with open(os.path.join(root, "po", "POTFILES.in"), encoding="utf-8") as f:
        listed = [x.strip() for x in f if x.strip() and not x.startswith("#")]
    marked = {"data/waybox.sh"}
    for folder in DIRS:
        for path in glob.glob(os.path.join(root, folder, "**", "*"), recursive=True):
            if path.endswith((".cpp", ".c", ".h", ".hpp")):
                with open(path, encoding="utf-8") as f:
                    if MARKED.search(f.read()):
                        marked.add(os.path.relpath(path, root))
    failures += [f"po/POTFILES.in: {x} has text to translate, but isn't listed"
                 for x in sorted(marked - set(listed))]
    failures += [f"po/POTFILES.in: {x} has nothing to translate" for x in sorted(set(listed) - marked)]
    failures += [f"po/POTFILES.in: {x} listed twice"
                 for x in sorted({x for x in listed if listed.count(x) > 1})]
    for f in failures:
        print("FAIL:", f)
    print(f"translations: {'FAILED' if failures else 'ok'} "
          f"({formats} formats, {len(listed)} sources)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
