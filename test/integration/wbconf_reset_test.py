#!/usr/bin/env python3
"""Integration test: wbconf's Reset All to Defaults, and Undo Reset.

rc.xml, the menu and the launch options hold the user's own settings, and
more is changed without saving, in the ordinary settings and the custom
editors alike (monitors, shortcuts, window rules, the menu, GTK, launch
options). Then:
- the dialog lists each area that differs, and only those;
- reset: every editor at its defaults, nothing written;
- Undo Reset: exactly the changes there were before it, and saving them
  writes what saving without the reset does;
- edits made since the reset: asked before they're lost;
- an area unchecked is left alone;
- reset and saved: what's never reset (the autostart script) is untouched,
  and the history's Undo brings every file back;
- all at its default: said, nothing to reset.

Skips (exit 77) without a headless display.

Usage: wbconf_reset_test.py <waybox> <wbconf> <schema-dir>
"""
import os
import sys
import wbconf_rig
from wbconf_rig import read, said

RC = """<?xml version="1.0" encoding="UTF-8"?>
<openbox_config xmlns="http://openbox.org/3.4/rc">
  <!-- my own notes -->
  <theme><name>Mine</name></theme>
  <desktops><number>6</number></desktops>
  <keyboard>
    <keybind key="W-F9"><action name="Execute"><command>mine</command></action></keybind>
  </keyboard>
  <applications>
    <application class="foot"><layer>above</layer></application>
    <application class="gimp"><maximized>yes</maximized></application>
  </applications>
  <waybox>
    <startup><program name="first">first-program</program></startup>
    <outputs><output name="HEADLESS-1" scale="1.5"/></outputs>
  </waybox>
</openbox_config>
"""
MENU = """<?xml version="1.0" encoding="UTF-8"?>
<openbox_menu xmlns="http://openbox.org/3.4/menu">
  <menu id="root-menu" label="Mine">
    <item label="Terminal"><action name="Execute"><command>foot</command></action></item>
  </menu>
</openbox_menu>
"""
SCRIPT = "#!/bin/sh\nfirst-program &\n"
APP = "[Desktop Entry]\nType=Application\nName={0}\nExec={0} %u\n"

# Changes not saved, one or more in each editor.
EDITS = ["set:desktops.names=One,Two", "set:gtk.size=40",
         "set:monitor.HEADLESS-1.rotation=90", "menu-set:1=label=Console",
         "menu-add:item", "menu-set:2=label=Second", "menu-option:2=command=second",
         "rule-set:1=title=main*", "rule-remove:2", "rule-add", "rule-set:3=program=mpv",
         "rule-set:3=layer=below", "shortcut-add:W-F8=Close", "shortcut-keys:W-F9=W-F7",
         "launch:pick=player.desktop", "launch:args=--loud"]


def main():
    if len(sys.argv) != 4:
        print(__doc__)
        return 2
    rig = wbconf_rig.Rig(*sys.argv[1:], "wbreset")
    try:
        return run_test(rig)
    finally:
        rig.close()


def run_test(rig):
    files = {rig.path("config", "waybox", "rc.xml"): RC,
             rig.path("config", "waybox", "menu.xml"): MENU,
             rig.path("config", "waybox", "autostart"): SCRIPT}
    rig.env["WBCONF_TEST_CHOICE"] = "monitors-keep"
    for path, text in files.items():
        rig.write(path, text)
    for app in ("browser", "player"):
        rig.write(rig.path("sys", "applications", app + ".desktop"), APP.format(app))
    if not rig.start():
        print("SKIP: headless backend did not bring up a display", file=sys.stderr)
        return wbconf_rig.SKIP
    rig.run(["launch:pick=browser.desktop", "launch:env=A=1", "save"])

    def snapshot():
        out = {}
        for top in (rig.cfg, rig.path("data")):
            for folder, _, names in os.walk(top):
                if "glib-2.0" in folder:
                    continue  # GSettings' own file: compared by what the editors show
                for n in names:
                    path = os.path.join(folder, n)
                    out[os.path.relpath(path, rig.workdir)] = read(path)
        return out

    first = snapshot()

    def areas(line):
        return {a.split("=", 1)[0].rstrip("+-"): a for a in line.split("|")[:-2]}

    # Reset, and undone.
    out = rig.run(EDITS + ["changes", "rules", "menu", "shortcuts", "reset-open", "reset-dump",
                           "reset-go", "reset-dump", "rules", "changes", "reset-undo",
                           "reset-dump", "changes", "rules", "menu", "shortcuts"])
    dumps = said(out, "reset-dump:")
    want = {"settings", "theme", "monitors", "programs", "shortcuts", "rules", "menu", "launch"}
    if os.path.exists("/usr/share/glib-2.0/schemas/org.gnome.desktop.interface.gschema.xml"):
        want.add("gtk")
    rig.check(len(dumps) == 3 and set(areas(dumps[0])) == want and dumps[0].endswith("undo:hidden"),
              f"the areas listed: {dumps[:1]}")
    rig.check(len(dumps) == 3 and dumps[0].count("+=") == len(want), "an area not checked at first")
    rig.check(len(dumps) == 3 and "2 settings" in dumps[0] and "2 rules removed" in dumps[0] and
              "2 applications" in dumps[0], f"the areas' counts: {dumps[:1]}")
    rig.check(len(dumps) == 3 and dumps[1] == "closed|undo:shown",
              f"after the reset, still not at the defaults: {dumps[1:2]}")
    rig.check(len(dumps) == 3 and dumps[2].endswith("undo:hidden") and
              set(areas(dumps[2])) == want, f"after Undo Reset: {dumps[2:]}")
    changes = said(out, "changes-dump:")
    rig.check(len(changes) == 3 and changes[0] == changes[2],
              f"the unsaved changes, before the reset and after Undo Reset:\n{changes[:1]}\n"
              f"{changes[2:]}")
    rig.check(len(changes) == 3 and changes[1] != changes[0], "the reset changed nothing")

    def groups(kind):
        """What each such dump lists: its first line and those after it."""
        found = []
        for line in out:
            if line.startswith(kind + "-dump:"):
                found.append([line])
            elif found and line.startswith(kind + "|"):
                found[-1].append(line)
        return found
    rules, menus = groups("rule"), groups("menu")
    rig.check(len(rules) == 3 and rules[0] == rules[2] and rules[1] != rules[0],
              f"the rules before, reset, after: {rules}")
    rig.check(len(menus) == 2 and menus[0] == menus[1], f"the menu before and after: {menus}")
    rig.check(snapshot() == first, "something was written without saving")

    # Undone, then saved: as saving without having reset.
    rig.run(EDITS + ["save"])
    plain = snapshot()
    rig.run(["history-open", "history-undo:0"])
    rig.check(snapshot() == first, "the first save not undone")
    rig.run(EDITS + ["reset-open", "reset-go", "reset-undo", "save"])
    now = snapshot()
    rig.check(now == plain, "saved after Undo Reset, not as without the reset: " + "\n".join(
        f"{f}:\n{plain.get(f)}\n--- not\n{now.get(f)}" for f in {*now, *plain}
        if now.get(f) != plain.get(f)))
    rig.check(plain != first, "the edits saved nothing")
    rig.check('transform="90"' in plain["config/waybox/rc.xml"], "the monitor edit wasn't saved")

    # Edits since the reset; an area left out; saved, and undone from the
    # history.
    out = rig.run(["reset-open", "reset-check:menu", "reset-go", "set:desktops.number=9",
                   "choice:cancel", "reset-undo", "reset-dump", "choice:undo-reset", "reset-undo",
                   "reset-dump", "changes", "reset-open", "reset-check:menu", "reset-go",
                   "choice:monitors-keep", "save", "status", "reset-dump"])
    dumps = said(out, "reset-dump:")
    rig.check(len(dumps) == 3 and dumps[0].endswith("undo:shown"),
              f"edits made since the reset lost without asking: {dumps[:1]}")
    rig.check(len(dumps) == 3 and dumps[1].endswith("undo:hidden") and
              said(out, "changes-dump:")[0].startswith("0|"),
              f"not undone when asked to: {dumps[1:2]} {said(out, 'changes-dump:')}")
    rig.check(len(dumps) == 3 and list(areas(dumps[2])) == ["menu"] and
              dumps[2].endswith("undo:hidden"), f"after saving the reset: {dumps[2:]}")
    reset = snapshot()
    rc, menu, script = ("config/waybox/" + n for n in ("rc.xml", "menu.xml", "autostart"))
    rig.check(reset[menu] == plain[menu], "the menu, unchecked, was reset")
    rig.check(reset[script] == SCRIPT, "the autostart script was changed")
    rig.check("my own notes" in reset[rc], "the reset lost rc.xml's comments")
    for gone in ("<number>", "Mine", "HEADLESS-1", 'class="foot"', "W-F7"):
        rig.check(gone not in reset[rc], f"{gone} is still in rc.xml after the reset")
    rig.check('<program name="first" enabled="no">first-program<' in reset[rc],
              "the program's still started (or its command is lost)")
    rig.check("data/applications/browser.desktop" not in reset, "launch options not removed")
    out = rig.run(["history-open", "history-undo:0", "history"])
    now = snapshot()
    rig.check(now == plain, f"the saved reset undone, {[f for f in {*now, *plain} if now.get(f) != plain.get(f)]}"
                            f" differ: {said(out, 'history-dump:')}")

    # The menu too, then nothing is left.
    out = rig.run(["reset-open", "reset-go", "save", "reset-open", "reset-dump"])
    dumps = said(out, "reset-dump:")
    rig.check(dumps == ["open|undo:hidden"], f"all reset, still listed: {dumps}")
    with open(rig.env["WBCONF_DEFAULT_MENU"]) as f:
        rig.check(snapshot()[menu] == f.read(), "the menu isn't Waybox's own after the reset")
    return wbconf_rig.finish(rig, "wbconf reset")


if __name__ == "__main__":
    sys.exit(main())
