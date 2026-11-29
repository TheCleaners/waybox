#!/usr/bin/env python3
"""A stand-in media player on the session bus (agent_media_test.py): MPRIS's
two interfaces, org.mpris.MediaPlayer2 (its Identity) and
org.mpris.MediaPlayer2.Player (status, metadata, position, what it can do;
PlayPause, Next, Previous). Each method called is appended to <log> as a
line "NAME METHOD"; PlayPause flips its status.

Usage: fake_mpris_player.py <bus name suffix> <identity> <status> <title> <can go next: 0|1> <log>
Prints "ready" once its name is owned.
"""
import sys

import gi
gi.require_version("Gio", "2.0")
from gi.repository import Gio, GLib  # noqa: E402

XML = """<node>
<interface name="org.mpris.MediaPlayer2">
  <property name="Identity" type="s" access="read"/>
</interface>
<interface name="org.mpris.MediaPlayer2.Player">
  <property name="PlaybackStatus" type="s" access="read"/>
  <property name="Metadata" type="a{sv}" access="read"/>
  <property name="Position" type="x" access="read"/>
  <property name="CanControl" type="b" access="read"/>
  <property name="CanGoNext" type="b" access="read"/>
  <property name="CanGoPrevious" type="b" access="read"/>
  <method name="PlayPause"/>
  <method name="Next"/>
  <method name="Previous"/>
</interface>
</node>"""


def main():
    suffix, identity, status, title, can_next, log = sys.argv[1:7]
    state = {"status": status}

    def get(conn, sender, path, iface, prop):
        if prop == "Identity":
            return GLib.Variant("s", identity)
        if prop == "PlaybackStatus":
            return GLib.Variant("s", state["status"])
        if prop == "Metadata":
            return GLib.Variant("a{sv}", {
                "xesam:title": GLib.Variant("s", title),
                "xesam:artist": GLib.Variant("as", ["Artist A", "Artist B"]),
                "xesam:album": GLib.Variant("s", "An Album"),
                "mpris:length": GLib.Variant("x", 245_000_000)})
        if prop == "Position":
            return GLib.Variant("x", 61_000_000)
        if prop == "CanControl":
            return GLib.Variant("b", True)
        if prop == "CanGoNext":
            return GLib.Variant("b", can_next == "1")
        if prop == "CanGoPrevious":
            return GLib.Variant("b", True)
        return None

    def call(conn, sender, path, iface, method, params, inv):
        with open(log, "a") as f:
            f.write(f"{suffix} {method}\n")
        if method == "PlayPause":
            state["status"] = "Paused" if state["status"] == "Playing" else "Playing"
        inv.return_value(None)

    conn = Gio.bus_get_sync(Gio.BusType.SESSION, None)
    node = Gio.DBusNodeInfo.new_for_xml(XML)
    for iface in node.interfaces:
        conn.register_object("/org/mpris/MediaPlayer2", iface, call, get, None)
    Gio.bus_own_name_on_connection(conn, "org.mpris.MediaPlayer2." + suffix, Gio.BusNameOwnerFlags.NONE,
                                   lambda *a: print("ready", flush=True), None)
    GLib.MainLoop().run()


if __name__ == "__main__":
    sys.exit(main())
