#!/usr/bin/env python3
"""Every setting the code reads is in waybox(5), where it belongs.

What's read comes from the code itself: the XPath expressions
(//ob:waybox/ob:idle) in config.cpp, and the names in the functions that
use them (attributes, elements, the values compared with); app_rule_xml.cpp's
reader; the themerc keys of Waybox's own in theme.cpp. Each name must be in
the part of the page about its element: <waybox>'s have a paragraph each
(*<idle>*), the rest a section ("## Keyboard").

Usage: documented_settings_test.py <source root>
"""
import os
import re
import sys

NAME = re.compile(r'"([A-Za-z][A-Za-z]*)"')
XPATH = re.compile(r'"//((?:ob:\w+/{0,2})+)"')
# Booleans: described once for the whole page.
BOOLEANS = {"yes", "no", "true", "false"}


def without_comments(text):
    return re.sub(r"/\*.*?\*/", "", text, flags=re.S)


def functions(text):
    """{name: body} of the functions at the top level."""
    out = {}
    for m in re.finditer(r"^[A-Za-z][^\n;=]*?\b(\w+)\(([^;{}]*)\)\s*\{\n(.*?)^\}", text, re.S | re.M):
        out[m.group(1)] = m.group(3)
    return out


def parts(page):
    """The page's sections by title, and <waybox>'s paragraphs by element."""
    sections = {}
    for m in re.finditer(r"^#+ ([^\n]+)\n(.*?)(?=^#+ |\Z)", page, re.S | re.M):
        sections[m.group(1)] = m.group(2)
    # (the first example ends the introduction)
    extensions = sections.get("Waybox extensions", "").split("\n```\n")[-1]
    elements = {}
    for m in re.finditer(r"^\*<(\w+)[^\n]*\n(.*?)(?=^\*<|\Z)", extensions, re.S | re.M):
        elements[m.group(1)] = m.group(0)
    return sections, elements


def says(text, name):
    return re.search(r"(?<![\w.])" + re.escape(name) + r"(?!\w)", text) is not None


def main():
    root = sys.argv[1]

    def read(*path):
        with open(os.path.join(root, *path), encoding="utf-8") as f:
            return f.read()

    sections, elements = parts(read("doc", "waybox.5.scd"))
    failures = []
    checked = 0

    def section_of(element):
        for title, text in sections.items():
            if title != "Waybox extensions" and re.search(rf"^ *<{element}[ >]", text, re.M):
                return title, text
        return None, ""

    def check(where, text, names, reader):
        nonlocal checked
        for name in sorted(set(names) - BOOLEANS):
            checked += 1
            if not says(text, name):
                failures.append(f"waybox(5), {where}: nothing about {name!r} ({reader})")

    config = functions(without_comments(read("waybox", "config.cpp")))
    for function, body in config.items():
        paths = [[s.removeprefix("ob:") for s in re.split("/+", m.group(1)) if s]
                 for m in XPATH.finditer(body)]
        if not paths:
            continue
        if len(paths) == 1:
            # The function is about this one: the names in it, and in the
            # readers it calls that have no path of their own.
            code = body
            for other, text in config.items():
                if other != function and other.startswith("parse_") and \
                        re.search(rf"\b{other}\(", body) and not XPATH.search(text):
                    code += text
            paths[0] += NAME.findall(code)
        for first, *names in paths:
            if first == "waybox":
                element = names.pop(0)
                # (<outputs><output>: the paragraph is the outer one's)
                if element not in elements:
                    failures.append(f"waybox(5): no paragraph for <waybox><{element}> ({function})")
                    continue
                check(f"<{element}>", elements[element], names, function)
            else:
                title, text = section_of(first)
                if title is None:
                    failures.append(f"waybox(5): no section for <{first}> ({function})")
                    continue
                check(title, text, names, function)

    rules = functions(without_comments(read("waybox", "app_rule_xml.cpp"))).get("read_app_rule", "")
    check("Applications", sections.get("Applications", ""), NAME.findall(rules), "read_app_rule")

    keys = re.findall(r'"(waybox\.[a-z.]+)"', read("waybox", "theme.cpp"))
    check("THEMES", sections.get("THEMES", ""), keys, "theme.cpp")

    # (that the names are still found, should the code change shape)
    if len(elements) < 15 or len(keys) < 3 or not rules or checked < 100:
        failures.append(f"too little found to check: {len(elements)} elements, {len(keys)} theme "
                        f"keys, {checked} names: this test needs changing")
    for f in failures:
        print("FAIL:", f)
    print(f"documented_settings: {'FAILED' if failures else 'ok'} ({checked} names)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
