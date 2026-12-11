#!/usr/bin/env python3
"""Integration test: the compositor's config and command tools, through the
hub, on a headless Waybox (doc/agent-tools.md, "A compositor's own
tools", "The stop key"). Preset=full, so they run without questions
(the question's diff is agent_replace's); each call on a connection of
its own (no flow guard). The hub on a private session bus, for its Stop.

1. write_config: the user's rc.xml replaced (4 desktops → 3), the old one
   kept as rc.xml.bak, Waybox reconfigured (list_desktops: 3); a file
   that wouldn't load: refused, nothing written; through a symlink: the
   file it names written, the link kept;
2. run_command: run in a process group of its own (its pid the group's
   id), returning the pid; an empty command refused;
3. run_action: GoToDesktop to 2 (the view on desktop 2); an unknown
   action, an option it doesn't take, a non-string option, no such
   window: refused; Execute: run as run_command (its own group);
4. the stop key (the hub's Stop, as a surface's button does): every
   command's group ended, what ignores SIGTERM killed after a moment;
   while stopped, run_command refused.

Usage: agent_command_tools_test.py <waybox> <hub> <shim> <source root>
"""
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
import wbtest

SKIP = 77
META = {"io.modelcontextprotocol/protocolVersion": "2026-07-28",
        "io.modelcontextprotocol/clientCapabilities": {}}


def group_there(pgid):
    try:
        os.killpg(pgid, 0)
        return True
    except ProcessLookupError:
        return False
    except PermissionError:
        return True


def main():
    waybox, hub, shim, root = sys.argv[1:5]
    try:
        import gi
        gi.require_version("Gio", "2.0")
        from gi.repository import Gio, GLib
    except (ImportError, ValueError):
        print("SKIP: no Python GObject bindings", file=sys.stderr)
        return SKIP
    if not shutil.which("dbus-daemon"):
        print("SKIP: no dbus-daemon", file=sys.stderr)
        return SKIP
    failures = []
    work = tempfile.mkdtemp(prefix="waybox-agentcmd-", dir="/tmp")
    groups = []
    proc = log = None

    def text():
        with open(os.path.join(work, "waybox.log"), errors="replace") as f:
            return f.read()

    def wait_for(pred, timeout=10.0):
        end = time.time() + timeout
        while time.time() < end:
            if pred():
                return True
            time.sleep(0.05)
        return pred()

    try:
        bus, address = wbtest.private_bus(work)
        run = os.path.join(work, "run")
        os.makedirs(run, 0o700)
        config = os.path.join(work, "config")
        os.makedirs(os.path.join(config, "agents", "tools"))
        with open(os.path.join(config, "agents", "tools", "settings.ini"), "w") as f:
            f.write("[Agent Tools]\nEnabled=true\n")
        os.makedirs(os.path.join(work, "etc", "agents", "tools"))
        with open(os.path.join(work, "etc", "agents", "tools", "settings.ini"), "w") as f:
            f.write("[Agent Tools]\nPreset=full\n")
        rc_dir = os.path.join(config, "waybox")
        os.makedirs(rc_dir)
        rc = os.path.join(rc_dir, "rc.xml")
        with open(os.path.join(root, "data", "rc.xml")) as f:
            original = f.read()
        with open(rc, "w") as f:
            f.write(original)
        env = dict(os.environ, WLR_BACKENDS="headless", WLR_RENDERER="pixman", XDG_RUNTIME_DIR=run,
                   XDG_CONFIG_HOME=config, XDG_CONFIG_DIRS=os.path.join(work, "etc"),
                   XDG_DATA_HOME=os.path.join(work, "data"), XDG_DATA_DIRS=os.path.join(root, "data"),
                   XDG_STATE_HOME=os.path.join(work, "state"), DBUS_SESSION_BUS_ADDRESS=address,
                   WB_RC_XML="", WB_MENU_XML="", WAYBOX_AGENT_HUB=hub)
        for k in ("WAYLAND_DISPLAY", "DISPLAY", "WAYBOX_SOCK", "WAYBOX_PID", "AGENT_TOOLS_SOCKET"):
            env.pop(k, None)
        log = open(os.path.join(work, "waybox.log"), "w")
        proc = subprocess.Popen([waybox, "--debug"], env=env, stdout=log, stderr=subprocess.STDOUT)
        wbtest.reap_on_exit(proc)

        def call(name, args):
            line = {"jsonrpc": "2.0", "id": 0, "method": "tools/call",
                    "params": {"name": name, "arguments": args, "_meta": META}}
            r = subprocess.run([shim], env=env, timeout=20, capture_output=True, text=True,
                               input=json.dumps(line) + "\n")
            got = {m["id"]: m for m in map(json.loads, r.stdout.splitlines()) if "id" in m}
            return got.get(0, {})

        def ok(r):
            return "result" in r and not r["result"].get("isError")

        def said(r):
            res = r.get("result", {})
            return "".join(c.get("text", "") for c in res.get("content", [])) + r.get("error", {}).get(
                "message", "")

        def structured(r):
            return r.get("result", {}).get("structuredContent", {})

        if not wait_for(lambda: any(n.startswith("wayland-") for n in os.listdir(run)), 5):
            print("SKIP: headless backend did not bring up a display", file=sys.stderr)
            return SKIP
        if not wait_for(lambda: "org.waybox.Waybox: 19 tools" in text()):
            failures.append("the hub didn't take the compositor's 19 tools")
            return 1
        # 1
        changed = original.replace("<number>4</number>", "<number>3</number>", 1)
        r = call("waybox__write_config", {"rc_xml": changed})
        with open(rc) as f:
            now = f.read()
        backup = open(rc + ".bak").read() if os.path.exists(rc + ".bak") else None
        if not ok(r) or now != changed or backup != original or structured(r).get("backup") != rc + ".bak":
            failures.append(f"write_config: {r}")
        if not wait_for(lambda: len(structured(call("waybox__list_desktops", {})).get("desktops", [])) == 3):
            failures.append("write_config didn't reconfigure (3 desktops)")
        r = call("waybox__write_config", {"rc_xml": "<openbox_config>\n<broken"})
        with open(rc) as f:
            if ok(r) or "wouldn't load" not in said(r) or f.read() != changed:
                failures.append(f"a broken rc.xml written: {r}")
        real = os.path.join(work, "dotfiles-rc.xml")
        os.rename(rc, real)
        os.symlink(real, rc)
        r = call("waybox__write_config", {"rc_xml": original})
        if not ok(r) or not os.path.islink(rc) or open(real).read() != original or \
                open(rc + ".bak").read() != changed:
            failures.append(f"write_config through a link: {r}")
        # 2
        r = call("waybox__run_command", {"command": "sleep 30 & sleep 30"})
        pid = structured(r).get("pid")
        if not ok(r) or not isinstance(pid, int) or not group_there(pid):
            failures.append(f"run_command: {r}")
        else:
            groups.append(pid)
            if os.getpgid(pid) != pid:
                failures.append("run_command's process isn't its group's leader")
        r = call("waybox__run_command", {"command": "trap '' TERM; sleep 30 & sleep 30"})
        if ok(r):
            groups.append(structured(r)["pid"])
        else:
            failures.append(f"run_command ignoring SIGTERM: {r}")
        if ok(call("waybox__run_command", {"command": "  "})):
            failures.append("an empty command run")
        # 3
        r = call("waybox__run_action", {"action": "GoToDesktop", "options": {"to": "2"}})
        mons = structured(call("waybox__list_desktops", {})).get("monitors", [])
        if not ok(r) or not wait_for(lambda: "2" in json.dumps(
                structured(call("waybox__list_desktops", {})).get("monitors", []))):
            failures.append(f"run_action GoToDesktop: {r} {mons}")
        for bad, why in (({"action": "Teleport"}, "no such action"),
                         ({"action": "GoToDesktop", "options": {"colour": "red"}}, "doesn't take"),
                         ({"action": "GoToDesktop", "options": {"to": 2}}, "a string"),
                         ({"action": "Iconify", "window": "nope"}, "no such window")):
            r = call("waybox__run_action", bad)
            if ok(r) or why not in said(r):
                failures.append(f"run_action {bad}: {r}")
        r = call("waybox__run_action", {"action": "Execute", "options": {"command": "sleep 30"}})
        epid = structured(r).get("pid")
        if not ok(r) or not isinstance(epid, int) or os.getpgid(epid) != epid:
            failures.append(f"run_action Execute: {r}")
        else:
            groups.append(epid)
        # 4
        c = Gio.DBusConnection.new_for_address_sync(
            address, Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT | Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION,
            None, None)
        if not wait_for(lambda: c.call_sync("org.freedesktop.DBus", "/org/freedesktop/DBus",
                                            "org.freedesktop.DBus", "NameHasOwner",
                                            GLib.Variant("(s)", ("org.waybox.AgentHub1",)),
                                            None, 0, 2000, None).unpack()[0]):
            failures.append("the hub isn't on the bus")
            return 1
        t0 = time.time()
        c.call_sync("org.waybox.AgentHub1", "/org/waybox/AgentHub1", "org.waybox.AgentHub1", "Stop",
                    None, None, 0, 5000, None)
        if not wait_for(lambda: "wb-agents stopped" in text(), 5):
            failures.append("not stopped")
        if not wait_for(lambda: not any(group_there(g) for g in groups), 8):
            failures.append(f"commands left running after the stop key: "
                            f"{[g for g in groups if group_there(g)]}")
        elif len(groups) == 3 and time.time() - t0 < 2.5:
            failures.append("what ignores SIGTERM ended before the moment SIGKILL waits")
        if len(groups) != 3:
            failures.append(f"groups started: {groups}")
        r = call("waybox__run_command", {"command": "true"})
        if ok(r) or "Stopped by the user" not in said(r):
            failures.append(f"run_command while stopped: {r}")
    finally:
        for g in groups:
            try:
                os.killpg(g, 9)
            except OSError:
                pass
        if proc is not None and proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill()
        if log is not None:
            log.close()
    if failures:
        for f in failures:
            print("FAIL:", f, file=sys.stderr)
        print(text()[-3000:], file=sys.stderr)
        shutil.rmtree(work, ignore_errors=True)
        return 1
    shutil.rmtree(work, ignore_errors=True)
    print("ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
