#!/usr/bin/env python3
"""Integration test: waybox-dbus-tools, tools generated from the D-Bus
interfaces the user turned on, with two stand-in players on a private bus
(fake_mpris_player.py) and the hub (a stand-in compositor,
agent_harness.py). Nothing about MPRIS is known to the program: only the
interface turned on in dbus.ini. Preset=full, so calls run unasked.

1. --write-manifest: a manifest whose tools are the interface's, as the
   running players describe it: list_ (read), get_ (content), each method
   destroy, PlayPause act as the user set it;
2. approved (to run, then its tools): list_ names both players; get_ on
   one reads its properties; a method with no service named while two
   provide it: refused, naming why; with one named: called;
3. an interface turned off: --write-manifest leaves it out (the manifest
   changed: approval withdrawn, as any).

Usage: agent_dbus_test.py <hub> <compositor interface XML> <waybox-dbus-tools>
"""
import json
import os
import shutil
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
ID = "org.waybox.DBus"


def main():
    hub, xml, tool = sys.argv[1:4]
    if shutil.which("dbus-daemon") is None:
        print("SKIP: no dbus-daemon", file=sys.stderr)
        return 77
    work = tempfile.mkdtemp(prefix="waybox-agentdbus-", dir="/tmp")
    bus, address = wbtest.private_bus(work)
    benv = dict(os.environ, DBUS_SESSION_BUS_ADDRESS=address, XDG_CONFIG_HOME=os.path.join(work, "config"),
                XDG_DATA_HOME=os.path.join(work, "data"), XDG_STATE_HOME=os.path.join(work, "state"))
    log = os.path.join(work, "player-calls")
    players = []
    for args in (("fakeplayer", "Fake Player", "Playing", "A Song", "1"),
                 ("otherplayer", "Other Player", "Paused", "Another Song", "0")):
        p = subprocess.Popen([sys.executable, os.path.join(HERE, "fake_mpris_player.py"), *args, log],
                             env=benv, stdout=subprocess.PIPE, text=True)
        p.stdout.readline()
        players.append(p)
    os.makedirs(os.path.join(work, "etc", "agents", "tools"))
    with open(os.path.join(work, "etc", "agents", "tools", "settings.ini"), "w") as f:
        f.write("[Agent Tools]\nPreset=full\n")
    conf = os.path.join(work, "config", "agents", "tools")
    os.makedirs(conf)
    with open(os.path.join(conf, "dbus.ini"), "w") as f:
        f.write("[Interface org.mpris.MediaPlayer2.Player]\nSensitivity.PlayPause=act\n")
    manifest = os.path.join(work, "data", "agents", "tools", "org.waybox.DBus.ini")
    failures = []

    def write_manifest():
        r = subprocess.run([tool, "--write-manifest"], env=benv, capture_output=True, text=True, timeout=30)
        return r.stdout + r.stderr

    # 1
    out = write_manifest()
    text = open(manifest).read() if os.path.exists(manifest) else ""
    for want in ("[Tool list_media_player2_player]\nSensitivity=read",
                 "[Tool get_media_player2_player]\nSensitivity=content",
                 "[Tool media_player2_player_play_pause]\nSensitivity=act",
                 "[Tool media_player2_player_next]\nSensitivity=destroy"):
        if want not in text:
            failures.append(f"the manifest lacks {want!r}: {out} {text[:600]}")
    h = Harness(hub, work, xml, env_extra={"DBUS_SESSION_BUS_ADDRESS": address})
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

    def state():
        try:
            r = conn.call_sync(NAME, PATH, "org.freedesktop.DBus.Properties", "Get",
                               GLib.Variant("(ss)", (IFACE, "Providers")), None, Gio.DBusCallFlags.NONE,
                               3000, None)
            return next((p for p in r.unpack()[0] if p.get("id") == ID), {})
        except GLib.Error:
            return {}

    rid = iter(range(1, 100000))

    def call(agent, name, args):
        r = next(rid)
        agent.call(r, name, args)
        return agent.answer(r) or {}

    def text_of(r):
        return " ".join(c.get("text", "") for c in r.get("result", {}).get("content", []))

    try:
        wait(lambda: "published as org.waybox.AgentHub1" in h.hub_log(), 10)
        # 2
        h.confirm_answers = [True, True]
        conn.call_sync(NAME, PATH, IFACE, "Propose",
                       GLib.Variant("(a{sv})", ({"kind": GLib.Variant("s", "provider"),
                                                 "id": GLib.Variant("s", ID)},)),
                       None, Gio.DBusCallFlags.NONE, 3000, None)
        if not wait(lambda: state().get("state") == "approved", 15):
            failures.append(f"not approved: {state()} {h.hub_log()[-800:]}")
        a = h.agent()
        if not a.offers("dbus__list_media_player2_player", 15):
            failures.append("the provider's tools weren't offered")
        r = call(a, "dbus__list_media_player2_player", {})
        programs = r.get("result", {}).get("structuredContent", {}).get("programs", [])
        if sorted(p.get("service") for p in programs) != ["org.mpris.MediaPlayer2.fakeplayer",
                                                          "org.mpris.MediaPlayer2.otherplayer"]:
            failures.append(f"list: {json.dumps(r)[:400]}")
        r = call(a, "dbus__get_media_player2_player", {"service": "org.mpris.MediaPlayer2.otherplayer"})
        if r.get("result", {}).get("structuredContent", {}).get("PlaybackStatus") != "Paused":
            failures.append(f"get: {json.dumps(r)[:400]}")
        r = call(a, "dbus__media_player2_player_play_pause", {})
        if not r.get("result", {}).get("isError") or "several programs" not in text_of(r):
            failures.append(f"a method, no service named, two providing it: {json.dumps(r)[:300]}")
        r = call(a, "dbus__media_player2_player_play_pause", {"service": "org.mpris.MediaPlayer2.fakeplayer"})
        called = open(log).read() if os.path.exists(log) else ""
        if r.get("result", {}).get("isError") or "fakeplayer PlayPause" not in called:
            failures.append(f"a method on one: {json.dumps(r)[:300]} {called!r}")
        # 2b: the players closed, the hub started again: still approved, its
        # tools still offered (made from the descriptions saved with the
        # manifest); list_ finds none now
        for p in players:
            p.kill()
            p.wait()
        players.clear()
        a.close()
        published = h.hub_log().count("published as org.waybox.AgentHub1")
        h.restart()
        wait(lambda: h.hub_log().count("published as org.waybox.AgentHub1") > published, 10)
        if not wait(lambda: state().get("state") == "approved" and state().get("connected"), 15):
            failures.append(f"after a restart with the players closed: {state()}")
        a = h.agent()
        if not a.offers("dbus__list_media_player2_player", 15):
            failures.append("after a restart, the provider's tools weren't offered")
        r = call(a, "dbus__list_media_player2_player", {})
        if r.get("result", {}).get("structuredContent", {}).get("programs") != []:
            failures.append(f"list with the players closed: {json.dumps(r)[:300]}")
        a.close()
        # 3
        with open(os.path.join(conf, "dbus.ini"), "w") as f:
            f.write("")
        out = write_manifest()
        if os.path.exists(manifest):
            failures.append(f"turned off: the manifest kept: {out}")
    finally:
        h.stop()
        for p in players:
            p.kill()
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
