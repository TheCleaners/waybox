#!/usr/bin/env python3
"""A stand-in xdg-desktop-portal with only FileChooser, for tests, on the bus
DBUS_SESSION_BUS_ADDRESS names (a private one). It also owns a backend's
name (org.freedesktop.impl.portal.desktop.standin), so its process is the
one the hub finds as the chooser's.

Prints "ready <pid>"; for each OpenFile/SaveFile, a line
"open|save <request> <json of title and options>"; "closed <request>" when
a request is closed. Reads commands on stdin:
  respond <request> <code> [<uri>]   the Response signal (0 picked, 1, 2)

Usage: file_chooser_standin.py
"""
import json
import os
import sys
import threading

import gi
gi.require_version("Gio", "2.0")
from gi.repository import Gio, GLib  # noqa: E402

PATH = "/org/freedesktop/portal/desktop"
BACKEND = "org.freedesktop.impl.portal.desktop.standin"
XML = """
<node>
  <interface name="org.freedesktop.portal.FileChooser">
    <method name="OpenFile">
      <arg type="s" name="parent_window" direction="in"/>
      <arg type="s" name="title" direction="in"/>
      <arg type="a{sv}" name="options" direction="in"/>
      <arg type="o" name="handle" direction="out"/>
    </method>
    <method name="SaveFile">
      <arg type="s" name="parent_window" direction="in"/>
      <arg type="s" name="title" direction="in"/>
      <arg type="a{sv}" name="options" direction="in"/>
      <arg type="o" name="handle" direction="out"/>
    </method>
  </interface>
</node>
"""
REQUEST_XML = """
<node>
  <interface name="org.freedesktop.portal.Request">
    <method name="Close"/>
  </interface>
</node>
"""


def main():
    loop = GLib.MainLoop()
    bus = Gio.bus_get_sync(Gio.BusType.SESSION, None)
    info = Gio.DBusNodeInfo.new_for_xml(XML).interfaces[0]
    request_info = Gio.DBusNodeInfo.new_for_xml(REQUEST_XML).interfaces[0]
    registered = {}

    def on_request(conn, sender, path, iface, method, params, inv):
        print(f"closed {path}", flush=True)
        inv.return_value(None)
        rid = registered.pop(path, None)
        if rid is not None:
            conn.unregister_object(rid)

    def call(conn, sender, path, iface, method, params, inv):
        parent, title, opts = params.unpack()
        request = f"{PATH}/request/{sender[1:].replace('.', '_')}/{opts.get('handle_token', 'x')}"
        registered[request] = conn.register_object(request, request_info, on_request, None, None)
        inv.return_value(GLib.Variant("(o)", (request,)))
        shown = {"title": title, "parent": parent, "modal": opts.get("modal"),
                 "filters": opts.get("filters")}
        print(f"{'save' if method == 'SaveFile' else 'open'} {request} {json.dumps(shown)}", flush=True)

    bus.register_object(PATH, info, call, None, None)

    def respond(request, code, uri):
        results = {"uris": GLib.Variant("as", [uri])} if uri else {}
        bus.emit_signal(None, request, "org.freedesktop.portal.Request", "Response",
                        GLib.Variant("(ua{sv})", (code, results)))
        rid = registered.pop(request, None)
        if rid is not None:
            bus.unregister_object(rid)
        return False

    def commands():
        for line in sys.stdin:
            parts = line.split()
            if len(parts) >= 3 and parts[0] == "respond":
                GLib.idle_add(respond, parts[1], int(parts[2]), parts[3] if len(parts) > 3 else None)
        GLib.idle_add(loop.quit)

    owned = []

    def got(*_):
        owned.append(1)
        if len(owned) == 2:
            print(f"ready {os.getpid()}", flush=True)

    for name in ("org.freedesktop.portal.Desktop", BACKEND):
        Gio.bus_own_name_on_connection(bus, name, Gio.BusNameOwnerFlags.NONE, got, None)
    threading.Thread(target=commands, daemon=True).start()
    loop.run()


if __name__ == "__main__":
    main()
