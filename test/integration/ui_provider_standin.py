#!/usr/bin/env python3
"""A stand-in UI provider (agent_ui_providers_test.py): registers with the
hub's provider socket under <id>, then serves org.waybox.AgentUI1 on that
socket as peer-to-peer D-Bus.

Prints, a line each:
  answer JSON                      the hub's answer to the handshake
  ready                            D-Bus up
  call METHOD TOKEN JSON           a prompt (Ask, Choose, Form): its arguments
                                   and options, as JSON
  close TOKEN                      the hub closed that request
  open ID TITLE | append ID TEXT | closeout ID | progress ID FRACTION TEXT
  card ID JSON | closecard ID      a pick's card (Waybox's window): opened
                                   (its prompt and options), closed by the hub
Reads commands on stdin:
  respond TOKEN CODE JSON          Response on that request (JSON: results;
                                   lists become as, strings s, bools b)
  mode MODE                        the next prompts: normal, error (a D-Bus
                                   error), hang (no reply; Close confirmed),
                                   hang-noclose (no reply, Close ignored),
                                   hang-late (no reply; an answer on Close)

Usage: ui_provider_standin.py <socket> <id> <token file or -> <xml>
       ui_provider_standin.py --stdin <xml>
The second plays Waybox's own window, as the hub starts it: org.waybox.AgentUI1
on the socket that is its standard input (no handshake), every prompt
answered at once (text "builtin"); its lines as above. A pick's card answers
parent_window "wayland:standin-ID". Its commands come from the file
UI_STANDIN_COMMANDS names, if any (read as lines are added):
  cardclosed ID                    the user closed that card (PickCardClosed)
  cardfail                         the next card fails (a D-Bus error)
  mode wait                        prompts aren't answered (or another mode)
"""
import json
import os
import socket
import sys

import gi
gi.require_version("Gio", "2.0")
from gi.repository import Gio, GLib  # noqa: E402

REQUEST_XML = """<node><interface name="org.freedesktop.portal.Request">
<method name="Close"/>
<signal name="Response"><arg type="u"/><arg type="a{sv}"/></signal>
</interface></node>"""
PREFIX = "/org/waybox/AgentUI1/request/"


def out(line):
    print(line, flush=True)


def plain(v):
    if isinstance(v, GLib.Variant):
        return v.unpack()
    return v


def handshake():
    """Registers on the hub's socket; its socket once answered ok."""
    path, pid, token_file = sys.argv[1:4]
    hs = {"agent-tools-provider": 1, "id": pid}
    if token_file != "-":
        hs["token"] = open(token_file).read().strip()
    s = socket.socket(socket.AF_UNIX)
    s.connect(path)
    s.sendall((json.dumps(hs) + "\n").encode())
    answer = b""
    while not answer.endswith(b"\n"):  # (byte by byte: what follows is D-Bus)
        c = s.recv(1)
        if not c:
            break
        answer += c
    out("answer " + answer.decode().strip())
    if not json.loads(answer or b"{}").get("ok"):
        return None
    return Gio.Socket.new_from_fd(s.detach())


def main():
    builtin = sys.argv[1] == "--stdin"
    if builtin:
        xml = sys.argv[2]
        gsock = Gio.Socket.new_from_fd(os.dup(0))
    else:
        gsock = handshake()
        if gsock is None:
            return 0
        xml = sys.argv[4]
    stream = gsock.connection_factory_create_connection()
    conn = Gio.DBusConnection.new_sync(stream, None, Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT,
                                       None, None)
    if builtin:
        os.close(0)
    node = Gio.DBusNodeInfo.new_for_xml(open(xml).read())
    request_iface = Gio.DBusNodeInfo.new_for_xml(REQUEST_XML).interfaces[0]
    state = {"mode": "normal", "requests": {}, "outputs": 0, "held": []}
    loop = GLib.MainLoop()

    def respond(token, code, results):
        reg = state["requests"].pop(token, None)
        if reg is not None:
            conn.unregister_object(reg)
        conn.emit_signal(None, PREFIX + token, "org.freedesktop.portal.Request", "Response",
                         GLib.Variant("(ua{sv})", (code, results)))

    def on_request(c, sender, obj, iface, method, params, inv, token):
        out(f"close {token}")
        inv.return_value(None)
        if state.get("noclose_" + token):
            return
        if state.get("late_" + token):  # (answered as it closes: to be discarded)
            respond(token, 0, {"text": GLib.Variant("s", "late")})
            return
        respond(token, 2, {})

    def on_call(c, sender, obj, iface, method, params, inv):
        args = [plain(a) for a in params.unpack()]
        if method in ("Ask", "Choose", "Form"):
            opts = args[-1]
            token = opts.get("handle_token", "")
            out(f"call {method} {token} " + json.dumps(args, default=str))
            mode = state["mode"]
            if mode == "error":
                inv.return_dbus_error("org.example.Error.Failed", "it failed")
                return
            reg = conn.register_object(PREFIX + token, request_iface,
                                       lambda *a: on_request(*a, token), None, None)
            state["requests"][token] = reg
            if mode == "hang-noclose":
                state["noclose_" + token] = True
            if mode == "hang-late":
                state["late_" + token] = True
            if mode.startswith("hang"):
                state["held"].append(inv)  # (never answered)
                return
            inv.return_value(GLib.Variant("(o)", (PREFIX + token,)))
            if builtin and mode != "wait":
                GLib.idle_add(lambda: respond(token, 0, {"text": GLib.Variant("s", "builtin")}) and False)
        elif method == "OpenOutput":
            state["outputs"] += 1
            oid = f"out{state['outputs']}"
            out(f"open {oid} {args[0]}")
            inv.return_value(GLib.Variant("(s)", (oid,)))
        elif method == "Append":
            out(f"append {args[0]} {args[1]}")
            inv.return_value(None)
        elif method == "CloseOutput":
            out(f"closeout {args[0]}")
            inv.return_value(None)
        elif method == "Progress":
            out(f"progress {args[0]} {args[1]} {args[2]}")
            inv.return_value(None)
        elif method == "OpenPickCard" and builtin:
            if state.pop("cardfail", False):
                inv.return_dbus_error("org.freedesktop.DBus.Error.NotSupported", "no parent here")
                return
            state["cards"] = state.get("cards", 0) + 1
            cid = f"card{state['cards']}"
            out(f"card {cid} " + json.dumps(args, default=str))
            inv.return_value(GLib.Variant("(ss)", (cid, f"wayland:standin-{cid}")))
        elif method == "ClosePickCard" and builtin:
            out(f"closecard {args[0]}")
            inv.return_value(None)
        else:
            inv.return_dbus_error("org.freedesktop.DBus.Error.UnknownMethod", method)

    def on_get(c, sender, obj, iface, prop):
        return GLib.Variant("as", ["ask", "choose", "form", "output", "progress"])

    conn.register_object("/org/waybox/AgentUI1", node.interfaces[0], on_call, on_get, None)

    def typed(v):
        if isinstance(v, bool):
            return GLib.Variant("b", v)
        if isinstance(v, list):
            return GLib.Variant("as", [str(x) for x in v])
        return GLib.Variant("s", str(v))

    def on_stdin(ch, cond):
        line = ch.readline()
        if not line:
            loop.quit()
            return False
        parts = line.strip().split(" ", 3)
        if parts[0] == "respond" and len(parts) == 4:
            results = {k: typed(v) for k, v in json.loads(parts[3]).items()}
            respond(parts[1], int(parts[2]), results)
        elif parts[0] == "mode" and len(parts) == 2:
            state["mode"] = parts[1]
        return True

    if not builtin:
        GLib.io_add_watch(GLib.IOChannel.unix_new(sys.stdin.fileno()), GLib.PRIORITY_DEFAULT,
                          GLib.IO_IN | GLib.IO_HUP, on_stdin)
    elif os.environ.get("UI_STANDIN_COMMANDS"):
        commands = os.environ["UI_STANDIN_COMMANDS"]
        seen = [0]

        def poll():
            try:
                with open(commands) as f:
                    lines = f.read().splitlines()
            except OSError:
                return True
            for line in lines[seen[0]:]:
                parts = line.split()
                if parts[:1] == ["cardclosed"] and len(parts) == 2:
                    conn.emit_signal(None, "/org/waybox/AgentUI1", "org.waybox.AgentUI1", "PickCardClosed",
                                     GLib.Variant("(s)", (parts[1],)))
                elif parts == ["cardfail"]:
                    state["cardfail"] = True
                elif parts[:1] == ["mode"] and len(parts) == 2:
                    state["mode"] = parts[1]
            seen[0] = len(lines)
            return True
        poll()  # (what was there before it started: before any call)
        GLib.timeout_add(40, poll)
    conn.connect("closed", lambda *a: loop.quit())
    out("ready")
    loop.run()
    return 0


if __name__ == "__main__":
    sys.exit(main())
