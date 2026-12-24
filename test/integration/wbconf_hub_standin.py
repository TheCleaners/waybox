#!/usr/bin/env python3
"""A stand-in for waybox-agent-hub's state on the session bus
(org.waybox.AgentHub1), for wbconf's Assistants page.

Agents: two connected, "phone" (client "Some Agent", safe) and
"claude-code" (its own name the same, connected at a set time). Bindings: none
at first. Propose (kind binding) is taken as the user confirming it: a
moment later a binding shows with a token file under TOKENS. Revoke takes
a binding away. Providers: one pending, one waiting for its tools'
review, one approved with a language not reviewed, one refused, and the
compositor's own (built in); RefuseProvider refuses one. Each call is
written to LOG, one JSON line each.

Usage: agent_hub_standin.py LOG TOKENS
"""
import json
import os
import sys

import gi
gi.require_version("Gio", "2.0")
from gi.repository import Gio, GLib

NAME = "org.waybox.AgentHub1"
PATH = "/org/waybox/AgentHub1"
XML = """<node><interface name="org.waybox.AgentHub1">
  <property name="Agents" type="aa{sv}" access="read"/>
  <property name="Bindings" type="aa{sv}" access="read"/>
  <property name="Grants" type="aa{sv}" access="read"/>
  <property name="Providers" type="aa{sv}" access="read"/>
  <property name="Mutes" type="aa{sv}" access="read"/>
  <property name="WindowMutes" type="aa{sv}" access="read"/>
  <method name="MuteWindows"><arg name="agent" type="s" direction="in"/>
    <arg name="until" type="x" direction="in"/></method>
  <method name="UnmuteWindows"><arg name="key" type="s" direction="in"/></method>
  <property name="Stopped" type="b" access="read"/>
  <method name="Unmute"><arg name="key" type="s" direction="in"/></method>
  <method name="RefuseProvider"><arg name="id" type="s" direction="in"/></method>
  <method name="ProviderDetails"><arg name="id" type="s" direction="in"/>
    <arg name="details" type="a{sv}" direction="out"/></method>
  <method name="Propose"><arg name="change" type="a{sv}" direction="in"/></method>
  <method name="Revoke"><arg name="id" type="s" direction="in"/></method>
  <method name="Stop"/>
</interface></node>"""

log_path, tokens = sys.argv[1], sys.argv[2]
agents = [{"id": "7", "label": "phone", "client": "Some Agent", "profile": "safe",
           "mute_key": "connection:7", "listed": 7, "through_gateway": 3},
          # (its label and its own name the same; when it connected)
          {"id": "8", "label": "claude-code", "client": "claude-code", "profile": "safe",
           "since": 1795500000, "mute_key": "connection:8"}]
# (an assistant not connected now whose windows the user muted, by its binding)
window_mutes = [{"key": "binding:b-77", "label": "laptop", "until": 1795507200}]
bindings = []
# (a window shared with the connected claude-code by "Ask AI": its grant)
grants = [{"id": "w-9", "window": "abc123", "app_id": "org.keepassxc.KeePassXC", "ask": "laptop",
           "sensitivity": "content, capture", "agent": "8", "since": 1795500300, "until": 0}]
providers = [
    {"id": "org.example.New", "name": "New", "state": "pending", "connected": False, "tools": 2,
     "highest": "act", "icon": "media-playback-start"},
    {"id": "org.example.Run", "name": "Run", "state": "review", "connected": True, "tools": 1,
     "highest": "read"},
    {"id": "org.example.Old", "name": "Old", "state": "approved", "connected": True, "tools": 1,
     "highest": "read", "new_languages": ["fr"]},
    {"id": "org.example.Bad", "name": "Bad", "state": "refused", "connected": False, "tools": 1,
     "highest": "exec"},
    {"id": "org.waybox.Waybox", "name": "Waybox", "state": "approved", "connected": True, "tools": 12,
     "highest": "input", "builtin": True},
    # (UI providers: one approved, one not yet: never offered for a kind)
    {"id": "org.example.Pop", "name": "Pop", "state": "approved", "connected": True, "tools": 1,
     "highest": "ui", "kinds": ["ask", "choose"]},
    {"id": "org.example.Wait", "name": "Wait", "state": "pending", "connected": False, "tools": 1,
     "highest": "ui", "kinds": ["ask"]}]
# (a program the user muted, until a set time)
mutes = [{"key": ":1.42", "program": "pushy-agent", "until": 1795503600}]
stopped = [False]
conn = None
next_id = [1]


def log(entry):
    with open(log_path, "a") as f:
        f.write(json.dumps(entry) + "\n")


def variant_of(k, v):
    if isinstance(v, bool):
        return GLib.Variant("b", v)
    if isinstance(v, list):
        return GLib.Variant("as", v)
    if isinstance(v, int):
        return GLib.Variant("u" if k == "tools" else "x", v)
    return GLib.Variant("s", v)


def as_variant(records):
    return GLib.Variant("aa{sv}", [{k: variant_of(k, v) for k, v in r.items()} for r in records])


def changed(name, records):
    conn.emit_signal(None, PATH, "org.freedesktop.DBus.Properties", "PropertiesChanged",
                     GLib.Variant("(sa{sv}as)", (NAME, {name: as_variant(records)}, [])))


def bind(profile, label):
    bid = f"b-{next_id[0]}"
    next_id[0] += 1
    token = os.path.join(tokens, f"{label}.token")
    with open(token, "w") as f:
        f.write("secret\n")
    bindings.append({"id": bid, "label": label, "profile": profile, "token_file": token, "role": "agent"})
    if label == "boxed":  # (the same app offers tools too: remembered apart)
        bindings.append({"id": "b-app", "label": "org.example.Boxed", "app_id": "org.example.Boxed",
                         "role": "provider", "profile": "", "token_file": ""})
    changed("Bindings", bindings)
    return False


def on_call(c, sender, path, iface, method, params, invocation):
    if method == "Propose":
        change = params.unpack()[0]
        # (the act's xdg-activation token: whether one came, on a line of its own)
        token = change.pop("activation_token", "")
        log({"Propose": change})
        log({"ProposeToken": bool(token)})
        if change.get("id") == "org.example.Bad":
            invocation.return_dbus_error("org.freedesktop.DBus.Error.LimitsExceeded",
                                         "too many proposals: at most 3 a minute (ProposeRate)")
            return
        if change.get("kind") == "binding":
            GLib.timeout_add(300, bind, change.get("profile", ""), change.get("label", ""))
    elif method == "ProviderDetails":
        pid = params.unpack()[0]
        log({"ProviderDetails": pid})
        tools = [{"name": "play", "title": GLib.Variant("s", "Play a song"), "sensitivity": "read",
                  "description": "Plays it"},
                 {"name": "wipe", "sensitivity": "act", "description": "Clears the queue"},
                 {"name": "capture_window", "title": GLib.Variant("s", "Capture a window"), "sensitivity": "capture", "description": "An image of one window, drawn by the compositor: its contents as they look now, whether shown or not."}]
        details = {"id": GLib.Variant("s", pid), "state": GLib.Variant("s", "pending"),
                   "tools": GLib.Variant("aa{sv}", [{k: (v if isinstance(v, GLib.Variant)
                                                         else GLib.Variant("s", v))
                                                     for k, v in t.items()} for t in tools])}
        invocation.return_value(GLib.Variant("(a{sv})", (details,)))
        return
    elif method == "Unmute":
        key = params.unpack()[0]
        log({"Unmute": key})
        mutes[:] = [m for m in mutes if m["key"] != key]
        changed("Mutes", mutes)
    elif method == "MuteWindows":
        agent, until = params.unpack()
        log({"MuteWindows": [agent, until]})
        for a in agents:
            if a["id"] == agent:
                a["windows_muted"] = until
                window_mutes.append({"key": a["mute_key"], "label": a["label"], "until": until})
        changed("Agents", agents)
        changed("WindowMutes", window_mutes)
    elif method == "UnmuteWindows":
        key = params.unpack()[0]
        log({"UnmuteWindows": key})
        window_mutes[:] = [m for m in window_mutes if m["key"] != key]
        for a in agents:
            if a.get("mute_key") == key:
                a.pop("windows_muted", None)
        changed("Agents", agents)
        changed("WindowMutes", window_mutes)
    elif method == "RefuseProvider":
        pid = params.unpack()[0]
        log({"RefuseProvider": pid})
        for p in providers:
            if p["id"] == pid:
                p["state"] = "refused"
                p.pop("new_languages", None)
        changed("Providers", providers)
    elif method == "Stop":
        log({"Stop": True})

        def stop():
            stopped[0] = True
            conn.emit_signal(None, PATH, "org.freedesktop.DBus.Properties", "PropertiesChanged",
                             GLib.Variant("(sa{sv}as)", (NAME, {"Stopped": GLib.Variant("b", True)}, [])))
            return False
        GLib.timeout_add(1500, stop)  # (the compositor's answer, a while later)
    elif method == "Revoke":
        bid = params.unpack()[0]
        log({"Revoke": bid})
        label = next((b["label"] for b in bindings if b["id"] == bid), "")
        # ("boxed": the hub refuses; "elsewhere": revoked, its state not written)
        if label == "boxed":
            invocation.return_dbus_error("org.freedesktop.DBus.Error.Failed", "a test's refusal")
            return
        bindings[:] = [b for b in bindings if b["id"] != bid]
        changed("Bindings", bindings)
        grants[:] = [g for g in grants if g["id"] != bid]
        changed("Grants", grants)
        if label == "elsewhere":
            invocation.return_dbus_error("org.waybox.AgentHub1.Error.NotSaved",
                                         "revoked, but not saved (No space left on device): Waybox keeps trying")
            return
    invocation.return_value(None)


def on_get(c, sender, path, iface, prop):
    if prop == "Stopped":
        return GLib.Variant("b", stopped[0])
    return as_variant(agents if prop == "Agents" else grants if prop == "Grants"
                      else providers if prop == "Providers" else mutes if prop == "Mutes"
                      else window_mutes if prop == "WindowMutes" else bindings)


conn = Gio.bus_get_sync(Gio.BusType.SESSION, None)
node = Gio.DBusNodeInfo.new_for_xml(XML)
conn.register_object(PATH, node.interfaces[0], on_call, on_get, None)
Gio.bus_own_name_on_connection(conn, NAME, Gio.BusNameOwnerFlags.NONE,
                               lambda *a: print("ready", flush=True), None)
GLib.MainLoop().run()
