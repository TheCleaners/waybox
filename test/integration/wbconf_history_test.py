#!/usr/bin/env python3
"""Integration test: wbconf's history of saves, and undoing them.

One save changes rc.xml (private, 0600), the menu (a link into a dotfiles
folder), the autostart script, GTK's settings (settings.ini, GSettings) and an
application's launch options (a file made by it). Then:
- it's in the history, readable by the user alone, in words; no .bak;
- undone: every file exactly as it was, permissions too, the link still a
  link, the files it made gone, the editors showing the old values;
- the undo undone: the save's files again;
- a file changed outside wbconf since: said, and kept when cancelled or
  with "Undo the Rest"; replaced only when asked, and that can be undone;
- an undo that can't write one of the files changes none, and says why;
- an rc.xml that can't be read: put back from the history, and saving
  works again;
- changes not saved yet: nothing can be undone until they're dealt with;
- nowhere to keep the history: FILE.bak, as private as the file, and the
  status says the save can't be undone;
- monitor settings no one confirmed: putting them back is in the history;
- the comparison with the defaults: a setting's, a file's.

Skips (exit 77) without a headless display.

Usage: wbconf_history_test.py <waybox> <wbconf> <schema-dir>
"""
import os
import shutil
import sys
import wbconf_rig
from wbconf_rig import mode, read, said

RC = """<?xml version="1.0" encoding="UTF-8"?>
<openbox_config xmlns="http://openbox.org/3.4/rc">
  <!-- my own notes -->
  <desktops><number>4</number></desktops>
</openbox_config>
"""
MENU = """<?xml version="1.0" encoding="UTF-8"?>
<openbox_menu xmlns="http://openbox.org/3.4/menu">
  <menu id="root-menu" label="Mine">
    <item label="Terminal"><action name="Execute"><command>foot</command></action></item>
    <item label="Files"><action name="Execute"><command>thunar</command></action></item>
  </menu>
</openbox_menu>
"""
SCRIPT = "#!/bin/sh\n# mine\nfirst-program &\nsecond-program &\n"
BROWSER = "[Desktop Entry]\nType=Application\nName=Browser\nExec=browser %u\n"


def main():
    if len(sys.argv) != 4:
        print(__doc__)
        return 2
    rig = wbconf_rig.Rig(*sys.argv[1:], "wbhistory", outputs=2)
    try:
        return run_test(rig)
    finally:
        rig.close()


def run_test(rig):
    rc = rig.path("config", "waybox", "rc.xml")
    menu = rig.path("config", "waybox", "menu.xml")
    menu_file = rig.path("dotfiles", "menu.xml")
    script = rig.path("config", "waybox", "autostart")
    gtk = rig.path("config", "gtk-3.0", "settings.ini")
    launcher = rig.path("data", "applications", "browser.desktop")
    rig.write(rc, RC, 0o600)
    rig.write(menu_file, MENU, 0o640)
    os.symlink(menu_file, menu)
    rig.write(script, SCRIPT, 0o755)
    rig.write(gtk, "[Settings]\ngtk-cursor-theme-size=24\n")
    rig.write(rig.path("sys", "applications", "browser.desktop"), BROWSER)
    if not rig.start():
        print("SKIP: headless backend did not bring up a display", file=sys.stderr)
        return wbconf_rig.SKIP
    files = [rc, menu_file, script, gtk, launcher]

    def snapshot():
        return {f: (read(f), mode(f)) if os.path.exists(f) else None for f in files}

    def differing(want):
        now = snapshot()
        return [os.path.relpath(f, rig.workdir) for f in files if now[f] != want[f]]

    first = snapshot()

    # A save over all of them.
    out = rig.run(["history-open", "history", "history-close",
                   "set:desktops.number=6", "set:script.3=off", "set:gtk.size=40", "menu-set:1=label=Console",
                   "launch:pick=browser.desktop", "launch:env=A=1", "save", "status",
                   "history-open", "history"])
    dumps = said(out, "history-dump:")
    rig.check(len(dumps) == 2 and dumps[0] == "0|note=", f"an empty history: {dumps}")
    rig.check(len(dumps) == 2 and dumps[1].startswith("1|") and ";undo" in dumps[1],
              f"the save in the history: {dumps}")
    rig.check(not any("can't be undone" in s for s in said(out, "status-dump:")),
              f"the status: {said(out, 'status-dump:')}")
    saved = snapshot()
    rig.check(all(saved[f] != first[f] for f in files),
              f"the save changed only {[f for f in files if saved[f] != first[f]]}")
    rig.check(saved[rc][1] == 0o600 and saved[menu_file][1] == 0o640, "permissions changed by saving")
    rig.check(os.path.islink(menu), "the menu's link was replaced by a file")
    baks = [os.path.join(d, n) for d, _, names in os.walk(rig.cfg) for n in names if ".bak" in n]
    rig.check(not baks, f"backups beside the files too: {baks}")
    kept = [os.path.join(rig.history, n) for n in os.listdir(rig.history)]
    rig.check(len(kept) == 1 and mode(kept[0]) == 0o600 and mode(rig.history) == 0o700,
              f"the history isn't private: {[(k, oct(mode(k))) for k in kept]}")
    rig.check("Browser" in read(kept[0]) and "Console" in read(kept[0]), "no words kept")

    keyfile = rig.path("config", "glib-2.0", "settings", "keyfile")
    if os.path.exists("/usr/share/glib-2.0/schemas/org.gnome.desktop.interface.gschema.xml"):
        rig.check("cursor-size=40" in (read(keyfile) or ""), "GTK's setting not saved")

    # Undone, in another wbconf; and compared with the defaults.
    out = rig.run(["compare:@desktops.number", "search:@modified", "compare:@desktops.number",
                   "history-open", "history-undo:0", "history", "changes",
                   "compare:@desktops.number", "compare:rc.xml"])
    dumps = said(out, "history-dump:")
    rig.check(not differing(first), f"not as before the save: {differing(first)}")
    rig.check(os.path.islink(menu), "undoing replaced the menu's link by a file")
    rig.check(dumps and dumps[0].startswith("2|Undone: ") and ";-|note=Undone. " in dumps[0],
              f"the history after an undo: {dumps}")
    changes = said(out, "changes-dump:")
    rig.check(changes and changes[0].startswith("0|"), f"unsaved after an undo: {changes}")
    compares = said(out, "compare:")
    rig.check(len(compares) == 4 and "Now: 6" in compares[0] and "Default: 4" in compares[0] and
              compares[0].endswith("|") and compares[1].endswith("|Default: 4") and
              "Now: 4" in compares[2] and "only in yours" in compares[3],
              f"compared with the defaults: {compares}")

    keys = read(keyfile) or ""
    rig.check("cursor-size" not in keys, f"GTK's setting not put back: {keys}")

    # The undo undone.
    out = rig.run(["history-open", "history-undo:0", "history"])
    rig.check(not differing(saved), f"redone, not as saved: {differing(saved)}")
    dumps = said(out, "history-dump:")
    rig.check(dumps and dumps[0].startswith("3|Redone: "), f"the history after redoing: {dumps}")

    # rc.xml changed outside. (The redo, entry 0, wrote what's undone.)
    outside = read(rc).replace("my own notes", "changed by hand")
    rig.write(rc, outside, 0o600)
    out = rig.run(["choice:undo-cancel", "history-open", "history-undo:0", "history"])
    asked = said(out, "history-asked:")
    rig.check(len(asked) == 1 and "rc.xml: changed outside wbconf since" in asked[0] and
              "menu.xml" not in asked[0], f"asked about the outside change: {asked}")
    rig.check(read(rc) == outside and read(menu_file) == saved[menu_file][0],
              "cancelled, yet something changed")
    out = rig.run(["choice:undo-rest", "history-open", "history-undo:0", "history"])
    rig.check(read(rc) == outside, "Undo the Rest wrote over the file changed outside")
    rig.check([f for f in differing(first) if not f.endswith("rc.xml")] == [],
              f"Undo the Rest left {differing(first)}")
    dumps = said(out, "history-dump:")
    rig.check(dumps and "Partly undone: " in dumps[0], f"a partial undo: {dumps}")
    out = rig.run(["choice:undo-replace", "history-open", "history-undo:1", "history",
                   "history-undo:0"])
    rig.check(len(said(out, "history-asked:")) >= 1, "replaced without asking")
    rig.check(read(rc) == outside, "what was replaced couldn't be brought back")

    # An undo that fails on one file (root may write anywhere: not then).
    out = rig.run(["set:desktops.number=7", "menu-set:1=label=Shell", "save"])
    before_failure = snapshot()
    if os.geteuid() != 0:
        os.chmod(os.path.dirname(menu_file), 0o500)
        out = rig.run(["history-open", "history-undo:0", "history"])
        os.chmod(os.path.dirname(menu_file), 0o755)
        dumps = said(out, "history-dump:")
        rig.check(dumps and "note=Not undone, and nothing was changed." in dumps[0] and
                  "menu.xml" in dumps[0], f"a failed undo said: {dumps}")
        rig.check(not differing(before_failure),
                  f"a failed undo changed {differing(before_failure)}")

    # Unsaved changes: no undoing.
    out = rig.run(["set:desktops.number=9", "history-open", "history", "history-undo:0", "changes"])
    dumps = said(out, "history-dump:")
    rig.check(dumps and ";off" in dumps[0] and ";undo" not in dumps[0] and
              "not saved yet" in dumps[0], f"with unsaved changes: {dumps}")
    rig.check(not differing(before_failure), "undone over unsaved changes")

    # rc.xml broken by hand: undone from here, and saving works again.
    rig.write(rc, "<openbox_config", 0o600)
    rig.run(["set:desktops.number=3", "save", "choice:undo-replace", "history-open",
             "history-undo:0", "history-close", "set:desktops.number=5", "save"])
    rig.check("<number>5</number>" in read(rc) and "changed by hand" in read(rc),
              f"a broken rc.xml not repaired: {read(rc)}")

    # Monitor settings put back by themselves.
    count = len(os.listdir(rig.history))
    rig.run(["set:arrange.HEADLESS-2=0,720", "save"], WBCONF_TEST_CHOICE="monitors-revert")
    out = rig.run(["history-open", "history"])
    dumps = said(out, "history-dump:")
    rig.check(dumps and dumps[0].startswith(f"{count + 2}|Previous monitor settings put back;"),
              f"monitors put back: {dumps}")

    # Nowhere to keep it: beside the file, as private as it.
    shutil.rmtree(os.path.join(rig.state, "wbconf"))
    rig.write(os.path.join(rig.state, "wbconf"), "in the way")
    was = read(rc)
    out = rig.run(["set:desktops.number=8", "save", "status"])
    status = said(out, "status-dump:")
    rig.check("<number>8</number>" in read(rc), "not saved without a history")
    rig.check(read(rc + ".bak") == was and mode(rc + ".bak") == 0o600,
              "no private .bak without a history")
    rig.check(status and "can't be undone" in status[-1], f"the status without a history: {status}")
    return wbconf_rig.finish(rig, "wbconf history")


if __name__ == "__main__":
    sys.exit(main())
