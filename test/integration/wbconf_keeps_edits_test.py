#!/usr/bin/env python3
"""Integration test: wbconf's Save & Apply when things aren't as it read
them, or don't work. What the user has here is never dropped or reported
saved when it isn't, and what's in the files is never lost:

1. Window rules: rc.xml's got another first, meanwhile: the rule changed
   here is still the one changed. The rule itself changed there: nothing's
   saved, the status names it and stays, the change stays unsaved. A key
   binding gone there, the same.
2. menu.xml changed meanwhile: asked. Cancel leaves both; Reload shows the
   file's and drops the menu's changes only; Save Anyway writes this one,
   the other in the history. Not changed: not asked, twice in a row.
3. A program's page (Lua): the same question for its file, by the page's
   last reading of it; one that reads it as it saves isn't asked about.
4. A page whose on_save fails, or never ends: said, its change unsaved, its
   file as it was, and the other settings saved.
5. rc.xml not readable: said, and still said later.
6. GTK's pointer size alone changed: only that written.
7. An entry with If in the menu: its label changed, the rest as it was.

Skips (exit 77) without a headless display.

Usage: wbconf_keeps_edits_test.py <waybox> <wbconf> <schema-dir> [wbconf-lua]
"""
import os
import sys
import wbtest  # noqa: F401 (its environment)
from wbconf_rig import Rig, SKIP, finish, read, said

RULES = """  <applications>
%s    <application class="foot"><desktop>2</desktop></application>
    <application class="firefox"><maximized>yes</maximized></application>
  </applications>
"""
KEEPASS = '    <application class="keepassxc"><private>yes</private></application>\n'
RC = """<?xml version="1.0" encoding="UTF-8"?>
<openbox_config xmlns="http://openbox.org/3.4/rc">
%s</openbox_config>
"""
IF = """<action name="If">
      <application><class>foot</class></application>
      <then><action name="Close"/></then>
    </action>"""
MENU = f"""<?xml version="1.0" encoding="UTF-8"?>
<openbox_menu xmlns="http://openbox.org/3.4/menu">
<menu id="root-menu" label="Menu">
  <item label="Shut foot">{IF}</item>
  <item label="Term"><action name="Execute"><command>foot</command></action></item>
</menu>
</openbox_menu>
"""
OUTSIDE = MENU.replace("</menu>", '  <item label="Outside"><action name="Exit"/></item>\n</menu>')

PAGE = """[Integration]
Name=%s
Category=Notifications
Comment=A page
Exec=true
Page=%s.lua
Files=~/%s.conf
"""
# Reads its file when it opens, as most do.
OPENS = '''local was = wb.read("~/opens.conf") or ""
page { text { "word", label = "Word", value = was:match("word=(%w*)") or "" } }
function on_save(v) wb.write("~/opens.conf", (was:gsub("word=%w*", "word=" .. v.word))) end
'''
# Reads it again to save: what else is in it by then stays.
REREADS = OPENS.replace("opens", "rereads").replace(
    "function on_save(v) ", 'function on_save(v) was = wb.read("~/rereads.conf")\n')
FAILS = OPENS.replace("opens", "fails").replace(" end\n", '\n  error("no such luck")\nend\n')
HANGS = OPENS.replace("opens", "hangs").replace(" end\n", "\n  while true do end\nend\n")
CONF = "# mine\nword=one\n"


def main():
    if len(sys.argv) not in (4, 5):
        print(__doc__)
        return 2
    rig = Rig(*sys.argv[1:4], "keepsedits")
    rc = rig.path("config", "waybox", "rc.xml")
    menu = rig.path("config", "waybox", "menu.xml")
    ini = rig.path("config", "gtk-3.0", "settings.ini")
    rig.write(rc, RC % (RULES % ""))
    rig.write(menu, MENU)
    if len(sys.argv) == 5:
        rig.env.update(WBCONF_LUA=sys.argv[4], WBCONF_TEST_TRUSTED_OWNER=str(os.getuid()))
        for name, script in (("opens", OPENS), ("rereads", REREADS), ("fails", FAILS),
                             ("hangs", HANGS)):
            at = rig.path("sys", "waybox", "integrations", name)
            rig.write(at + ".integration", PAGE % (name.title(), name, name))
            rig.write(at + ".lua", script)
    if not rig.start():
        rig.close()
        print("SKIP: headless backend did not bring up a display", file=sys.stderr)
        return SKIP

    def status(lines, at=-1):
        return (said(lines, "status-dump:") or [""])[at]

    def unsaved(lines, at=-1):
        """How many changes the last list of them has."""
        dumps = said(lines, "changes-dump:")
        return int(dumps[at].split("|")[0]) if dumps else -1

    def history_has(text):
        return any(text in (read(os.path.join(d, f)) or "")
                   for d, _, fs in os.walk(rig.history) for f in fs)

    try:
        # 1. Rules.
        lines = rig.run(["rule-remove:2", "save", "status", "changes"],
                        outside=lambda: rig.write(rc, RC % (RULES % KEEPASS)))
        now = read(rc)
        rig.check('class="firefox"' not in now and 'class="foot"' in now and KEEPASS in now,
                  f"another rule first: the wrong one removed: {now}")
        rig.check(unsaved(lines) == 0, f"the rule's change left: {lines}")
        # The order changed here, one more there: the new one where it was.
        rig.write(rc, RC % (RULES % ""))
        rig.run(["rule-later:1", "save"], outside=lambda: rig.write(rc, RC % (RULES % KEEPASS)))
        now = read(rc)
        rig.check(0 < now.find("keepassxc") < now.find("firefox") < now.find('"foot"'),
                  f"the order changed around another's rule: {now}")
        rig.write(rc, RC % (RULES % ""))
        changed = RC % (RULES % "").replace("<maximized>yes", "<maximized>no")
        lines = rig.run(["rule-set:2=title=x", "set:margins.top=7", "save", "status", "changes",
                         "status"], outside=lambda: rig.write(rc, changed))
        rig.check(read(rc) == changed, f"a rule changed there: rc.xml written: {read(rc)}")
        for at in (-2, -1):
            rig.check(status(lines, at).startswith('Not saved: the rule for "firefox" isn\'t in '
                                                   "rc.xml as it was read."),
                      f"a rule changed there: {status(lines, at)!r}")
        rig.check(unsaved(lines) == 2, f"a rule changed there: changes dropped: {lines}")

        # A key's binding, gone there and changed here: said the same way.
        keys = ('  <keyboard><keybind key="W-e"><action name="Execute"><command>foot</command>'
                "</action></keybind></keyboard>\n")
        rig.write(rc, RC % keys)
        lines = rig.run(["shortcut-option:W-e=command=alacritty", "save", "status", "changes"],
                        outside=lambda: rig.write(rc, RC % ""))
        rig.check(read(rc) == RC % "" and unsaved(lines) == 1 and
                  status(lines).startswith("Not saved: the binding on "),
                  f"a binding gone there: {lines}")
        rig.write(rc, RC % (RULES % ""))

        # 2. The menu.
        label = "menu-set:2=label=Terminal"
        lines = rig.run(["choice:changed-cancel", label, "save", "status", "changes", "status"],
                        outside=lambda: rig.write(menu, OUTSIDE))
        rig.check(read(menu) == OUTSIDE, f"cancel: menu.xml written: {read(menu)}")
        rig.check(unsaved(lines) == 1 and all(status(lines, at) ==
                  "Not saved: menu.xml changed since it was read." for at in (-2, -1)),
                  f"cancel: {lines}")
        rig.write(menu, MENU)
        lines = rig.run(["choice:changed-reload", label, "set:margins.top=8", "save", "status",
                         "changes", "menu", "save", "status"],
                        outside=lambda: rig.write(menu, OUTSIDE))
        rig.check(status(lines, -2) == "Reloaded menu.xml. Nothing was saved.",
                  f"reload: {status(lines, -2)!r}")
        rig.check(unsaved(lines) == 1, f"reload: the other change isn't left alone: {lines}")
        rig.check(any("|Outside|" in x for x in lines if x.startswith("menu|")),
                  f"reload: the menu isn't the file's: {lines}")
        rig.check(read(menu) == OUTSIDE and status(lines) == "Saved and applied." and
                  "<top>8</top>" in read(rc), f"reload, then saved: {status(lines)!r}")
        rig.write(menu, MENU)
        lines = rig.run(["choice:changed-anyway", label, "save", "status", "changes"],
                        outside=lambda: rig.write(menu, OUTSIDE))
        rig.check(read(menu) == MENU.replace('"Term"', '"Terminal"'),
                  f"save anyway: {read(menu)}")
        rig.check(unsaved(lines) == 0 and status(lines) == "Saved and applied.",
                  f"save anyway: {lines}")
        rig.check(history_has("Outside"), "save anyway: the other version isn't kept")
        # Not changed by anything else: never asked, its own save included.
        rig.write(menu, MENU)
        lines = rig.run(["choice:changed-cancel", label, "save", "menu-set:1=label=End", "save",
                         "status"])
        rig.check(status(lines) == "Saved and applied." and
                  read(menu) == MENU.replace('"Term"', '"Terminal"').replace("Shut foot", "End"),
                  f"asked with nothing changed: {status(lines)!r} {read(menu)}")

        # 7. If: said, not offered, kept (as above).
        rig.write(menu, MENU)
        lines = rig.run(["menu-action:1=Exit", "changes", "menu"])
        rig.check(unsaved(lines) == 0 and any(x.endswith("|If (edit in menu.xml)") for x in lines),
                  f"If in the menu: {lines}")

        # 5. rc.xml broken by hand meanwhile.
        good = read(rc)
        lines = rig.run(["set:margins.top=9", "save", "status", "changes", "status"],
                        outside=lambda: rig.write(rc, good + "<oops"))
        rig.check(status(lines) == status(lines, -2) and "rc.xml" in status(lines) and
                  unsaved(lines) == 1, f"a broken rc.xml: {lines}")
        rig.write(rc, good)

        # 6. GTK.
        look = ("[Settings]\ngtk-theme-name=MyTheme\ngtk-application-prefer-dark-theme=1\n"
                "gtk-font-name=Inter 11\n")
        rig.write(ini, look)
        lines = rig.run(["set:gtk.size=40", "save", "status"])
        rig.check(read(ini) == look + "gtk-cursor-theme-size=40\n",
                  f"only the pointer's size: {read(ini)}")
        keys = read(rig.path("config", "glib-2.0", "settings", "keyfile")) or ""
        rig.check("cursor-size=40" in keys and "theme" not in keys and "color-scheme" not in keys,
                  f"only the pointer's size, in GSettings: {keys}")

        if len(sys.argv) == 5:
            pages(rig, status, unsaved, history_has)
    finally:
        code = finish(rig, "wbconf keeps edits")
    return code


def pages(rig, status, unsaved, history_has):
    """3 and 4: the programs' pages."""
    conf = {n: rig.path(n + ".conf") for n in ("opens", "rereads", "fails", "hangs")}
    more = CONF + "outside=1\n"
    rig.run([f"luaset:{n}.approve=1" for n in conf])  # allowed once, remembered

    def fresh():
        for path in conf.values():
            rig.write(path, CONF)

    def edited(name):
        return f"luaset:{name}.word=two"

    for choice, want in (("cancel", more), ("reload", more),
                         ("anyway", CONF.replace("one", "two"))):
        fresh()
        lines = rig.run([f"choice:changed-{choice}", edited("opens"), "save", "status", "changes"],
                        outside=lambda: rig.write(conf["opens"], more))
        rig.check(read(conf["opens"]) == want, f"page, {choice}: {read(conf['opens'])!r}")
        rig.check(unsaved(lines) == (1 if choice == "cancel" else 0), f"page, {choice}: {lines}")
        rig.check(status(lines) == {
            "cancel": "Not saved: opens.conf changed since it was read.",
            "reload": "Reloaded opens.conf. Nothing was saved.",
            "anyway": "Saved and applied."}[choice], f"page, {choice}: {status(lines)!r}")
    rig.check(history_has("outside=1"), "page: the version written over isn't kept")
    # Nothing else's: not asked, a second save's neither.
    fresh()
    lines = rig.run(["choice:changed-cancel", edited("opens"), "save", "luaset:opens.word=three",
                     "save", "changes"])
    rig.check(read(conf["opens"]) == CONF.replace("one", "three") and unsaved(lines) == 0,
              f"page, asked with nothing changed: {lines}")
    # Read again by the page itself: both changes in it, nothing to ask.
    fresh()
    rig.run(["choice:changed-cancel", edited("rereads"), "save"],
            outside=lambda: rig.write(conf["rereads"], more))
    rig.check(read(conf["rereads"]) == more.replace("one", "two"),
              f"page reading as it saves: {read(conf['rereads'])!r}")
    # Failing: the others saved, its own change kept and said.
    for n, (name, why) in enumerate((("fails", "Fails: fails.lua:4: "),
                                     ("hangs", "Hangs: "))):
        fresh()
        lines = rig.run([edited(name), edited("opens"), f"set:gtk.size={50 + n}", "save", "status",
                         "changes", "status"])
        for at in (-2, -1):
            rig.check(status(lines, at).startswith(
                "Saved rc.xml and applied it, but not a program's own settings: " + why),
                f"page that {name}: {status(lines, at)!r}")
        rig.check(unsaved(lines) == 1 and read(conf[name]) == CONF, f"page that {name}: {lines}")
        rig.check(read(conf["opens"]) == CONF.replace("one", "two"),
                  f"page that {name}: another's settings not saved")
        keys = read(rig.path("config", "glib-2.0", "settings", "keyfile")) or ""
        rig.check(f"cursor-size={50 + n}" in keys, f"page that {name}: GTK's not saved: {keys}")


if __name__ == "__main__":
    sys.exit(main())
