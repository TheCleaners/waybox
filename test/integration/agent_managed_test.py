#!/usr/bin/env python3
"""Integration test: UserSettings=ignore in the system's settings
(doc/agent-tools.md, "Managed systems"), the hub's side, with a stand-in
compositor (agent_harness.py).

1. The key in the user's own file: means nothing, the file counts.
2. In a system file: the user's levels, tunables and what they confirmed
   before (a raise, and a lowering) don't count, across a restart and when their file changes; no
   confirmation is asked for; Propose "level" is refused, saying why;
   Unconfirmed is empty; confirmed.ini stays as it was; the hub's log says
   the file is ignored.
3. The key gone again: what was confirmed counts, not asked again.
4. Set while a raise's card is up: its "Allow" raises nothing.
5. A system file that can't be read: as with the key.
6. A FIFO as the user's file: the hub starts, without their settings.

Usage: agent_managed_test.py <hub> <compositor interface XML>
"""
import os
import shutil
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
try:
    from agent_harness import Harness, META
    import gi
    gi.require_version("Gio", "2.0")
    from gi.repository import Gio, GLib  # noqa: E402
except (ImportError, ValueError):
    print("SKIP: python3-gi not found", file=sys.stderr)
    sys.exit(77)
import wbtest

NAME, PATH = "org.waybox.AgentHub1", "/org/waybox/AgentHub1"
USER = "[Agent Tools]\nUserSettings=ignore\n[Levels]\ndestroy=allow\nread=off\n[Tunables]\nMaxAgents=100000\n"
IGNORED = "the user's settings.ini is ignored: "


def main():
    hub, xml = sys.argv[1:3]
    if shutil.which("dbus-daemon") is None:
        print("SKIP: no dbus-daemon", file=sys.stderr)
        return 77
    work = tempfile.mkdtemp(prefix="waybox-managed-", dir="/tmp")
    failures = []
    h = bus = None

    def check(ok, what):
        if not ok:
            failures.append(what)
        return ok

    def wait(pred, timeout=10):
        end = time.time() + timeout
        while time.time() < end:
            if pred():
                return True
            time.sleep(0.05)
        return pred()

    user = os.path.join(work, "config", "agents", "tools", "settings.ini")
    system = os.path.join(work, "etc", "agents", "tools", "settings.ini")
    confirmed = os.path.join(work, "state", "agents", "tools", "confirmed.ini")

    def write(path, text):
        # (as an editor saves: a new file, moved over the old one)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path + ".new", "w") as f:
            f.write(text)
        os.replace(path + ".new", path)

    def read(path):
        try:
            with open(path) as f:
                return f.read()
        except OSError:
            return ""

    rid = [0]

    def zap():
        """The tool that destroys: "off", "ask" or "allow"."""
        rid[0] += 1
        a = h.agent()
        a.send({"jsonrpc": "2.0", "id": rid[0], "method": "tools/list", "params": {"_meta": META}})
        r = a.answer(rid[0]) or {}
        a.close()
        t = {t["name"]: t for t in r.get("result", {}).get("tools", [])}.get("harness__zap")
        if t is None:
            return "off"
        return "ask" if t.get("_meta", {}).get("org.freedesktop.agent/asks") else "allow"

    def restart():
        ready = h.hub_log().count("org.test.Harness: 4 tools"), h.hub_log().count("published as")
        h.restart()
        check(wait(lambda: h.hub_log().count("org.test.Harness: 4 tools") > ready[0] and
                   h.hub_log().count("published as") > ready[1]), "the hub didn't start again")

    try:
        bus, address = wbtest.private_bus(work)
        write(user, USER)
        h = Harness(hub, work, xml, env_extra={"DBUS_SESSION_BUS_ADDRESS": address})
        h.confirm_answers = [True]
        conn = Gio.DBusConnection.new_for_address_sync(
            address, Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT |
            Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION, None, None)

        def propose():
            """A level's raise proposed: "" or the refusal."""
            try:
                conn.call_sync(NAME, PATH, NAME, "Propose",
                               GLib.Variant("(a{sv})", ({"kind": GLib.Variant("s", "level")},)),
                               None, Gio.DBusCallFlags.NONE, 5000, None)
                return ""
            except GLib.Error as e:
                return e.message

        def unconfirmed():
            return conn.call_sync(NAME, PATH, "org.freedesktop.DBus.Properties", "Get",
                                  GLib.Variant("(ss)", (NAME, "Unconfirmed")), None,
                                  Gio.DBusCallFlags.NONE, 5000, None).unpack()[0]

        # 1
        wait(lambda: "org.test.Harness: 4 tools" in h.hub_log() and "published as" in h.hub_log())
        check(wait(lambda: "destroy=allow" in read(confirmed)), "the user's file, saying ignore, didn't count")
        check(wait(lambda: zap() == "allow"), f"confirmed: zap {zap()}")
        check("MaxAgents=100000" in h.hub_log(), "the user's tunables weren't read")
        check(IGNORED not in h.hub_log(), "the user's own file had itself ignored")
        # 2
        kept = read(confirmed)
        write(system, "[Agent Tools]\nUserSettings=ignore\n")
        at = len(h.hub_log())
        n = len(h.confirms)
        lowered = len([l for l in h.audit() if l.get("what") == "lowered"])
        restart()
        said = h.hub_log()[at:]
        check(zap() == "off", f"ignored: zap {zap()}")
        check(IGNORED + system + " says UserSettings=ignore" in said, "the log doesn't say it's ignored")
        check("MaxAgents=100000" not in said, "the user's tunables were read")
        write(user, "[Agent Tools]\nPreset=full\n[Levels]\ndestroy=allow\nexec=allow\n")
        time.sleep(1.0)
        check(zap() == "off", f"ignored, their file changed: zap {zap()}")
        why = propose()
        check("AccessDenied" in why and "nothing to raise" in why and system in why, f"Propose: {why!r}")
        time.sleep(0.3)
        check(len(h.confirms) == n, f"asked about a file that's ignored: {h.confirms[n:]}")
        check(unconfirmed() == [], f"Unconfirmed: {unconfirmed()}")
        check(read(confirmed) == kept, f"what was confirmed didn't stay: {read(confirmed)!r}")
        check(len([l for l in h.audit() if l.get("what") == "lowered"]) == lowered, "recorded as lowered")
        # 3
        write(user, USER)
        time.sleep(0.6)
        os.remove(system)
        restart()
        check(zap() == "allow", f"counting again: zap {zap()}")
        check(len(h.confirms) == n, "what was confirmed was asked about again")
        # 4 (the card up, its answer after the key)
        h.confirm_answers = [None]
        write(user, USER.replace("destroy=allow", "destroy=allow\nexec=allow"))
        if check(wait(lambda: len(h.confirms) == n + 1), "the raise wasn't asked about"):
            time.sleep(0.2)
            write(system, "[Agent Tools]\nUserSettings=ignore\n")
            h.confirm_answer(h.confirms[-1]["id"], True)
            check(wait(lambda: any(l.get("why") == "managed" for l in h.audit()), 5),
                  "the card's answer wasn't refused")
            check(zap() == "off", f"set under the card: zap {zap()}")
            check(read(confirmed) == kept, f"set under the card, confirmed: {read(confirmed)!r}")
        # 5
        os.remove(system)
        restart()
        check(zap() == "allow", f"before the last: zap {zap()}")
        os.mkdir(system)
        restart()
        check(zap() == "off", f"a system file that can't be read: zap {zap()}")
        check(system + " can't be read" in h.hub_log(), "the log doesn't say it can't be read")
        check("can't be read" in propose(), f"Propose then: {propose()!r}")
        # 6 (opening one waits for a writer: the hub would never start)
        os.rmdir(system)
        os.remove(user)
        os.mkfifo(user)
        restart()
        check(zap() == "off", f"a FIFO as the user's file: zap {zap()}")
    except Exception as e:
        failures.append(f"{type(e).__name__}: {e}")
    finally:
        if h is not None:
            h.stop()
            if failures:
                print(h.hub_log()[-2500:], file=sys.stderr)
        if bus is not None:
            bus.terminate()
            bus.wait()
        shutil.rmtree(work, ignore_errors=True)
    for f in failures:
        print("FAIL:", f, file=sys.stderr)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
