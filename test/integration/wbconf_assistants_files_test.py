#!/usr/bin/env python3
"""Integration test: the files wbconf's Assistants page changes, which are
the user's too (settings.ini, dbus.ini, an assistant's own JSON), and its
list of the assistants it set up.

1. One that's there but can't be read (not allowed, a FIFO, too large) or
   be written (its folder): left as it is, the reason in the status lines,
   the switch or choice back to what's in force.
2. A link stays a link: its file is changed, with its mode, and what else
   it says kept; the assistant's copy (.bak) is as private as the file.
3. A link to a file not there yet: made where it leads. One into a folder
   that isn't there: refused. The list not writable: said.
4. No file, nor its folder: made.

wbconf has a config folder of its own here: Waybox reads none of these.
Skips (exit 77) without dbus-daemon, the Python GObject bindings, or a
headless display.

Usage: wbconf_assistants_files_test.py <waybox> <wbconf> <schema-dir>
"""
import json
import os
import shutil
import subprocess
import sys
import wbtest
from wbconf_rig import Rig, SKIP, finish, mode, read, said

HERE = os.path.dirname(os.path.abspath(__file__))
IFACE = "org.example.One"
SETTINGS = "# mine\n[Agent Tools]\nEnabled=false\nMaxListedTools=9\n"
DBUS = "# mine\n[Interface org.example.Two]\nEnabled=true\nAsk=never\n"
CLIENT = '{\n  // mine\n  "mcpServers": {\n    "files": {"command": "fs-mcp"}\n  }\n}\n'
ADDED = "[Added]\nb-old=org.example.Gone\n"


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
    rig = Rig(*sys.argv[1:4], "asstfiles")
    for d in ("config", "mine"):
        rig.write(rig.path(d, "waybox", "rc.xml"),
                  '<openbox_config xmlns="http://openbox.org/3.4/rc"/>\n')
    if not rig.start():
        rig.close()
        print("SKIP: no headless display")
        return SKIP
    try:
        check(rig)
    except Exception as e:  # noqa: BLE001 (still cleaned up, and said)
        rig.fail(f"{type(e).__name__}: {e}")
    finish(rig, "wbconf_assistants_files")
    return 1 if rig.failures else 0


def check(rig):
    _, address = wbtest.private_bus(rig.workdir)
    os.makedirs(rig.path("tokens"))
    hub = wbtest.reap_on_exit(subprocess.Popen(
        [sys.executable, os.path.join(HERE, "wbconf_hub_standin.py"), rig.path("calls.jsonl"),
         rig.path("tokens")], env=dict(rig.env, DBUS_SESSION_BUS_ADDRESS=address),
        stdout=subprocess.PIPE, text=True))
    hub.stdout.readline()  # ready
    rig.write(rig.path("bin", "jsonagent"), "#!/bin/sh\n", 0o755)
    found = {"interfaces": [{"name": IFACE, "services": ["org.example.Prog"], "methods": 1,
                             "properties": 0}]}
    rig.write(rig.path("bin", "dbus-tools"),
              f"#!/bin/sh\n[ \"$1\" != --list-interfaces ] || echo '{json.dumps(found)}'\n", 0o755)
    rig.write(rig.path("sys", "agents", "clients", "org.example.JsonAgent.ini"),
              "[Agent]\nVersion=1\nName=Json Agent\nBinary=jsonagent\n"
              "McpConfig=~/.jsonagent/mcp.json\nMcpKey=mcpServers\n")
    tools = rig.path("mine", "agents", "tools")
    settings, dbus = os.path.join(tools, "settings.ini"), os.path.join(tools, "dbus.ini")
    client = rig.path(".jsonagent", "mcp.json")
    added = rig.path("state", "wbconf", "assistants.ini")
    mine = {settings: SETTINGS, dbus: DBUS, client: CLIENT, added: ADDED}
    dots = rig.path("dotfiles")

    def clear():
        for path in list(mine) + [client + ".bak"]:
            if os.path.isdir(path) and not os.path.islink(path):
                os.rmdir(path)
            elif os.path.lexists(path):
                os.unlink(path)
        shutil.rmtree(dots, ignore_errors=True)

    def page(name, *more):
        """The page's dumps after: the switch, a window choice, an interface,
        an assistant added as `name`, and `more`."""
        steps = ["dbus_scan", "x", "x", "enable=on", "status", "dump", "ui=ask,off", "dump",
                 "dbus_on=" + IFACE, "x", "status", "dump", f"add=org.example.JsonAgent,{name},safe", "x", "x",
                 "dump", *more]
        lines = rig.run([s if s == "status" else "assistants:" + s for s in steps], DBUS_SESSION_BUS_ADDRESS=address,
                        XDG_CONFIG_HOME=rig.path("mine"), WAYBOX_DBUS_TOOLS=rig.path("bin", "dbus-tools"),
                        PATH=rig.path("bin") + ":" + os.environ.get("PATH", "/usr/bin:/bin"))
        dumps = [fields(d) for d in said(lines, "assistants-dump:")]
        if len(dumps) != steps.count("dump"):
            raise RuntimeError(f"{len(dumps)} dumps: {lines[-5:]}")
        dumps[0]["window"], dumps[2]["window"] = said(lines, "status-dump:")
        for d in dumps:
            d["ask"] = d["ui"].split("ask:", 1)[1].split("/")[0]
            d["one"] = dict(i.rsplit(":", 1) for i in d["dbus"].split(";") if i).get(IFACE)
        return dumps

    # 1. Not read, or not written: nothing changed.
    def closed(path):
        os.chmod(path, 0)

    def fifo(path):
        os.unlink(path)
        os.mkfifo(path)

    def large(path):
        with open(path, "a") as f:
            f.write(("//" if path == client else "#") + "x" * (5 << 20) + "\n")

    def folder(path):
        os.chmod(os.path.dirname(path), 0o555)

    cases = [("fifo", fifo, "it isn't a regular file"), ("large", large, "it's larger than")]
    if os.geteuid() != 0:  # (who may read and write anything)
        cases += [("closed", closed, "it can't be read: Permission denied"),
                  ("folder", folder, "Permission denied")]
    for name, spoil, why in cases:
        clear()
        for path in (settings, dbus, client):
            rig.write(path, mine[path])
        for path in (settings, dbus, client):
            spoil(path)
        before = {p: os.lstat(p) for p in (settings, dbus, client)}
        on, ask, one, add = page(name)
        for path in (settings, dbus, client):
            now = os.lstat(path)
            rig.check((now.st_ino, now.st_size, now.st_mode, now.st_mtime_ns) ==
                      (before[path].st_ino, before[path].st_size, before[path].st_mode,
                       before[path].st_mtime_ns), f"{name}: {os.path.basename(path)} replaced or changed")
            os.chmod(os.path.dirname(path), 0o755)
        for what, d, path in (("switch", on, settings), ("choice", ask, settings), ("interface", one, dbus),
                              ("assistant", add, client)):
            rig.check(path in d["status"] and why in d["status"], f"{name}, {what}: {d['status']}")
            rig.check(what == "assistant" or d["status"].startswith("Not saved: "),
                      f"{name}, {what}: {d['status']}")
        rig.check(on["status"] in on["window"], f"{name}, in the window: {on['window']}")
        rig.check((on["tools"], ask["ask"], one["one"]) == ("off", "auto", "off"),
                  f"{name}, put back: {on['tools']} {ask['ask']} {one['one']}")
        rig.check(not os.path.exists(added), f"{name}: noted as set up: {read(added)}")

    # 2. Links.
    clear()
    real = {p: os.path.join(dots, os.path.basename(p)) for p in mine}
    for path, text in mine.items():
        rig.write(real[path], text, 0o600)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        os.symlink(real[path], path)
    on, ask, one, add, revoked = page("linked", "revoke=linked", "x", "dump")
    for path in mine:
        rig.check(os.path.islink(path) and mode(real[path]) == 0o600,
                  f"link: {os.path.basename(path)}: {os.path.islink(path)} {mode(real[path]):o}")
    rig.check((on["tools"], ask["ask"], one["one"]) == ("on", "off", "on"),
              f"link, shown: {on['tools']} {ask['ask']} {one['one']}")
    text = read(real[settings])
    rig.check(text.startswith(SETTINGS.replace("false", "true")) and "ask=off" in text,
              f"link, settings.ini: {text}")
    text = read(real[dbus])
    rig.check(text.startswith(DBUS) and IFACE in text, f"link, dbus.ini: {text}")
    rig.check("is set up as" in add["status"], f"link, added: {add['status']}")
    bak = real[client] + ".bak"
    rig.check(read(bak) == CLIENT and mode(bak) == 0o600, f"link, the copy: {read(bak)}")
    text = read(real[client])
    rig.check("linked.token" not in text and "fs-mcp" in text and "// mine" in text,
              f"link, revoked: {text}")
    rig.check(read(real[added]) == ADDED, f"link, the list: {read(real[added])}")

    # 3. Links to what isn't there, and the list not writable.
    clear()
    os.makedirs(dots)
    os.symlink(real[dbus], dbus)
    os.symlink(rig.path("gone", "settings.ini"), settings)
    rig.write(client, CLIENT)
    os.mkdir(added)
    on, ask, one, add = page("noted")
    rig.check("whose folder isn't there" in on["status"] and on["tools"] == "off" and
              os.path.islink(settings) and not os.path.exists(rig.path("gone")),
              f"a lost link: {on['status']}")
    rig.check(on["status"] in on["window"] and "Not saved" not in one["window"],
              f"said until the next: {on['window']}; {one['window']}")
    rig.check(os.path.islink(dbus) and IFACE in (read(real[dbus]) or ""), f"a link to make: {one['status']}")
    rig.check("noted.token" in read(client) and "is set up as" in add["status"] and
              added + ": it isn't a regular file" in add["status"], f"not noted: {add['status']}")

    # 4. None, nor their folders.
    clear()
    os.rmdir(tools)
    os.rmdir(os.path.dirname(client))
    on, ask, one, add = page("fresh")
    rig.check("Enabled=true" in (read(settings) or "") and "ask=off" in read(settings) and
              IFACE in (read(dbus) or "") and "fresh.token" in (read(client) or "") and
              "org.example.JsonAgent" in (read(added) or ""),
              f"made: {[read(p) for p in mine]} {add['status']}")


if __name__ == "__main__":
    sys.exit(main())
