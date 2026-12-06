#!/usr/bin/env python3
"""A stand-in agent hub for consent questions: Waybox starts it as
WAYBOX_AGENT_HUB on the compositor interface's socket, and a test drives
it through files:

- STANDIN_CMD: JSON lines it acts on, read as they're appended:
    {"ask": {QUESTION}}   Ask; its id written as "asked N"
    {"close": N}          CloseQuestion
    {"offers": [[ID, LABEL], ...]}  SetOffers (the asks); AskAbout written as
                          "askabout WINDOW ASK APP_ID"
    {"confirm": {CHANGE}} Confirm; "asked N", or "refused" (an error)
- STANDIN_OUT: what happened, one line each:
    ready
    asked N
    answered N ANSWER {DETAILS}
    confirmed N yes|no {DETAILS}
    stopped / resumed     (the signals)
    changed NAME=VALUE
"""
import json
import os

import gi
gi.require_version("Gio", "2.0")
from gi.repository import Gio, GLib  # noqa: E402

PATH = "/org/freedesktop/AgentCompositor1"
IFACE = "org.freedesktop.AgentCompositor1"
out = open(os.environ["STANDIN_OUT"], "a", buffering=1)


def say(line):
    out.write(line + "\n")


def variant(v):
    if isinstance(v, bool):
        return GLib.Variant("b", v)
    if isinstance(v, int):
        return GLib.Variant("u", v)
    if isinstance(v, dict):
        return GLib.Variant("a{sv}", {k: variant(x) for k, x in v.items()})
    if isinstance(v, list) and v and isinstance(v[0], dict):
        return GLib.Variant("aa{sv}", [{k: variant(x) for k, x in d.items()} for d in v])
    if isinstance(v, list):
        return GLib.Variant("as", v)
    return GLib.Variant("s", str(v))


def main():
    sock = Gio.Socket.new_from_fd(int(os.environ["AGENT_COMPOSITOR_FD"]))
    conn = Gio.DBusConnection.new_sync(sock.connection_factory_create_connection(), None,
                                       Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT, None, None)
    loop = GLib.MainLoop()
    conn.connect("closed", lambda *a: loop.quit())
    conn.signal_subscribe(None, IFACE, "AskAbout", PATH, None, Gio.DBusSignalFlags.NONE,
                          lambda _c, _s, _p, _i, _sig, params, *_data: say(
                              "askabout {} {} {}".format(*params.unpack()[:2],
                                                         params.unpack()[2].get("app_id", "-"))))

    def changed(_c, _s, _p, _i, _sig, params):
        _iface, props, _inval = params.unpack()
        for k, v in sorted(props.items()):
            say(f"changed {k}={v}")

    def answered(_c, _s, _p, _i, _sig, params):
        qid, answer, details = params.unpack()
        say(f"answered {qid} {answer} {json.dumps(details, sort_keys=True)}")

    conn.signal_subscribe(None, "org.freedesktop.DBus.Properties", "PropertiesChanged",
                          PATH, None, Gio.DBusSignalFlags.NONE, changed)
    def confirmed(_c, _s, _p, _i, _sig, params):
        qid, yes, details = params.unpack()
        say(f"confirmed {qid} {'yes' if yes else 'no'} {json.dumps(details, sort_keys=True)}")

    conn.signal_subscribe(None, IFACE, "Answered", PATH, None, Gio.DBusSignalFlags.NONE, answered)
    conn.signal_subscribe(None, IFACE, "Confirmed", PATH, None, Gio.DBusSignalFlags.NONE, confirmed)
    for sig in ("Stopped", "Resumed"):
        conn.signal_subscribe(None, IFACE, sig, PATH, None, Gio.DBusSignalFlags.NONE,
                              lambda *a, sig=sig: say(sig.lower()))
    conn.call_sync(None, PATH, IFACE, "Hello",
                   GLib.Variant("(ua{sv})", (1, {"version": GLib.Variant("s", "stand-in")})),
                   GLib.VariantType("(ua{sv})"), Gio.DBusCallFlags.NONE, 5000, None)
    say("ready")
    cmd_path = os.environ["STANDIN_CMD"]
    done = [0]

    def poll():
        try:
            with open(cmd_path) as f:
                lines = f.read().splitlines()
        except OSError:
            return True
        for line in lines[done[0]:]:
            done[0] += 1
            c = json.loads(line)
            if "ask" in c:
                q = {k: variant(v) for k, v in c["ask"].items()}
                r = conn.call_sync(None, PATH, IFACE, "Ask", GLib.Variant("(a{sv})", (q,)),
                                   GLib.VariantType("(u)"), Gio.DBusCallFlags.NONE, 5000, None)
                say(f"asked {r.unpack()[0]}")
            elif "confirm" in c:
                ch = {k: variant(v) for k, v in c["confirm"].items()}
                try:
                    r = conn.call_sync(None, PATH, IFACE, "Confirm", GLib.Variant("(a{sv})", (ch,)),
                                       GLib.VariantType("(u)"), Gio.DBusCallFlags.NONE, 5000, None)
                    say(f"asked {r.unpack()[0]}")
                except GLib.Error:
                    say("refused")
            elif "offers" in c:
                asks = GLib.Variant("a(ss)", [tuple(a) for a in c["offers"]])
                conn.call_sync(None, PATH, IFACE, "SetOffers",
                               GLib.Variant("(a{sv})", ({"asks": asks},)), None,
                               Gio.DBusCallFlags.NONE, 5000, None)
                say("offered")
            elif "redeem" in c:
                token, pid = c["redeem"]
                r = conn.call_sync(None, PATH, IFACE, "RedeemActivation", GLib.Variant("(su)", (token, pid)),
                                   GLib.VariantType("(b)"), Gio.DBusCallFlags.NONE, 5000, None)
                say(f"redeem {token} {pid} {'yes' if r.unpack()[0] else 'no'}")
            elif "close" in c:
                conn.call_sync(None, PATH, IFACE, "CloseQuestion", GLib.Variant("(u)", (c["close"],)),
                               None, Gio.DBusCallFlags.NONE, 5000, None)
        return True
    GLib.timeout_add(40, poll)
    loop.run()


if __name__ == "__main__":
    main()
