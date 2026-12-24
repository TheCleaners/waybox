#!/usr/bin/env python3
"""Integration test: the compositor's config and command tools, through the
hub, on a headless Waybox (doc/agent-tools.md, "A compositor's own
tools", "The stop key"). Preset=full, so they run without questions
(the question's diff is agent_replace's); each call on a connection of
its own (no flow guard). Each Waybox's hub on a private session bus of
its own, for its Stop.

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
   while stopped, run_command refused;
5. agent tools turned off (and on again) with a command that ignores
   SIGTERM running: the reconfigure that turns them off answers at once
   (the compositor never waits for the commands), the group still there
   just after, and killed a moment later;
6. another Waybox reading $WB_RC_XML, a file not the user's, while the
   user's rc.xml exists: write_config refused, nothing written; the
   user's removed, written (and it's what Waybox reads from then on: 3
   desktops);
7. another started with --config-file: refused, even with no user rc.xml.

Usage: agent_command_tools_test.py <waybox> <hub> <shim> <source root>
"""
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import wbtest

SKIP = 77
META = {"io.modelcontextprotocol/protocolVersion": "2026-07-28",
        "io.modelcontextprotocol/clientCapabilities": {}}


def group_there(pgid):
    """Whether the group has a running process, or its leader isn't reaped
    yet. (Another member that ended stays a zombie where init reaps none, a
    container, and killpg(pgid, 0) finds it.)"""
    try:
        os.killpg(pgid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        return True
    if not os.path.exists("/proc/self/stat"):
        return True
    for pid in filter(str.isdigit, os.listdir("/proc")):
        try:
            with open(f"/proc/{pid}/stat") as f:
                state, _, pgrp = f.read().rpartition(")")[2].split()[:3]
        except (OSError, ValueError):
            continue
        if int(pgrp) == pgid and (state not in "ZX" or int(pid) == pgid):
            return True
    return False


def wait_for(pred, timeout=10.0):
    end = time.time() + timeout
    while time.time() < end:
        if pred():
            return True
        time.sleep(0.05)
    return pred()


def ok(r):
    return "result" in r and not r["result"].get("isError")


def said(r):
    res = r.get("result", {})
    return "".join(c.get("text", "") for c in res.get("content", [])) + r.get("error", {}).get("message", "")


def structured(r):
    return r.get("result", {}).get("structuredContent", {})


class Waybox:
    """A headless Waybox with agent tools on (Preset=full), in a folder of
    its own: its user rc.xml `rc` (None: none), `args`, `env_extra`."""

    def __init__(self, waybox, hub, shim, root, folder, rc=None, args=(), env_extra=None):
        self.shim, self.folder = shim, folder
        _, self.address = wbtest.private_bus(folder)
        self.run = os.path.join(folder, "run")
        os.makedirs(self.run, 0o700)
        self.config = os.path.join(folder, "config")
        self.settings = os.path.join(self.config, "agents", "tools", "settings.ini")
        os.makedirs(os.path.dirname(self.settings))
        self.enable(True)
        os.makedirs(os.path.join(folder, "etc", "agents", "tools"))
        with open(os.path.join(folder, "etc", "agents", "tools", "settings.ini"), "w") as f:
            f.write("[Agent Tools]\nPreset=full\n")
        self.rc = os.path.join(self.config, "waybox", "rc.xml")
        os.makedirs(os.path.dirname(self.rc))
        if rc is not None:
            with open(self.rc, "w") as f:
                f.write(rc)
        self.env = dict(os.environ, WLR_BACKENDS="headless", WLR_RENDERER="pixman", XDG_RUNTIME_DIR=self.run,
                        XDG_CONFIG_HOME=self.config, XDG_CONFIG_DIRS=os.path.join(folder, "etc"),
                        XDG_DATA_HOME=os.path.join(folder, "data"), XDG_DATA_DIRS=os.path.join(root, "data"),
                        XDG_STATE_HOME=os.path.join(folder, "state"), DBUS_SESSION_BUS_ADDRESS=self.address,
                        WB_RC_XML="", WB_MENU_XML="", WAYBOX_AGENT_HUB=hub)
        for k in ("WAYLAND_DISPLAY", "DISPLAY", "WAYBOX_SOCK", "WAYBOX_PID", "AGENT_TOOLS_SOCKET"):
            self.env.pop(k, None)
        self.env.update(env_extra or {})
        self.log_path = os.path.join(folder, "waybox.log")
        self.log = open(self.log_path, "w")
        self.proc = subprocess.Popen([waybox, "--debug", *args], env=self.env, stdout=self.log,
                                     stderr=subprocess.STDOUT)
        wbtest.reap_on_exit(self.proc)

    def enable(self, on):
        with open(self.settings, "w") as f:
            f.write(f"[Agent Tools]\nEnabled={'true' if on else 'false'}\n")

    def text(self):
        with open(self.log_path, errors="replace") as f:
            return f.read()

    def up(self):
        """The display and the hub's tools there; False if not (a SKIP)."""
        if not wait_for(lambda: any(n.startswith("wayland-") and not n.endswith(".lock")
                                    for n in os.listdir(self.run)), 5):
            return False
        self.display = next(n for n in os.listdir(self.run) if n.startswith("wayland-") and not n.endswith(".lock"))
        return True

    def tools(self, count=1):
        return wait_for(lambda: self.text().count("org.waybox.Waybox: 19 tools") >= count)

    def call(self, name, args):
        line = {"jsonrpc": "2.0", "id": 0, "method": "tools/call",
                "params": {"name": name, "arguments": args, "_meta": META}}
        r = subprocess.run([self.shim], env=self.env, timeout=20, capture_output=True, text=True,
                           input=json.dumps(line) + "\n")
        got = {m["id"]: m for m in map(json.loads, r.stdout.splitlines()) if "id" in m}
        return got.get(0, {})

    def ipc(self, request):
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as c:
            c.settimeout(10)
            c.connect(os.path.join(self.run, f"waybox-{self.display}.sock"))
            c.sendall((json.dumps(request) + "\n").encode())
            buf = b""
            while not buf.endswith(b"\n"):
                chunk = c.recv(65536)
                if not chunk:
                    break
                buf += chunk
        return json.loads(buf)

    def desktops(self):
        return len(structured(self.call("waybox__list_desktops", {})).get("desktops", []))

    def stop(self):
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                self.proc.kill()
        self.log.close()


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
    boxes = []
    with open(os.path.join(root, "data", "rc.xml")) as f:
        original = f.read()
    changed = original.replace("<number>4</number>", "<number>3</number>", 1)

    def start(name, **kw):
        os.makedirs(os.path.join(work, name))
        w = Waybox(waybox, hub, shim, root, os.path.join(work, name), **kw)
        boxes.append(w)
        return w

    try:
        w = start("main", rc=original)
        if not w.up():
            print("SKIP: headless backend did not bring up a display", file=sys.stderr)
            return SKIP
        if not w.tools():
            failures.append("the hub didn't take the compositor's 19 tools")
            return 1
        call, rc = w.call, w.rc
        # 1
        r = call("waybox__write_config", {"rc_xml": changed})
        with open(rc) as f:
            now = f.read()
        backup = open(rc + ".bak").read() if os.path.exists(rc + ".bak") else None
        if not ok(r) or now != changed or backup != original or structured(r).get("backup") != rc + ".bak":
            failures.append(f"write_config: {r}")
        if not wait_for(lambda: w.desktops() == 3):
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
        if not ok(r) or not wait_for(lambda: "2" in json.dumps(
                structured(call("waybox__list_desktops", {})).get("monitors", []))):
            failures.append(f"run_action GoToDesktop: {r}")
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
            w.address, Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT |
            Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION, None, None)
        if not wait_for(lambda: c.call_sync("org.freedesktop.DBus", "/org/freedesktop/DBus",
                                            "org.freedesktop.DBus", "NameHasOwner",
                                            GLib.Variant("(s)", ("org.waybox.AgentHub1",)),
                                            None, 0, 2000, None).unpack()[0]):
            failures.append("the hub isn't on the bus")
            return 1
        t0 = time.time()
        c.call_sync("org.waybox.AgentHub1", "/org/waybox/AgentHub1", "org.waybox.AgentHub1", "Stop",
                    None, None, 0, 5000, None)
        if not wait_for(lambda: "wb-agents stopped" in w.text(), 5):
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
        # 5 (off and on again: a new start, not stopped)
        w.enable(False)
        w.ipc({"request": "reconfigure"})
        w.enable(True)
        w.ipc({"request": "reconfigure"})
        if not w.tools(2):
            failures.append("agent tools on again: no hub")
        else:
            r = call("waybox__run_command", {"command": "trap '' TERM; sleep 30 & sleep 30"})
            stubborn = structured(r).get("pid")
            if not ok(r) or not isinstance(stubborn, int):
                failures.append(f"run_command after turning tools on again: {r}")
            else:
                groups.append(stubborn)
                # (and one that ends on SIGTERM: reaped at once, on SIGCHLD,
                # agent tools off or not)
                meek = structured(call("waybox__run_command", {"command": "sleep 30"})).get("pid")
                if isinstance(meek, int):
                    groups.append(meek)
                time.sleep(0.2)
                w.enable(False)
                t0 = time.time()
                answer = w.ipc({"request": "reconfigure"})
                took = time.time() - t0
                if not answer.get("ok") or took > 1.0:
                    failures.append(f"turning agent tools off took {took:.2f} s: {answer}")
                if not group_there(stubborn) or "wb-agents ending 2 commands (agent tools off)" not in w.text():
                    failures.append("turning agent tools off: the commands weren't sent SIGTERM only")
                if not isinstance(meek, int) or not wait_for(lambda: not group_there(meek), 1.5):
                    failures.append("turning agent tools off: a command that ended wasn't reaped at once")
                if not wait_for(lambda: not group_there(stubborn), 8):
                    failures.append("turning agent tools off: the command left running")
                elif time.time() - t0 < 2.5:
                    failures.append("turning agent tools off: SIGKILL before its moment")
        w.stop()
        # 6
        foreign = os.path.join(work, "foreign-rc.xml")
        with open(foreign, "w") as f:
            f.write(original)
        e = start("env", rc=original, env_extra={"WB_RC_XML": foreign})
        if not e.up() or not e.tools():
            failures.append("the $WB_RC_XML Waybox didn't come up")
        else:
            r = e.call("waybox__write_config", {"rc_xml": changed})
            if ok(r) or "$WB_RC_XML" not in said(r) or open(e.rc).read() != original or \
                    open(foreign).read() != original or os.path.exists(e.rc + ".bak"):
                failures.append(f"write_config with $WB_RC_XML another file: {r}")
            os.unlink(e.rc)
            r = e.call("waybox__write_config", {"rc_xml": changed})
            if not ok(r) or not os.path.exists(e.rc) or open(e.rc).read() != changed or \
                    open(foreign).read() != original:
                failures.append(f"write_config with no user rc.xml yet: {r}")
            elif not wait_for(lambda: e.desktops() == 3):
                failures.append("the user's new rc.xml isn't the one read")
        e.stop()
        # 7
        cf = start("cf", args=("--config-file", foreign))
        if not cf.up() or not cf.tools():
            failures.append("the --config-file Waybox didn't come up")
        else:
            r = cf.call("waybox__write_config", {"rc_xml": changed})
            if ok(r) or "--config-file" not in said(r) or os.path.exists(cf.rc) or \
                    open(foreign).read() != original:
                failures.append(f"write_config with --config-file: {r}")
            # (Waybox exiting: its agents' commands ended before it's gone)
            r = cf.call("waybox__run_command", {"command": "trap '' TERM; sleep 30 & sleep 30"})
            last = structured(r).get("pid")
            if isinstance(last, int):
                groups.append(last)
            cf.stop()
            if not isinstance(last, int) or not wait_for(lambda: not group_there(last), 2):
                failures.append(f"a command left running after Waybox exited: {r}")
        cf.stop()
    finally:
        for g in groups:
            try:
                os.killpg(g, 9)
            except OSError:
                pass
        for b in boxes:
            if not b.log.closed:
                b.stop()
    if failures:
        for f in failures:
            print("FAIL:", f, file=sys.stderr)
        for b in boxes:
            print(f"--- {b.folder}", file=sys.stderr)
            print(b.text()[-2000:], file=sys.stderr)
        shutil.rmtree(work, ignore_errors=True)
        return 1
    shutil.rmtree(work, ignore_errors=True)
    print("ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
