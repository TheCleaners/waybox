"""A sandboxed app using the Agent portal, for agent_portal_test.py and
agent_portal_provider_test.py: run
inside a sandbox (bwrap, with a /.flatpak-info of the test's), it connects
to the bus at argv[1] and does what it's told, one JSON line a command on
its standard input, one JSON line an answer on its standard output:

  {"op": "create"}                      -> {"session": path} | {"error": …}
  {"op": "start", "session": path, "role": "agent", "persist": false,
   "restore_token": "…"?, "wait": true?} -> {"response": u, "results": {…}} | {"error": …}
                                         (wait false: {"request": path}, answered by "await")
  {"op": "await", "request": path, "timeout": s} -> {"response": u, …} | {"pending": true}
  {"op": "close_request", "request": path} -> {} | {"error": …}
  {"op": "connect", "session": path, "method": "ConnectAgent", "manifest": id?}
                                        -> {"slot": n} | {"error": …}
  {"op": "serve", "slot": n, "tools": [definition…]} -> {}: an MCP server on
                                         it from now on (RegisterProvider's),
                                         each call answered "NAME: TEXT"
  {"op": "hang_up", "slot": n}          -> {}: its end of the socket closed
  {"op": "mcp", "slot": n, "msg": {…}}  -> {"reply": {…}} (the answer to its id)
  {"op": "eof", "slot": n, "timeout": s} -> {"eof": bool}: the hub closed it
  {"op": "close", "session": path}      -> {} | {"error": …}
  {"op": "closed", "session": path, "timeout": s} -> {"closed": bool}: Closed came
  {"op": "unique"}                      -> {"name": its unique name}
  {"op": "drop_bus"}                    -> {}: its bus connection closed
"""
import json
import os
import select
import socket
import sys
import threading
import time

import gi
gi.require_version("Gio", "2.0")
from gi.repository import Gio, GLib  # noqa: E402

NAME, PATH, IFACE = "org.waybox.portal.Agent", "/org/freedesktop/portal/desktop", "org.freedesktop.portal.Agent"


class App:
    def __init__(self, address):
        self.ctx = GLib.MainContext.default()
        self.conn = Gio.DBusConnection.new_for_address_sync(
            address, Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT |
            Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION, None, None)
        self.sender = self.conn.get_unique_name()[1:].replace(".", "_")
        self.next = 0
        self.slots = {}
        self.ended = {}       # a served slot -> set once the hub closed it
        self.closed = set()
        self.responses = {}   # request path -> [(response, results)]

    def token(self):
        self.next += 1
        return f"t{self.next}"

    def pump(self, until, timeout):
        end = time.time() + timeout
        while not until() and time.time() < end:
            self.ctx.iteration(False)
            time.sleep(0.01)
        return until()

    def call(self, method, args):
        try:
            return self.conn.call_sync(NAME, PATH, IFACE, method, args, None, Gio.DBusCallFlags.NONE, 5000,
                                       None).unpack()
        except GLib.Error as e:
            return {"error": e.message}

    def requested(self, method, args, token, wait=True):
        """A call answered by its Request's Response."""
        path = f"/org/freedesktop/portal/desktop/request/{self.sender}/{token}"
        got = self.responses.setdefault(path, [])
        self.conn.signal_subscribe(None, "org.freedesktop.portal.Request", "Response", path, None,
                                   Gio.DBusSignalFlags.NO_MATCH_RULE, lambda *a: got.append(a[5].unpack()))
        r = self.call(method, args)
        if isinstance(r, dict):
            return r
        if r[0] != path:
            return {"error": f"request path {r[0]}, not {path}"}
        if not wait:
            return {"request": path}
        return self.wait_response(path, 10)

    def wait_response(self, path, timeout):
        got = self.responses.get(path, [])
        if not self.pump(lambda: got, timeout):
            return {"pending": True}
        return {"response": got[0][0], "results": got[0][1]}

    def watch_closed(self, path):
        self.conn.signal_subscribe(None, "org.freedesktop.portal.Session", "Closed", path, None,
                                   Gio.DBusSignalFlags.NO_MATCH_RULE, lambda *a: self.closed.add(path))

    def serve(self, s, tools, ended):
        """An MCP server of the older era (initialize), on a thread."""
        buf = b""
        while True:
            try:
                data = s.recv(65536)
            except OSError:
                data = b""
            if not data:
                break
            buf += data
            while b"\n" in buf:
                line, buf = buf.split(b"\n", 1)
                m = json.loads(line)
                rid, method = m.get("id"), m.get("method")
                if rid is None or method is None:
                    continue
                reply = {"jsonrpc": "2.0", "id": rid}
                if method == "initialize":
                    reply["result"] = {"protocolVersion": "2025-11-25", "capabilities": {"tools": {}},
                                       "serverInfo": {"name": "app", "version": "1"}}
                elif method == "tools/list":
                    reply["result"] = {"tools": tools}
                elif method == "tools/call":
                    p = m.get("params", {})
                    text = f"{p.get('name')}: {p.get('arguments', {}).get('text', '')}"
                    reply["result"] = {"content": [{"type": "text", "text": text}]}
                else:
                    reply["error"] = {"code": -32601, "message": "no such method"}
                try:
                    s.sendall((json.dumps(reply) + "\n").encode())
                except OSError:
                    pass
        ended.set()

    def run(self, cmd):
        op = cmd["op"]
        if op == "unique":
            return {"name": self.conn.get_unique_name()}
        if op == "create":
            t = self.token()
            r = self.requested("CreateSession", GLib.Variant("(a{sv})", ({
                "handle_token": GLib.Variant("s", t),
                "session_handle_token": GLib.Variant("s", "s" + t)},),), t)
            if "error" in r:
                return r
            path = r["results"].get("session_handle", "")
            self.watch_closed(path)
            return {"session": path}
        if op == "start":
            t = self.token()
            opts = {"handle_token": GLib.Variant("s", t), "role": GLib.Variant("s", cmd.get("role", "agent")),
                    "persist": GLib.Variant("b", cmd.get("persist", False))}
            if cmd.get("restore_token"):
                opts["restore_token"] = GLib.Variant("s", cmd["restore_token"])
            return self.requested("Start", GLib.Variant("(osa{sv})", (cmd["session"], "", opts)), t,
                                  cmd.get("wait", True))
        if op == "await":
            return self.wait_response(cmd["request"], cmd.get("timeout", 5))
        if op == "close_request":
            try:
                self.conn.call_sync(NAME, cmd["request"], "org.freedesktop.portal.Request", "Close", None, None,
                                    Gio.DBusCallFlags.NONE, 5000, None)
                return {}
            except GLib.Error as e:
                return {"error": e.message}
        if op == "connect":
            try:
                r, fds = self.conn.call_with_unix_fd_list_sync(
                    NAME, PATH, IFACE, cmd.get("method", "ConnectAgent"),
                    GLib.Variant("(oa{sv})", (cmd["session"], {"manifest": GLib.Variant("s", cmd["manifest"])}
                                              if "manifest" in cmd else {})), GLib.VariantType("(h)"),
                    Gio.DBusCallFlags.NONE, 5000, None, None)
            except GLib.Error as e:
                return {"error": e.message}
            fd = fds.get(r.unpack()[0])
            s = socket.socket(fileno=fd)
            slot = len(self.slots) + 1
            self.slots[slot] = [s, b""]
            return {"slot": slot}
        if op == "mcp":
            s, buf = self.slots[cmd["slot"]]
            s.sendall((json.dumps(cmd["msg"]) + "\n").encode())
            end = time.time() + 10
            while time.time() < end:
                while b"\n" in buf:
                    line, buf = buf.split(b"\n", 1)
                    m = json.loads(line)
                    if m.get("id") == cmd["msg"].get("id") and "method" not in m:
                        self.slots[cmd["slot"]][1] = buf
                        return {"reply": m}
                r, _, _ = select.select([s], [], [], 0.2)
                if r:
                    data = s.recv(65536)
                    if not data:
                        return {"error": "closed"}
                    buf += data
            return {"error": "no answer"}
        if op == "serve":
            self.ended[cmd["slot"]] = threading.Event()
            threading.Thread(target=self.serve, args=(self.slots[cmd["slot"]][0], cmd["tools"],
                                                      self.ended[cmd["slot"]]), daemon=True).start()
            return {}
        if op == "hang_up":
            self.slots[cmd["slot"]][0].shutdown(socket.SHUT_RDWR)
            return {}
        if op == "eof" and cmd["slot"] in self.ended:
            return {"eof": self.ended[cmd["slot"]].wait(cmd.get("timeout", 3))}
        if op == "eof":
            s = self.slots[cmd["slot"]][0]
            end = time.time() + cmd.get("timeout", 3)
            while time.time() < end:
                r, _, _ = select.select([s], [], [], 0.1)
                if r:
                    try:
                        if not s.recv(65536):
                            return {"eof": True}
                    except OSError:
                        return {"eof": True}
            return {"eof": False}
        if op == "close":
            try:
                self.conn.call_sync(NAME, cmd["session"], "org.freedesktop.portal.Session", "Close", None, None,
                                    Gio.DBusCallFlags.NONE, 5000, None)
                return {}
            except GLib.Error as e:
                return {"error": e.message}
        if op == "closed":
            return {"closed": self.pump(lambda: cmd["session"] in self.closed, cmd.get("timeout", 3))}
        if op == "drop_bus":
            self.conn.close_sync(None)
            return {}
        return {"error": f"no op {op}"}


def main():
    app = App(sys.argv[1])
    print(json.dumps({"ready": True, "pid": os.getpid()}), flush=True)
    for line in sys.stdin:
        if not line.strip():
            continue
        try:
            out = app.run(json.loads(line))
        except Exception as e:  # (said to the test, which fails on it)
            out = {"error": f"{type(e).__name__}: {e}"}
        print(json.dumps(out), flush=True)


if __name__ == "__main__":
    main()
