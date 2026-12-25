#!/usr/bin/env python3
"""Integration test: wbconf's rows for programs, and its window's manners.

1. An option set through its control: a path under the home folder with a
   space in it still expands in the shell; one more goes to the program, not
   to the end of a pipeline.
2. A command that isn't surely the program's (sh -c '...'): its options are
   off, said why, and the command is left as it is.
3. A second program with another's name: marked, counted as unsaved, and
   nothing is saved until it has its own. Two that rc.xml has already: said
   which one starts, and no obstacle to saving.
4. rc.xml a link whose file isn't there: refused where the folder isn't
   there either, else written there. The link stays.
5. Every control shown has a name for a screen reader; Tab leaves every
   text field.
6. A file in an encoding that can be read but not written: nothing is
   saved, nor kept in the history, whichever of rc.xml and menu.xml it is.
7. A long status takes a second line; a short one moves nothing.

Skips (exit 77) without a headless display.

Usage: wbconf_rows_test.py <waybox> <wbconf> <schema-dir>
"""
import os
import sys
import wbtest  # noqa: F401 (its environment)
from wbconf_rig import Rig, SKIP, finish, read, said

RC = """<?xml version="1.0" encoding="UTF-8"?>
<openbox_config xmlns="http://openbox.org/3.4/rc">
  <waybox>
    <startup>
%s    </startup>
  </waybox>
</openbox_config>
"""
DEMO = """[Integration]
Name=Demo
Category=Wallpaper
Comment=A picture
Exec=demo-bg
Binary=demo-bg
[Option image]
Flag=-i
Type=image
Label=Image
[Option mode]
Flag=-m
Label=Mode
"""


def program(command, name=None):
    escaped = command.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;")
    return "      <program%s>%s</program>\n" % (f' name="{name}"' if name else "", escaped)


def main():
    if len(sys.argv) != 4:
        print(__doc__)
        return 2
    rig = Rig(*sys.argv[1:4], "rows")
    rc = rig.path("config", "waybox", "rc.xml")
    rig.write(rig.path("config", "waybox", "integrations", "demo.integration"), DEMO)

    def fresh(*programs):
        rig.write(rc, RC % "".join(programs))

    def status(lines):
        return (said(lines, "status-dump:") or [None])[-1]

    fresh()
    if not rig.start():
        rig.close()
        print("SKIP: no headless display")
        return SKIP
    try:
        check(rig, rc, fresh, status)
    except Exception as e:  # noqa: BLE001 (still cleaned up, and said)
        rig.fail(f"{type(e).__name__}: {e}")
    finish(rig, "wbconf_rows")
    return 1 if rig.failures else 0


def check(rig, rc, fresh, status):
    # 1. Options in the right place, still expanded.
    fresh(program("demo-bg 2>&1 | logger", "demo"))
    lines = rig.run(["set:option.demo.image=~/Pictures/My Wall.jpg", "set:option.demo.mode=fit",
                     "save", "status"])
    want = program("demo-bg -i ~/'Pictures/My Wall.jpg' -m fit 2>&1 | logger", "demo")
    rig.check(read(rc) == RC % want, f"options: {read(rc)}")
    rig.check(status(lines) == "Saved and applied.", f"options: {status(lines)}")

    # 2. Not surely the program's: left alone, and said.
    fresh(program("sh -c 'demo-bg -i /x.png'", "demo"), program("true"))
    before = read(rc)
    lines = rig.run(["program-options:demo", "set:option.demo.mode=fit", "changes",
                     "program-options:demo"])
    rig.check(said(lines, "program-options:") == ["demo|off|noted|image=|mode="] * 2,
              f"sh -c: {lines}")
    rig.check(said(lines, "changes-dump:")[0].startswith("0|"), f"sh -c: {lines}")
    rig.check(read(rc) == before, "sh -c: rc.xml changed")
    fresh(program("demo-bg -m fit", "demo"))
    lines = rig.run(["program-options:demo"])
    rig.check(said(lines, "program-options:") == ["demo|on||image=|mode=fit"], f"plain: {lines}")

    # 3. Two of one name.
    taken = "has the same name as another program: give it one of its own to save it"
    fresh(program("true --one"))
    before = read(rc)
    lines = rig.run(["other-program:add:true --two", "other-program:dump", "changes", "save",
                     "status", "other-program:name:second", "other-program:dump", "changes", "save",
                     "status"])
    rows = said(lines, "other-programs:")
    rig.check(len(rows) == 4 and rows[1].startswith("|true --two|") and
              taken in rows[1] and
              taken not in rows[0] + rows[3], f"one name: {rows}")
    counts = [c.split("|")[0] for c in said(lines, "changes-dump:")]
    rig.check(counts == ["1", "1"], f"one name: {lines}")
    rig.check(said(lines, "status-dump:")[0] == "Not saved: two programs are called “true”; "
              "give one another name.", f"one name: {lines}")
    rig.check(status(lines) == "Saved and applied." and read(rc) == before.replace(
        program("true --one"), program("true --one") + program("true --two", "second")),
        f"given its own: {status(lines)} {read(rc)}")
    fresh(program("true --one"), program("true --two"))
    lines = rig.run(["other-program:dump", "set:margins.top=3", "save", "status"])
    rows = said(lines, "other-programs:")
    rig.check(len(rows) == 2 and "Waybox starts only that one" in rows[1] and
              "Waybox starts only" not in rows[0], f"two already: {rows}")
    rig.check(status(lines) == "Saved and applied." and "true --two" in read(rc),
              f"two already: {status(lines)} {read(rc)}")

    # 4. A link that leads nowhere yet.
    fresh()
    dots = rig.path("dotfiles")
    os.unlink(rc)
    os.symlink(os.path.join(dots, "rc.xml"), rc)
    lines = rig.run(["set:margins.top=3", "save", "status"])
    rig.check((status(lines) or "").startswith("Not saved: ") and "whose folder isn't there" in
              status(lines) and os.path.islink(rc) and not os.path.exists(dots),
              f"no folder: {status(lines)}")
    os.mkdir(dots)
    lines = rig.run(["set:margins.top=3", "save", "status"])
    rig.check(status(lines) == "Saved and applied." and os.path.islink(rc) and
              "<top>3</top>" in (read(os.path.join(dots, "rc.xml")) or ""),
              f"a folder: {status(lines)}")
    os.unlink(rc)

    # 5. Names, and Tab.
    fresh(program("demo-bg -m fit", "demo"), program("true"))
    lines = rig.run(["set:inputmethod=custom", "unnamed"], GTK_A11Y="test")
    rig.check(said(lines, "unnamed-dump:") == [""], f"names: {lines}")

    # 6. An encoding read but not written.
    def history():
        return sorted(f for _, _, fs in os.walk(rig.history) for f in fs)

    menu = rig.path("config", "waybox", "menu.xml")
    menu_text = ('<?xml version="1.0"%s?>\n<openbox_menu><menu id="root-menu" label="M">'
                 '<item label="A"><action name="Exit"/></item></menu></openbox_menu>\n')
    odd = ' encoding="UTF-7"'
    for name in ("rc.xml", "menu.xml"):
        fresh()
        rig.write(menu, menu_text % (odd if name == "menu.xml" else ""))
        if name == "rc.xml":
            rig.write(rc, (RC % "").replace(' encoding="UTF-8"', odd))
        before, kept = (read(rc), read(menu)), history()
        lines = rig.run(["set:margins.top=3", "menu-set:1=label=B", "save", "status"])
        said_so = status(lines) or ""
        rig.check(said_so.startswith("Not saved: could not save ") and
                  said_so.endswith(name + ": its text can't be written in its encoding "
                                   "(UTF-7)"), f"{name}: {said_so}")
        rig.check((read(rc), read(menu)) == before, f"{name}: written")
        rig.check(history() == kept, f"{name}: kept in the history")
    os.unlink(menu)

    # 7. The status line's height.
    lines = rig.run(["status-size", "say:Saved and applied.", "status-size",
                     "say:" + "A long message, said in full. " * 8, "status-size", "say:",
                     "status-size"])
    sizes = [tuple(int(n) for n in s.split(",")) for s in said(lines, "status-size:")]
    rig.check(len(sizes) == 4 and [s[0] for s in sizes] == [1, 1, 2, 1] and
              sizes[0][1:] == sizes[1][1:] == sizes[3][1:], f"status line: {sizes}")
    rig.check(len(sizes) == 4 and sizes[2][1] == sizes[0][1], f"window grew: {sizes}")
    print("status line:", sizes)


if __name__ == "__main__":
    sys.exit(main())
