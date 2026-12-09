#!/usr/bin/env python3
"""The GitHub wiki's pages, from doc/: the manual (waybox.texi), one page
a chapter, and the manual pages (*.scd). Run it into a clone of the wiki,
then commit there; the pages say they're generated, so edits go to doc/.

Needs texi2any, scdoc and pandoc.

Usage: doc/wiki.py <wiki-clone>
"""
import os
import re
import subprocess
import sys
import tempfile

DOC = os.path.dirname(os.path.abspath(__file__))
MANS = ["waybox.1", "waybox.5", "waybox-lua.5", "waybox-integration.5",
        "waybox-location-agent.1"]
NOTE = ("<!-- Generated from doc/ in the Waybox repository by doc/wiki.py: "
        "edit the source there, not this page. -->\n\n")


def run(argv, data=None):
    return subprocess.run(argv, input=data, capture_output=True, text=True,
                          check=True).stdout


def page_name(title):
    """A wiki page's file name for a title (GitHub: spaces as hyphens)."""
    return re.sub(r"[^A-Za-z0-9.()-]+", "-", title).strip("-")


def anchor(title):
    """GitHub's anchor for a heading."""
    a = re.sub(r"[^\w\- ]", "", title.lower())
    return a.replace(" ", "-")


def link_mans(text):
    """Mentions of the manual pages, linked to their wiki pages."""
    for m in MANS:
        name, sec = m.rsplit(".", 1)
        text = re.sub(r"\*\*%s\*\*\(%s\)" % (re.escape(name), sec),
                      f"[**{name}**({sec})]({m})", text)
        text = re.sub(r"(?<![\w\[*`-])‘?`%s\(%s\)`’?" % (re.escape(name), sec),
                      f"[`{name}({sec})`]({m})", text)
        text = re.sub(r"(?<![\w\[*`(/-])%s\(%s\)(?![\w`*\]])" % (re.escape(name), sec),
                      f"[{name}({sec})]({m})", text)
    return text


def texi_top(texi):
    """The Top node's text and its menu (chapter: description)."""
    top = texi.split("@top Waybox", 1)[1].split("@insertcopying", 1)[0]
    top = re.sub(r"@(samp|code|command|file)\{([^}]*)\}", r"`\2`", top)
    paragraphs = re.split(r"\n\s*\n", top.strip())
    top = "\n\n".join(" ".join(p.split()) for p in paragraphs)
    menu = {}
    for m in re.finditer(r"^\* ([^:]+)::\s*(.*)$", texi.split("@menu", 1)[1].split("@end menu")[0],
                         re.M):
        if m.group(1) != "Index":
            menu[m.group(1)] = m.group(2).strip()
    return top, menu


def manual(texi, tmp):
    """{chapter title: markdown}, in order."""
    src = re.sub(r"^@cindex .*\n", "", texi, flags=re.M)
    src = re.sub(r"@node Index\n.*?@bye", "@bye", src, flags=re.S)
    src = src.replace("* Index::\n", "")
    path = os.path.join(tmp, "waybox.texi")
    with open(path, "w") as f:
        f.write(src)
    xml = os.path.join(tmp, "waybox.xml")
    subprocess.run(["texi2any", "--docbook", "-o", xml, path], check=True,
                   capture_output=True)
    md = run(["pandoc", "-f", "docbook", "-t", "gfm", "--wrap=none", xml])
    chapters, title = {}, None
    for line in md.splitlines(keepends=True):
        if line.startswith("# "):
            title = line[2:].strip()
            chapters[title] = ""
        elif title is not None:
            chapters[title] += line
    # Where each node's anchor (#Node-name) lives now.
    where = {}
    for t, body in chapters.items():
        where[t.replace(" ", "-")] = page_name(t)
        for h in re.findall(r"^#+ (.+)$", body, re.M):
            where[h.replace(" ", "-")] = page_name(t) + "#" + anchor(h)

    def relink(m):
        return f"]({where.get(m.group(1), '#' + m.group(1))})"
    return {t: link_mans(re.sub(r"\]\(#([^)]+)\)", relink, body).strip() + "\n")
            for t, body in chapters.items()}


def man_page(name):
    """A manual page as markdown, and its one-line summary (NAME)."""
    roff = run(["scdoc"], open(os.path.join(DOC, name + ".scd")).read())
    md = run(["pandoc", "-f", "man", "-t", "gfm", "--wrap=none"], roff)
    summary = ""
    m = re.search(r"^# NAME\s*\n+(.+)$", md, re.M)
    if m:
        summary = re.sub(r"^.*?\s+-\s+", "", m.group(1).replace("\\-", "-")).strip()
    return link_mans(md), summary


def main():
    if len(sys.argv) != 2 or not os.path.isdir(sys.argv[1]):
        print(__doc__)
        return 2
    out = sys.argv[1]
    texi = open(os.path.join(DOC, "waybox.texi")).read()
    top, menu = texi_top(texi)
    with tempfile.TemporaryDirectory(prefix="wb-wiki-") as tmp:
        chapters = manual(texi, tmp)
    written = []

    def write(name, text):
        with open(os.path.join(out, name + ".md"), "w") as f:
            f.write(NOTE + text)
        written.append(name + ".md")

    for i, (t, body) in enumerate(chapters.items()):
        nav = []
        names = list(chapters)
        if i > 0:
            nav.append(f"← [{names[i - 1]}]({page_name(names[i - 1])})")
        nav.append("[Contents](Home)")
        if i + 1 < len(names):
            nav.append(f"[{names[i + 1]}]({page_name(names[i + 1])}) →")
        write(page_name(t), body + "\n---\n\n" + " · ".join(nav) + "\n")
    mans = {}
    for m in MANS:
        md, summary = man_page(m)
        mans[m] = summary
        write(m, md)

    home = ["# Waybox", "", link_mans(top), "", "## Manual", ""]
    for i, t in enumerate(chapters, 1):
        d = menu.get(t, "")
        home.append(f"{i}. [{t}]({page_name(t)})" + (f": {d}" if d else ""))
    home += ["", "## Manual pages", ""]
    for m, s in mans.items():
        name, sec = m.rsplit(".", 1)
        home.append(f"- [{name}({sec})]({m})" + (f": {s}" if s else ""))
    write("Home", "\n".join(home) + "\n")
    side = ["**[Waybox](Home)**", "", "**Manual**", ""]
    side += [f"- [{t}]({page_name(t)})" for t in chapters]
    side += ["", "**Manual pages**", ""]
    side += [f"- [{m.rsplit('.', 1)[0]}({m.rsplit('.', 1)[1]})]({m})" for m in mans]
    write("_Sidebar", "\n".join(side) + "\n")
    print("\n".join(written))
    return 0


if __name__ == "__main__":
    sys.exit(main())
