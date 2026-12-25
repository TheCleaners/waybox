#!/usr/bin/env python3
"""Integration test: whose settings wbconf's Assistants page shows.

The agent tools' settings.ini, key by key: the user's file, then the
system's (two folders here), the first that sets a key deciding it.

1. Turned on by the second system file only, the files before it setting
   other keys: shown on, with the window choices each file makes.
2. The user's says off: off. Changed on the page: written to the user's.
3. The system's says UserSettings=ignore: the system's values are shown,
   insensitive, with why; a change that comes anyway writes nothing. What
   isn't in settings.ini (Stop All, adding, revoking, the D-Bus
   interfaces) can be used.
4. A system file that can't be read, which may say so: the same.
5. The key set while the page is open: the next change writes nothing, and
   the page is shown managed.

Skips (exit 77) without dbus-daemon, the Python GObject bindings, or a
headless display.

Usage: wbconf_managed_test.py <waybox> <wbconf> <schema-dir>
"""
import json
import os
import shutil
import subprocess
import sys
import wbtest
from wbconf_rig import Rig, SKIP, finish, read, said

HERE = os.path.dirname(os.path.abspath(__file__))


def fields(line):
    return dict(p.split("=", 1) for p in line.split("|") if "=" in p)


def main():
    if len(sys.argv) != 4:
        print(__doc__)
        return 2
    try:
        import gi
        gi.require_version("Gio", "2.0")
        from gi.repository import Gio  # noqa: F401
    except (ImportError, ValueError):
        print("SKIP: no Python GObject bindings")
        return SKIP
    if shutil.which("dbus-daemon") is None:
        print("SKIP: dbus-daemon missing")
        return SKIP
    rig = Rig(*sys.argv[1:4], "managed")
    rig.write(rig.path("config", "waybox", "rc.xml"),
              '<openbox_config xmlns="http://openbox.org/3.4/rc"/>\n')
    if not rig.start():
        rig.close()
        print("SKIP: no headless display")
        return SKIP
    try:
        check(rig)
    except Exception as e:  # noqa: BLE001 (still cleaned up, and said)
        rig.fail(f"{type(e).__name__}: {e}")
    finish(rig, "wbconf_managed")
    return 1 if rig.failures else 0


def check(rig):
    _, address = wbtest.private_bus(rig.workdir)
    calls = rig.path("calls.jsonl")
    os.makedirs(rig.path("tokens"))
    hub = wbtest.reap_on_exit(subprocess.Popen(
        [sys.executable, os.path.join(HERE, "wbconf_hub_standin.py"), calls, rig.path("tokens")],
        env=dict(rig.env, DBUS_SESSION_BUS_ADDRESS=address), stdout=subprocess.PIPE, text=True))
    hub.stdout.readline()  # ready
    tail = ("agents", "tools", "settings.ini")
    user, first, second = (rig.path(d, *tail) for d in ("config", "sys1", "sys2"))

    def files(user_text=None, first_text=None, second_text=None):
        for path, text in ((user, user_text), (first, first_text), (second, second_text)):
            if os.path.lexists(path):
                os.unlink(path)
            if text is not None:
                rig.write(path, text)

    def page(*steps):
        """The page's dumps: as opened, and after the steps."""
        lines = rig.run(["assistants:dump"] + ["assistants:" + s for s in steps] +
                        ["assistants:x", "assistants:dump"], DBUS_SESSION_BUS_ADDRESS=address,
                        XDG_CONFIG_DIRS=rig.path("sys1") + ":" + rig.path("sys2"))
        dumps = [fields(d) for d in said(lines, "assistants-dump:")]
        if len(dumps) != 2:
            raise RuntimeError(f"{len(dumps)} dumps: {lines[-5:]}")
        for d in dumps:
            d["ui"] = {k.split(":", 1)[0]: k.split(":", 1)[1].split("/")[0]
                       for k in d["ui"].split(";")}
        return dumps

    # 1. Key by key, the system's.
    files("[Agent UI]\nask=off\n", "[Agent UI]\nask=org.waybox.AgentUI\nform=off\n",
          "[Agent Tools]\nEnabled=true\n[Agent UI]\nform=org.waybox.AgentUI\nprogress=off\n")
    d = page()[0]
    rig.check(d["tools"] == "on", f"on by the second system file: {d['tools']}")
    rig.check([d["ui"][k] for k in ("ask", "form", "progress", "output")] ==
              ["off", "off", "off", "auto"], f"key by key: {d['ui']}")
    rig.check(d["managed"] == "" and d["live"].startswith("tools,ui,"), f"not managed: {d}")

    # 2. The user's first, and written.
    files("[Agent Tools]\nEnabled=false\n", "[Agent Tools]\nEnabled=true\n")
    before, after = page("enable=on", "ui=ask,off")
    rig.check(before["tools"] == "off" and after["tools"] == "on" and after["ui"]["ask"] == "off",
              f"the user's: {before['tools']}, {after['tools']} {after['ui']}")
    rig.check("Enabled=true" in read(user) and "ask=off" in read(user), f"written: {read(user)}")

    # 3. The system's alone.
    mine = "[Agent Tools]\nEnabled=false\n[Agent UI]\nask=org.waybox.AgentUI\nform=off\n"
    files(mine, "[Agent Tools]\nUserSettings=ignore\n[Agent UI]\nask=off\n",
          "[Agent Tools]\nEnabled=true\n")
    before, after = page("bind=7,phone,trusted", "enable=off", "ui=ask,org.waybox.AgentUI",
                         "ui=form,off", "stop")
    for d in (before, after):
        rig.check(d["managed"] == first + " says UserSettings=ignore: On", f"why: {d['managed']}")
        rig.check(d["tools"] == "on" and d["ui"]["ask"] == "off" and d["ui"]["form"] == "auto",
                  f"managed, shown: {d['tools']} {d['ui']}")
    rig.check(before["live"] == "stop,add,dbus" and after["live"] == "stop,add,dbus,revoke",
              f"managed, live: {before['live']}; {after['live']}")
    rig.check(read(user) == mine, f"managed, written: {read(user)}")
    done = [json.loads(line) for line in read(calls).splitlines()]
    rig.check({"Stop": True} in done and any("Propose" in c for c in done), f"live: {done}")
    # (none there: none made)
    files(None, "[Agent Tools]\nUserSettings=ignore\n")
    page("enable=on", "ui=ask,off")
    rig.check(not os.path.exists(user), "managed: a user's file made")

    # 4. One that can't be read (a link to nothing: so for root too).
    files(mine, None, "[Agent Tools]\nEnabled=true\n")
    os.symlink("nowhere", first)
    before, after = page("enable=off")
    rig.check(first + " can't be read" in before["managed"] and after["tools"] == "on" and
              read(user) == mine, f"unreadable: {before['managed']} {after['tools']}")

    # 5. Set while the page is open.
    files(mine, "[Agent Tools]\nEnabled=true\n")
    rig.write(rig.path("ignore.ini"), "[Agent Tools]\nUserSettings=ignore\nEnabled=true\n")
    lines = rig.run(["status", "assistants:dump", "assistants:enable=on", "assistants:dump"],
                    outside=lambda: os.replace(rig.path("ignore.ini"), first),
                    DBUS_SESSION_BUS_ADDRESS=address, XDG_CONFIG_DIRS=rig.path("sys1"))
    was, now = (fields(d) for d in said(lines, "assistants-dump:"))
    rig.check(was["managed"] == "" and was["tools"] == "off", f"before: {was['managed']}")
    rig.check(now["managed"] != "" and now["tools"] == "on" and read(user) == mine,
              f"set meanwhile: {now['managed']} {now['tools']} {read(user)}")


if __name__ == "__main__":
    sys.exit(main())
