#!/usr/bin/env python3
"""Integration test: waybox-media-tools, every media player's tools through
MPRIS, as an activated provider of the hub (a stand-in compositor,
agent_harness.py), with two stand-in players on a private session bus
(fake_mpris_player.py): "fakeplayer" playing, "otherplayer" paused and
unable to go next. Preset=full, so its calls run unasked. Approved (to run,
then its tools):

1. players: both, each with its status;
2. now_playing, none named: the one playing (title, artists, album, the
   position and length);
3. play_pause, none named: the playing one's PlayPause called;
4. next on otherplayer: refused as the player says it can't (a tool
   error), nothing called; a player that isn't there: a tool error.

Usage: agent_media_test.py <hub> <compositor interface XML> <waybox-media-tools>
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
SRC = os.path.dirname(os.path.dirname(HERE))


def main():
    hub, xml, media = sys.argv[1:4]
    if shutil.which("dbus-daemon") is None:
        print("SKIP: no dbus-daemon", file=sys.stderr)
        return 77
    work = tempfile.mkdtemp(prefix="waybox-agentmedia-", dir="/tmp")
    bus, address = wbtest.private_bus(work)
    benv = dict(os.environ, DBUS_SESSION_BUS_ADDRESS=address)
    log = os.path.join(work, "player-calls")
    players = []
    for args in (("fakeplayer", "Fake Player", "Playing", "A Song", "1"),
                 ("otherplayer", "Other Player", "Paused", "Another Song", "0")):
        p = subprocess.Popen([sys.executable, os.path.join(HERE, "fake_mpris_player.py"), *args, log],
                             env=benv, stdout=subprocess.PIPE, text=True)
        p.stdout.readline()
        players.append(p)
    sysdir = os.path.join(work, "etc", "agents", "tools")
    os.makedirs(sysdir)
    with open(os.path.join(sysdir, "settings.ini"), "w") as f:
        f.write("[Agent Tools]\nPreset=full\n")
    tools = os.path.join(work, "data", "agents", "tools")
    os.makedirs(tools)
    with open(os.path.join(SRC, "data", "agents", "tools", "org.waybox.Media.ini.in")) as f:
        manifest = f.read().replace("@LIBEXECDIR@/waybox-media-tools", media)
    with open(os.path.join(tools, "org.waybox.Media.ini"), "w") as f:
        f.write(manifest)
    h = Harness(hub, work, xml, env_extra={"DBUS_SESSION_BUS_ADDRESS": address})
    failures = []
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
            return next((p for p in r.unpack()[0] if p.get("id") == "org.waybox.Media"), {})
        except GLib.Error:
            return {}

    rid = iter(range(1, 100000))

    def call(agent, name, args):
        r = next(rid)
        agent.call(r, name, args)
        return agent.answer(r) or {}

    def text_of(r):
        return " ".join(c.get("text", "") for c in r.get("result", {}).get("content", []))

    def called():
        return open(log).read().split("\n") if os.path.exists(log) else []

    try:
        wait(lambda: "published as org.waybox.AgentHub1" in h.hub_log(), 10)
        h.confirm_answers = [True, True]  # (to run, then its tools)
        conn.call_sync(NAME, PATH, IFACE, "Propose",
                       GLib.Variant("(a{sv})", ({"kind": GLib.Variant("s", "provider"),
                                                 "id": GLib.Variant("s", "org.waybox.Media")},)),
                       None, Gio.DBusCallFlags.NONE, 3000, None)
        if not wait(lambda: state().get("state") == "approved" and state().get("connected")):
            failures.append(f"not approved and running: {state()} {h.hub_log()[-800:]}")
        a = h.agent()
        # 1
        r = call(a, "media__players", {})
        listed = r.get("result", {}).get("structuredContent", {}).get("players", [])
        if [(p.get("player"), p.get("status")) for p in listed] != \
                [("fakeplayer", "Playing"), ("otherplayer", "Paused")]:
            failures.append(f"players: {json.dumps(r)[:400]}")
        # 2
        r = call(a, "media__now_playing", {})
        t = text_of(r)
        if "A Song" not in t or "Artist A, Artist B" not in t or "1:01 / 4:05" not in t:
            failures.append(f"now_playing: {json.dumps(r)[:400]}")
        # 3
        r = call(a, "media__play_pause", {})
        if not wait(lambda: "fakeplayer PlayPause" in called()) or r.get("result", {}).get("isError"):
            failures.append(f"play_pause: {json.dumps(r)[:300]} {called()}")
        # 4
        r = call(a, "media__next", {"player": "otherplayer"})
        if not r.get("result", {}).get("isError") or "can't" not in text_of(r) or \
                "otherplayer Next" in called():
            failures.append(f"next on a player that can't: {json.dumps(r)[:300]}")
        r = call(a, "media__now_playing", {"player": "nosuchplayer"})
        if not r.get("result", {}).get("isError"):
            failures.append(f"a player that isn't there: {json.dumps(r)[:300]}")
        a.close()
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
