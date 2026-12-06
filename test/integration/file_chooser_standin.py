#!/usr/bin/env python3
"""A stand-in xdg-desktop-portal with only FileChooser, for tests, on the bus
DBUS_SESSION_BUS_ADDRESS names (a private one).

Prints "ready <pid>"; for each OpenFile/SaveFile, a line
"open|save <request> <json of title, parent and options>"; "closed <request>"
when a request is closed. Reads commands on stdin:
  respond <request> <code> [<uri>]   the Response signal (0 picked, 1, 2)
With STANDIN_CHOOSER set (a dialog_client), each chooser is drawn as a
backend does: a window (app id wb-chooser) attached to parent_window's
handle (xdg-foreign) before it maps, on WAYLAND_DISPLAY; "chooser <pid>"
printed; it closes with its request.

Usage: file_chooser_standin.py
"""
import json
import os
import subprocess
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
    windows = {}

    def drop_window(request):
        w = windows.pop(request, None)
        if w is not None:
            w.stdin.close()
            w.wait(5)

    def on_request(conn, sender, path, iface, method, params, inv):
        print(f"closed {path}", flush=True)
        inv.return_value(None)
        rid = registered.pop(path, None)
        if rid is not None:
            conn.unregister_object(rid)
        drop_window(path)

    def call(conn, sender, path, iface, method, params, inv):
        parent, title, opts = params.unpack()
        request = f"{PATH}/request/{sender[1:].replace('.', '_')}/{opts.get('handle_token', 'x')}"
        registered[request] = conn.register_object(request, request_info, on_request, None, None)
        inv.return_value(GLib.Variant("(o)", (request,)))
        shown = {"title": title, "parent": parent, "modal": opts.get("modal"),
                 "filters": opts.get("filters")}
        print(f"{'save' if method == 'SaveFile' else 'open'} {request} {json.dumps(shown)}", flush=True)
        client = os.environ.get("STANDIN_CHOOSER")
        if client and parent.startswith("wayland:"):
            w = subprocess.Popen([client, "import", "wb-chooser", parent[len("wayland:"):], "plain"],
                                 stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            windows[request] = w
            print(f"chooser {w.pid}", flush=True)

    bus.register_object(PATH, info, call, None, None)

    def respond(request, code, uri):
        results = {"uris": GLib.Variant("as", [uri])} if uri else {}
        bus.emit_signal(None, request, "org.freedesktop.portal.Request", "Response",
                        GLib.Variant("(ua{sv})", (code, results)))
        rid = registered.pop(request, None)
        if rid is not None:
            bus.unregister_object(rid)
        drop_window(request)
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
    for request in list(windows):
        drop_window(request)


if __name__ == "__main__":
    main()
