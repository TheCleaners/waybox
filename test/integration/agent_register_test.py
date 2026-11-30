#!/usr/bin/env python3
"""Integration test: registering providers (doc/agent-tools.md, "Identity"):
programs that run anyway, connecting to the hub's registration socket
($XDG_RUNTIME_DIR/agents/tools/hub), with a stand-in compositor
(agent_harness.py). Two manifests, Mode=registers: org.example.Reg, whose
Exec is python3 (an interpreter: it needs the token its approval makes),
and org.example.Bin, whose Exec is a copy of python3 under another name
(known by its program). Preset=trusted.

1. an Id no manifest has, or an activated provider's: refused;
2. Reg, pending, without a token: refused (an interpreter is no identity);
3. Bin, pending: run as a script (a renamed interpreter: the script says
   so), refused; by its program (nothing declares a script): accepted,
   connected, nothing offered;
4. Bin approved: one card, its tools' arguments on it (it's running);
   its tools offered and called;
5. Reg approved (not running: its manifest only): a token in a file only
   the user's; Reg with it: accepted, its tools shown for review, then
   offered and called; with a wrong one: refused;
   a second registration while it's there: refused;
6. RefuseProvider (Reg): its connection closed (the program ends), and
   it's refused when it registers again.

Usage: agent_register_test.py <hub> <compositor interface XML>
"""
import json
import os
import shutil
import stat
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
try:
    from agent_harness import Harness
    import gi
    gi.require_version("Gio", "2.0")
    from gi.repository import Gio, GLib  # noqa: E402
except (ImportError, ValueError):
    print("SKIP: python3-gi not found", file=sys.stderr)
    sys.exit(77)
import wbtest

NAME, PATH, IFACE = "org.waybox.AgentHub1", "/org/waybox/AgentHub1", "org.waybox.AgentHub1"
HERE = os.path.dirname(os.path.abspath(__file__))
SCRIPT = os.path.join(HERE, "register_provider.py")


def main():
    hub, xml = sys.argv[1:3]
    if shutil.which("dbus-daemon") is None:
        print("SKIP: no dbus-daemon", file=sys.stderr)
        return 77
    work = tempfile.mkdtemp(prefix="waybox-agentregister-", dir="/tmp")
    bus, address = wbtest.private_bus(work)
    sysdir = os.path.join(work, "etc", "agents", "tools")
    os.makedirs(sysdir)
    with open(os.path.join(sysdir, "settings.ini"), "w") as f:
        f.write("[Agent Tools]\nPreset=trusted\n")
    tools = os.path.join(work, "data", "agents", "tools")
    os.makedirs(tools)
    python = os.path.realpath(sys.executable)
    bindir = os.path.join(work, "bin")
    os.makedirs(bindir)
    regprov = os.path.join(bindir, "regprov")  # (a copy, not a link: its own program)
    shutil.copy2(python, regprov)
    for pid, exe in (("org.example.Reg", python), ("org.example.Bin", regprov)):
        with open(os.path.join(tools, pid + ".ini"), "w") as f:
            f.write(f"[Provider]\nVersion=1\nId={pid}\nName={pid}\nMode=registers\n"
                    f"Exec={exe} {SCRIPT}\n\n[Tool hello]\nSensitivity=read\nDescription=Says hello\n")
    with open(os.path.join(tools, "org.example.Act.ini"), "w") as f:
        f.write("[Provider]\nVersion=1\nId=org.example.Act\nName=Act\nMode=activated\n"
                f"Exec={python} {SCRIPT}\n\n[Tool hello]\nSensitivity=read\nDescription=Says hello\n")
    h = Harness(hub, work, xml, env_extra={"DBUS_SESSION_BUS_ADDRESS": address})
    sock = os.path.join(h.run_dir, "agents", "tools", "hub")
    tokens = os.path.join(work, "config", "agents", "tools", "tokens", "providers")
    failures = []
    procs = []
    conn = Gio.DBusConnection.new_for_address_sync(
        address, Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT |
        Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION, None, None)

    def wait(pred, timeout=8):
        end = time.time() + timeout
        while time.time() < end:
            if pred():
                return True
            time.sleep(0.05)
        return pred()

    def prop(name):
        r = conn.call_sync(NAME, PATH, "org.freedesktop.DBus.Properties", "Get",
                           GLib.Variant("(ss)", (IFACE, name)), None, Gio.DBusCallFlags.NONE, 3000, None)
        return r.unpack()[0]

    def call(method, args=None):
        try:
            conn.call_sync(NAME, PATH, IFACE, method, args, None, Gio.DBusCallFlags.NONE, 3000, None)
            return "ok"
        except GLib.Error as e:
            return e.message

    def approve(pid):
        h.confirm_answers = [True, True]  # (its manifest, then its tools as listed)
        call("Propose", GLib.Variant("(a{sv})", ({"kind": GLib.Variant("s", "provider"),
                                                  "id": GLib.Variant("s", pid)},)))

    def state(pid):
        try:
            return next((p for p in prop("Providers") if p.get("id") == pid), {})
        except GLib.Error:
            return {}

    n = [0]

    def register(pid, exe, token=None, inline=False, relative=False):
        """The provider started, registered; its answer (a dict) and process.
        inline: its code given on the command line, no script file (as a
        compiled program of its own looks: nothing declares a script)."""
        n[0] += 1
        out = os.path.join(work, f"answer-{n[0]}")
        lead = ["-c", f"import sys; sys.argv[0] = {SCRIPT!r}; exec(open({SCRIPT!r}).read())"] if inline \
            else [os.path.basename(SCRIPT)] if relative else [SCRIPT]
        p = subprocess.Popen([exe, *lead, sock, pid, token or "-", out], stdout=subprocess.DEVNULL,
                             stderr=subprocess.DEVNULL, cwd=HERE if relative else None)
        procs.append(p)
        wait(lambda: os.path.exists(out) and open(out).read().endswith("\n"), 8)
        try:
            return json.loads(open(out).read() or "{}"), p
        except (OSError, ValueError):
            return {}, p

    rid = iter(range(1, 100000))

    def offered(agent):
        r = next(rid)
        agent.send({"jsonrpc": "2.0", "id": r, "method": "tools/list",
                    "params": {"_meta": {"io.modelcontextprotocol/protocolVersion": "2026-07-28",
                                         "io.modelcontextprotocol/clientCapabilities": {}}}})
        return [t["name"] for t in (agent.answer(r) or {}).get("result", {}).get("tools", [])]

    def hello(agent, name, text):
        r = next(rid)
        agent.call(r, name, {"text": text})
        return json.dumps(agent.answer(r) or {})

    try:
        wait(lambda: "listening for providers" in h.hub_log(), 10)
        a = h.agent()
        # 1
        got, _ = register("org.example.Nothing", python)
        if got.get("ok") is not False or "no registering provider" not in got.get("error", ""):
            failures.append(f"an unknown Id: {got}")
        got, _ = register("org.example.Act", python)
        if got.get("ok") is not False or "no registering provider" not in got.get("error", ""):
            failures.append(f"an activated provider's Id: {got}")
        # 2
        got, _ = register("org.example.Reg", python)
        if got.get("ok") is not False or "token" not in got.get("error", ""):
            failures.append(f"an interpreter without a token: {got}")
        # 3
        # (a renamed interpreter running a script: the script says what it
        # is (#!), so it's no program of its own, whatever its name)
        got, _ = register("org.example.Bin", regprov)
        if got.get("ok") is not False or "token" not in got.get("error", ""):
            failures.append(f"a renamed interpreter running a script: {got}")
        got, _ = register("org.example.Bin", regprov, relative=True)  # (the script named from its folder)
        if got.get("ok") is not False or "token" not in got.get("error", ""):
            failures.append(f"a renamed interpreter running a script by a relative path: {got}")
        got, bin_proc = register("org.example.Bin", regprov, inline=True)
        if got != {"ok": True, "state": "pending"}:
            failures.append(f"Bin by its program, pending: {got}")
        if any(t.startswith("bin__") for t in offered(a)):
            failures.append("a pending registered provider's tools offered")
        # 4
        cards = len([c for c in h.confirms if c.get("kind") == "provider"])
        approve("org.example.Bin")
        wait(lambda: len([c for c in h.confirms if c.get("kind") == "provider"]) > cards)
        shown = [c for c in h.confirms if c.get("kind") == "provider"][cards:]
        if len(shown) != 1 or "  text (string)" not in shown[0].get("lines", []):
            failures.append(f"a running provider's card, its arguments on it: {shown}")
        if not wait(lambda: "bin__hello" in offered(a)):
            failures.append(f"Bin approved: not offered: {state('org.example.Bin')} {h.hub_log()[-600:]}")
        elif "hello: there" not in hello(a, "bin__hello", "there"):
            failures.append("Bin's tool not called")
        # 5
        approve("org.example.Reg")
        token = os.path.join(tokens, "org.example.Reg.token")
        if not wait(lambda: os.path.exists(token)):
            failures.append("Reg's approval made no token")
        else:
            mode = stat.S_IMODE(os.stat(token).st_mode)
            if mode != 0o600 or stat.S_IMODE(os.stat(tokens).st_mode) != 0o700:
                failures.append(f"Reg's token isn't only the user's: {oct(mode)}")
            if open(token).read().strip() in json.dumps(h.audit()) + h.hub_log():
                failures.append("the token itself reached the audit or the log")
        wrong = os.path.join(work, "wrong.token")
        with open(wrong, "w") as f:
            f.write("0" * 64 + "\n")
        got, _ = register("org.example.Reg", python, wrong)
        if got.get("ok") is not False:
            failures.append(f"a wrong token: {got}")
        got, reg_proc = register("org.example.Reg", python, token)
        if got != {"ok": True, "state": "approved"}:
            failures.append(f"Reg with its token: {got}")
        if not wait(lambda: any("  text (string)" in c.get("lines", []) and "Reg" in json.dumps(c)
                                for c in h.confirms if c.get("kind") == "provider")):
            failures.append("Reg's tools weren't shown for review once it registered")
        if not wait(lambda: "reg__hello" in offered(a)) or "hello: you" not in hello(a, "reg__hello", "you"):
            failures.append("Reg's tool not offered or called")
        got, _ = register("org.example.Reg", python, token)
        if got.get("ok") is not False or "already" not in got.get("error", ""):
            failures.append(f"a second registration: {got}")
        # 6: refused while its state can't be written (its folder made
        # read-only): refused at once, said not saved, its token file gone;
        # written once it can be, so a restart doesn't bring it back (a copy
        # of its token kept elsewhere doesn't either)
        kept = os.path.join(work, "kept.token")
        shutil.copy(token, kept)
        tools_state = os.path.join(h.state_dir, "agents", "tools")
        os.chmod(tools_state, 0o500)
        try:
            r = call("RefuseProvider", GLib.Variant("(s)", ("org.example.Reg",)))
            if "not saved" not in r:
                failures.append(f"RefuseProvider, its state unwritable: {r}")
            try:
                reg_proc.wait(timeout=8)
            except subprocess.TimeoutExpired:
                failures.append("a refused provider's connection wasn't closed")
            if "reg__hello" in offered(a):
                failures.append("a refused provider's tools still offered")
            if os.path.exists(token):
                failures.append("a refused provider's token file kept")
            got, _ = register("org.example.Reg", python, kept)
            if got.get("ok") is not False or "refused" not in got.get("error", ""):
                failures.append(f"registering once refused: {got}")
        finally:
            os.chmod(tools_state, 0o700)
        a.close()
        approvals = os.path.join(tools_state, "providers.ini")
        if not wait(lambda: "[Provider org.example.Reg]\nState=refused" in open(approvals).read(), 12):
            failures.append(f"the refusal never written: {open(approvals).read()}")
        published = h.hub_log().count("published as org.waybox.AgentHub1")
        h.restart()
        wait(lambda: h.hub_log().count("published as org.waybox.AgentHub1") > published, 10)
        got, _ = register("org.example.Reg", python, kept)
        if got.get("ok") is not False:
            failures.append(f"after a restart, registering once refused: {got}")
    finally:
        for p in procs:
            if p.poll() is None:
                p.kill()
        h.stop()
        bus.terminate()
    if failures:
        for f in failures:
            print("FAIL:", f, file=sys.stderr)
        print(h.hub_log()[-3000:], file=sys.stderr)
        return 1
    shutil.rmtree(work, ignore_errors=True)
    print("ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
