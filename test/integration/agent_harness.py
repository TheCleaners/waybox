"""A stand-in compositor for testing the hub on its own (no Waybox): it
starts the real waybox-agent-hub with both sockets, as a compositor does
(fd 3: org.freedesktop.AgentCompositor1, peer-to-peer D-Bus; fd 4: its
tools, MCP), and records what the hub does.

Its tools (manifest org.test.Harness, short name "harness"):
- sleep(ms, progress_ms?): answers after `ms`, reporting progress every
  `progress_ms` if given; counts how many run at once.
- echo(text?, password?): answers at once (password is a Secret).
- zap(window?, force?, fail?, note?, hold_ms?): a destroy tool ("safe"
  never offers it), its text untrusted; force set: answered once at a
  time (OnceOnly=force); fail: an error with that message; note: a
  progress note with that message, then the answer after hold_ms;
- run(command): an exec tool.
As the compositor it also asks the user: each Ask is recorded
(`questions`) and answered from `answers` (a list, taken in order: an
answer, or (answer, details); None or an empty list: never answered),
CloseQuestion recorded (`closed`); `set_away()` sets Away; `set_stopped()`
sets AssistantsStopped and sends Stopped or Resumed (the stop key). Confirm's
changes are recorded (`confirms`) and answered from `confirm_answers`
(True, False, or None: left up, answered later with `confirm_answer()`).
The hub's cancellations are recorded (`cancelled`), and `drop_tools()`
closes the tools socket mid-call (a provider going away).
"""
import json
import os
import socket
import subprocess
import sys
import threading
import time

import gi
gi.require_version("Gio", "2.0")
from gi.repository import Gio, GLib  # noqa: E402

PATH = "/org/freedesktop/AgentCompositor1"
IFACE = "org.freedesktop.AgentCompositor1"

MANIFEST = """[Provider]
Version=1
Id=org.test.Harness
Name=Harness
Mode=compositor
[Tool sleep]
Sensitivity=read
Untrusted=no
Description=Sleeps.
[Tool echo]
Sensitivity=read
Untrusted=no
Secret=password
Description=Echoes.
[Tool zap]
Sensitivity=destroy
Title=Zap a window
Title[de]=Ein Fenster zappen
OnceOnly=force
Description=Zaps.
[Tool run]
Sensitivity=exec
Secret=token
Replaces=text $XDG_CONFIG_HOME/harness/file.txt
Description=Runs.
"""


class Harness:
    def __init__(self, hub, work, xml_path, env_extra=None, capture=None, agent_ui=False,
                 hosted=None, list_all=True):
        self.work = work
        # (hosted: providers it hosts, [(id, manifest)]: Hello says
        # "providers", ListProviders lists them, OpenProvider serves each
        # one's tools, hosted_tools[id], as MCP; set_hosted changes them)
        self.hosted = hosted
        self.hosted_tools = {}
        self.hosted_socks = []   # (id, our end), open ones
        self.opened = []         # OpenProvider's ids, in order
        self.hosted_calls = []   # (id, tool, arguments) as received
        # (agent_ui: Hello says agent_ui, so the hub offers Agent UI)
        self.agent_ui = agent_ui
        # (None: no capture; "sealed" or "unsealed": Hello says capture and the
        # indicator, and Capture answers a 1x1 PNG in a memfd sealed or not;
        # "held": it never answers, each kept in captures_held;
        # changeable between calls)
        self.capture = capture
        self.captures_held = []
        # (RedeemActivation: tokens made from the user's own act, each with
        # the pid that made it; one use each; changeable)
        self.user_tokens = {}
        # (UiRequest: (conn, pid, open) as called, in order; ui_refuse: refused;
        # ui_silent: never answered)
        self.ui_requests = []
        self.ui_titles = {}      # (UiRequest: a conn's "title", when one was given)
        self.ui_refuse = False
        self.ui_silent = False
        self.ui_held = []
        self.locked = False
        self.away = False
        self.stopped = False
        self.questions = []      # Ask's questions, as dicts, in order
        self.closed = []         # CloseQuestion's ids
        self.answers = []        # what the "user" answers, in order
        self.ask_delay_ms = 0    # Ask's reply held back this long (a slow compositor)
        self.confirms = []       # Confirm's changes, as dicts, in order
        self.stop_requests = 0   # StopAssistants calls
        self.confirm_answers = []
        self._next_q = 1
        self.calls = []          # (name, arguments) as received
        self.cancelled = []      # request ids the hub cancelled
        self.running = 0
        self.max_running = 0
        self.lock = threading.Lock()
        data = os.path.join(work, "data", "agents", "tools")
        os.makedirs(data, exist_ok=True)
        with open(os.path.join(data, "org.test.Harness.ini"), "w") as f:
            f.write(MANIFEST)
        # (list_all: every profile's agents listed every tool (List=all),
        # from a system folder below the test's own, which may say other;
        # False: as installed, the first layer and the gateway)
        etc_dirs = os.path.join(work, "etc")
        if list_all:
            lists = os.path.join(work, "etc-list", "agents", "tools")
            os.makedirs(lists, exist_ok=True)
            with open(os.path.join(lists, "settings.ini"), "w") as f:
                f.write("".join(f"[Profile {p}]\nList=all\n\n" for p in ("safe", "trusted", "full")))
            etc_dirs += ":" + os.path.join(work, "etc-list")
        self.run_dir = os.path.join(work, "run")
        os.makedirs(self.run_dir, 0o700, exist_ok=True)
        self.state_dir = os.path.join(work, "state")
        self.env = dict(os.environ, XDG_RUNTIME_DIR=self.run_dir,
                        XDG_CONFIG_HOME=os.path.join(work, "config"),
                        XDG_CONFIG_DIRS=etc_dirs,
                        XDG_DATA_HOME=os.path.join(work, "data"),
                        XDG_DATA_DIRS=os.path.join(work, "data-dirs"),
                        XDG_STATE_HOME=self.state_dir, LC_ALL="C", LANGUAGE="")
        self.env.update(env_extra or {})  # (a test's own, LANGUAGE's included)
        for k in ("AGENT_COMPOSITOR_FD", "AGENT_COMPOSITOR_TOOLS_FD", "AGENT_TOOLS_SOCKET"):
            self.env.pop(k, None)
        with open(xml_path) as f:
            self.node = Gio.DBusNodeInfo.new_for_xml(f.read())
        self.hub_path = hub
        self.log = open(os.path.join(work, "hub.log"), "w")
        self._spawn()

    def _spawn(self):
        """A hub, with new sockets for it, as a compositor starts one."""
        self.ctx = GLib.MainContext.new()
        self.loop = GLib.MainLoop.new(self.ctx, False)
        self.conn = None
        dbus_ours, dbus_theirs = socket.socketpair()
        self.tools_ours, tools_theirs = socket.socketpair()
        # (put at 3 and 4, as a compositor does: out of the way first, as
        # either could be 3 or 4; a shell's redirections take one digit)
        place = ("import os, sys\n"
                 "a = os.dup(int(sys.argv[1])); b = os.dup(int(sys.argv[2]))\n"
                 "a2 = os.dup2(a, 30); b2 = os.dup2(b, 31)\n"
                 "os.dup2(a2, 3); os.dup2(b2, 4)\n"
                 "os.close(a2); os.close(b2)\n"
                 "os.execv(sys.argv[3], sys.argv[3:])\n")
        self.hub = subprocess.Popen(
            [sys.executable, "-c", place, str(dbus_theirs.fileno()), str(tools_theirs.fileno()),
             self.hub_path],
            env=dict(self.env, AGENT_COMPOSITOR_FD="3", AGENT_COMPOSITOR_TOOLS_FD="4"),
            pass_fds=(dbus_theirs.fileno(), tools_theirs.fileno()),
            stdout=self.log, stderr=subprocess.STDOUT)
        dbus_theirs.close()
        tools_theirs.close()
        self._dbus_sock = dbus_ours
        threading.Thread(target=self._dbus, daemon=True).start()
        threading.Thread(target=self._tools, args=(self.tools_ours,), daemon=True).start()

    def restart(self):
        """The hub killed (a crash), and a new one started, as the
        compositor's supervision does."""
        self.hub.kill()
        self.hub.wait()
        self.loop.quit()
        try:
            self.tools_ours.close()
        except OSError:
            pass
        self._spawn()

    # -- the compositor interface ------------------------------------
    def _dbus(self):
        self.ctx.push_thread_default()
        gsock = Gio.Socket.new_from_fd(self._dbus_sock.detach())
        stream = gsock.connection_factory_create_connection()
        self.conn = Gio.DBusConnection.new_sync(
            stream, Gio.dbus_generate_guid(),
            Gio.DBusConnectionFlags.AUTHENTICATION_SERVER |
            Gio.DBusConnectionFlags.DELAY_MESSAGE_PROCESSING, None, None)
        self.conn.register_object(PATH, self.node.interfaces[0], self._method, self._get, None)
        self.conn.start_message_processing()
        self.loop.run()

    def _method(self, conn, sender, path, iface, method, params, inv):
        if method == "Ask":
            q = params.unpack()[0]
            qid = self._next_q
            self._next_q += 1
            self.questions.append(dict(q, id=qid))
            if self.ask_delay_ms:
                def reply(inv=inv, qid=qid):
                    inv.return_value(GLib.Variant("(u)", (qid,)))
                    return False
                src = GLib.timeout_source_new(self.ask_delay_ms)
                src.set_callback(lambda *_: reply())
                src.attach(self.ctx)
            else:
                inv.return_value(GLib.Variant("(u)", (qid,)))
            if self.answers:
                a = self.answers.pop(0)
                if a is not None:
                    answer, details = a if isinstance(a, tuple) else (a, {})
                    det = {k: GLib.Variant("b" if isinstance(v, bool) else "x" if isinstance(v, int)
                                           else "s", v)
                           for k, v in details.items()}

                    def emit(qid=qid, answer=answer, det=det):
                        self.conn.emit_signal(None, PATH, IFACE, "Answered",
                                              GLib.Variant("(usa{sv})", (qid, answer, det)))
                        return False
                    # (on the harness's own context, where its D-Bus runs)
                    src = GLib.timeout_source_new(50)
                    src.set_callback(lambda *_: emit())
                    src.attach(self.ctx)
            return
        if method == "Confirm":
            c = params.unpack()[0]
            qid = self._next_q
            self._next_q += 1
            self.confirms.append(dict(c, id=qid))
            inv.return_value(GLib.Variant("(u)", (qid,)))
            if self.confirm_answers:
                yes = self.confirm_answers.pop(0)
                if isinstance(yes, tuple):  # (False, mute_for): no, and don't ask again
                    self.confirm_answer(qid, yes[0], mute_for=yes[1])
                elif yes is not None:
                    self.confirm_answer(qid, yes)
            return
        if method == "StopAssistants":
            self.stop_requests += 1
            inv.return_value(None)
            return
        if method == "CloseQuestion":
            self.closed.append(params.unpack()[0])
            inv.return_value(None)
            return
        if method == "UiRequest":
            conn, info = params.unpack()
            self.ui_requests.append((conn, info.get("pid"), info.get("open")))
            if "title" in info:
                self.ui_titles[conn] = info["title"]
            if self.ui_silent:
                self.ui_held.append(inv)  # (kept: dropped, it would be answered)
                return
            if self.ui_refuse:
                inv.return_dbus_error("org.freedesktop.DBus.Error.Failed", "refused")
            else:
                inv.return_value(None)
            return
        if method == "RedeemActivation":
            token, pid = params.unpack()
            users = self.user_tokens.get(token) == pid and pid != 0
            if users:
                del self.user_tokens[token]
            inv.return_value(GLib.Variant("(b)", (users,)))
            return
        if method == "Hello":
            info = {"name": GLib.Variant("s", "harness"),
                    "locked": GLib.Variant("b", self.locked),
                    "provider": GLib.Variant("s", "org.test.Harness")}
            if self.capture:
                info["capture"] = GLib.Variant("b", True)
                info["indicator"] = GLib.Variant("b", True)
            if self.agent_ui:
                info["agent_ui"] = GLib.Variant("b", True)
            if self.hosted is not None:
                info["providers"] = GLib.Variant("b", True)
            inv.return_value(GLib.Variant("(ua{sv})", (1, info)))
        elif method == "ListProviders" and self.hosted is not None:
            inv.return_value(GLib.Variant("(a(ss))", (list(self.hosted),)))
        elif method == "OpenProvider" and self.hosted is not None:
            pid = params.unpack()[0]
            self.opened.append(pid)
            if pid not in [h[0] for h in self.hosted]:
                inv.return_dbus_error("org.freedesktop.DBus.Error.UnknownObject", "no such provider")
                return
            ours, theirs = socket.socketpair()
            self.hosted_socks.append((pid, ours))
            threading.Thread(target=self._serve_hosted, args=(pid, ours), daemon=True).start()
            fds = Gio.UnixFDList.new_from_array([theirs.detach()])
            inv.return_value_with_unix_fd_list(GLib.Variant("(h)", (0,)), fds)
        elif method == "Capture" and self.capture == "held":
            self.captures_held.append(inv)  # (kept: dropped, it would be answered)
        elif method == "Capture" and self.capture:
            import fcntl
            fd = os.memfd_create("harness-capture", os.MFD_ALLOW_SEALING)
            os.write(fd, _png_1x1())
            os.lseek(fd, 0, os.SEEK_SET)
            if self.capture == "sealed":
                fcntl.fcntl(fd, fcntl.F_ADD_SEALS, fcntl.F_SEAL_WRITE | fcntl.F_SEAL_SHRINK |
                            fcntl.F_SEAL_GROW | fcntl.F_SEAL_SEAL)
            fds = Gio.UnixFDList.new_from_array([fd])
            inv.return_value_with_unix_fd_list(GLib.Variant("(h)", (0,)), fds)
        else:
            inv.return_dbus_error("org.freedesktop.DBus.Error.NotSupported", "no")

    def _get(self, conn, sender, path, iface, prop):
        if prop == "version":
            return GLib.Variant("u", 1)
        if prop == "Locked":
            return GLib.Variant("b", self.locked)
        if prop == "Away":
            return GLib.Variant("b", self.away)
        if prop == "AssistantsStopped":
            return GLib.Variant("b", self.stopped)
        return GLib.Variant("b", False)

    def answer_question(self, qid, answer):
        """Answers a question left up (answers: [None])."""
        def emit():
            self.conn.emit_signal(None, PATH, IFACE, "Answered",
                                  GLib.Variant("(usa{sv})", (qid, answer, {})))
            return False
        src = GLib.timeout_source_new(10)
        src.set_callback(lambda *_: emit())
        src.attach(self.ctx)

    def confirm_answer(self, qid, yes, closed=None, mute_for=0):
        det = {"closed": GLib.Variant("s", closed)} if closed else {}
        if mute_for:  # ("don't ask again" on a program's card)
            det["mute_until"] = GLib.Variant("x", int(time.time()) + mute_for)

        def emit():
            self.conn.emit_signal(None, PATH, IFACE, "Confirmed",
                                  GLib.Variant("(uba{sv})", (qid, yes, det)))
            return False
        src = GLib.timeout_source_new(50)
        src.set_callback(lambda *_: emit())
        src.attach(self.ctx)

    def set_away(self, away):
        self.away = away

        def emit():
            self.conn.emit_signal(None, PATH, "org.freedesktop.DBus.Properties",
                                  "PropertiesChanged",
                                  GLib.Variant("(sa{sv}as)", (IFACE, {
                                      "Away": GLib.Variant("b", away)}, [])))
            return False
        self.ctx.invoke_full(GLib.PRIORITY_DEFAULT, emit)

    def set_stopped(self, stopped):
        """The stop key, as the compositor does it: AssistantsStopped, then
        Stopped (or Resumed)."""
        self.stopped = stopped

        def emit():
            self.conn.emit_signal(None, PATH, "org.freedesktop.DBus.Properties",
                                  "PropertiesChanged",
                                  GLib.Variant("(sa{sv}as)", (IFACE, {
                                      "AssistantsStopped": GLib.Variant("b", stopped)}, [])))
            self.conn.emit_signal(None, PATH, IFACE, "Stopped" if stopped else "Resumed", None)
            return False
        self.ctx.invoke_full(GLib.PRIORITY_DEFAULT, emit)

    def set_locked(self, locked):
        self.locked = locked

        def emit():
            self.conn.emit_signal(None, PATH, "org.freedesktop.DBus.Properties",
                                  "PropertiesChanged",
                                  GLib.Variant("(sa{sv}as)", (IFACE, {
                                      "Locked": GLib.Variant("b", locked)}, [])))
            return False
        self.ctx.invoke_full(GLib.PRIORITY_DEFAULT, emit)

    # -- the compositor's tools (MCP, stateless) ------------------------
    def _send(self, obj):
        data = (json.dumps(obj) + "\n").encode()
        with self.lock:
            try:
                self.tools_ours.sendall(data)
            except OSError:
                pass

    def _result(self, rid, result):
        result = dict(result, resultType="complete")
        self._send({"jsonrpc": "2.0", "id": rid, "result": result})

    def _tools(self, sock):
        f = sock.makefile("rb")
        for raw in f:
            try:
                msg = json.loads(raw)
            except ValueError:
                continue
            method, rid = msg.get("method"), msg.get("id")
            params = msg.get("params", {})
            if method == "notifications/cancelled":
                self.cancelled.append(params.get("requestId"))
                continue
            if rid is None:
                continue
            if method == "server/discover":
                self._result(rid, {"supportedVersions": ["2026-07-28"],
                                   "capabilities": {"tools": {}}, "ttlMs": 0, "cacheScope": "private"})
            elif method == "subscriptions/listen":
                pass
            elif method == "tools/list":
                tools = [{"name": n, "description": "x", "inputSchema": {"type": "object"}}
                         for n in ("sleep", "echo", "zap", "run")]
                self._result(rid, {"tools": tools, "ttlMs": 0, "cacheScope": "private"})
            elif method == "tools/call":
                name, args = params.get("name"), params.get("arguments", {})
                token = params.get("_meta", {}).get("progressToken")
                self.calls.append((name, args))
                if name == "sleep":
                    threading.Thread(target=self._sleep, args=(rid, args, token), daemon=True).start()
                elif name == "zap" and args.get("fail"):
                    self._send({"jsonrpc": "2.0", "id": rid,
                                "error": {"code": -32000, "message": args["fail"]}})
                elif name == "zap" and args.get("note"):
                    threading.Thread(target=self._note, args=(rid, args, token), daemon=True).start()
                else:
                    self._result(rid, {"content": [{"type": "text", "text": json.dumps(args)}]})
            else:
                self._send({"jsonrpc": "2.0", "id": rid,
                            "error": {"code": -32601, "message": "no"}})

    def _sleep(self, rid, args, token):
        with self.lock:
            self.running += 1
            self.max_running = max(self.max_running, self.running)
        end = time.time() + args.get("ms", 0) / 1000
        every = args.get("progress_ms")
        n = 0
        while time.time() < end:
            step = min(end - time.time(), (every or 50) / 1000)
            time.sleep(max(step, 0))
            if every and token is not None and time.time() < end:
                n += 1
                self._send({"jsonrpc": "2.0", "method": "notifications/progress",
                            "params": {"progressToken": token, "progress": n}})
        with self.lock:
            self.running -= 1
        self._result(rid, {"content": [{"type": "text", "text": "slept"}]})

    def _note(self, rid, args, token):
        if token is not None:
            self._send({"jsonrpc": "2.0", "method": "notifications/progress",
                        "params": {"progressToken": token, "progress": 1, "message": args["note"]}})
        time.sleep(args.get("hold_ms", 0) / 1000)
        self._result(rid, {"content": [{"type": "text", "text": "zapped"}]})

    def _serve_hosted(self, pid, sock):
        def send(obj):
            try:
                sock.sendall((json.dumps(obj) + "\n").encode())
            except OSError:
                pass
        for raw in sock.makefile("rb"):
            try:
                msg = json.loads(raw)
            except ValueError:
                continue
            method, rid = msg.get("method"), msg.get("id")
            params = msg.get("params", {})
            if rid is None:
                continue
            if method == "server/discover":
                result = {"supportedVersions": ["2026-07-28"], "capabilities": {"tools": {}},
                          "ttlMs": 0, "cacheScope": "private"}
            elif method == "tools/list":
                result = {"tools": self.hosted_tools.get(pid, []), "ttlMs": 0, "cacheScope": "private"}
            elif method == "tools/call":
                self.hosted_calls.append((pid, params.get("name"), params.get("arguments", {})))
                result = {"content": [{"type": "text", "text": "ran " + params.get("name", "")}]}
            elif method == "subscriptions/listen":
                continue
            else:
                send({"jsonrpc": "2.0", "id": rid, "error": {"code": -32601, "message": "no"}})
                continue
            send({"jsonrpc": "2.0", "id": rid, "result": dict(result, resultType="complete")})

    def set_hosted(self, hosted):
        """What it hosts changed (a script reloaded): their sockets
        closed, ProvidersChanged sent."""
        self.hosted = hosted
        for _, sock in self.hosted_socks:
            try:
                sock.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
        self.hosted_socks = []

        def emit():
            self.conn.emit_signal(None, PATH, IFACE, "ProvidersChanged", None)
            return False
        src = GLib.idle_source_new()
        src.set_callback(lambda *_: emit())
        src.attach(self.ctx)

    def drop_tools(self):
        """The provider goes away (its socket closed)."""
        try:
            self.tools_ours.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass

    # -- an agent, on the hub's socket ---------------------------------
    def agent(self, token=None, lower=None):
        path = os.path.join(self.run_dir, "agents", "tools", "agent")
        for _ in range(200):
            if os.path.exists(path):
                break
            time.sleep(0.02)
        return Agent(path, token, lower)

    def audit(self):
        path = os.path.join(self.state_dir, "agents", "tools", "audit.log")
        try:
            with open(path) as f:
                return [json.loads(l) for l in f if l.strip()]
        except OSError:
            return []

    def hub_log(self):
        with open(os.path.join(self.work, "hub.log"), errors="replace") as f:
            return f.read()

    def stop(self):
        # As a compositor that ends does: the hub cleans up, and a sanitizer
        # looks for leaks (a signal ends it on the spot).
        if self.hub.poll() is None and self.conn is not None:
            try:
                self.conn.close_sync(None)
                self.hub.wait(timeout=20)
            except (GLib.Error, subprocess.TimeoutExpired):
                pass
        if self.hub.poll() is None:
            self.hub.terminate()
            try:
                self.hub.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.hub.kill()
        self.loop.quit()
        self.log.close()


META = {"io.modelcontextprotocol/protocolVersion": "2026-07-28",
        "io.modelcontextprotocol/clientCapabilities": {}}


def _png_1x1():
    """A valid 1x1 RGBA PNG."""
    import struct
    import zlib

    def chunk(tag, body):
        return struct.pack(">I", len(body)) + tag + body + struct.pack(">I", zlib.crc32(tag + body))
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", 1, 1, 8, 6, 0, 0, 0)) +
            chunk(b"IDAT", zlib.compress(b"\x00\x40\xa0\x40\xff")) + chunk(b"IEND", b""))


class Agent:
    """A stateless agent speaking straight to the hub's socket."""

    def __init__(self, path, token=None, lower=None):
        self.s = socket.socket(socket.AF_UNIX)
        self.s.connect(path)
        self.f = self.s.makefile("rb")
        hs = {"agent-tools": 1, "label": "harness-agent"}
        if token is not None:
            hs["token"] = token
        if lower is not None:
            hs["lower"] = lower
        self.s.sendall((json.dumps(hs) + "\n").encode())
        self.handshake = json.loads(self.f.readline())
        self.messages = []
        self.cond = threading.Condition()
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        for raw in self.f:
            with self.cond:
                self.messages.append(json.loads(raw))
                self.cond.notify_all()

    def send(self, obj):
        self.s.sendall((json.dumps(obj) + "\n").encode())

    def call(self, rid, name, args=None, progress_token=None):
        meta = dict(META)
        if progress_token is not None:
            meta["progressToken"] = progress_token
        self.send({"jsonrpc": "2.0", "id": rid, "method": "tools/call",
                   "params": {"name": name, "arguments": args or {}, "_meta": meta}})

    def cancel(self, rid):
        self.send({"jsonrpc": "2.0", "method": "notifications/cancelled",
                   "params": {"requestId": rid}})

    def offers(self, name, timeout=10):
        """Whether the hub offers tool `name` (asked again until it does: a
        provider's tools come after its process is up, which the hub's
        state calls connected)."""
        end = time.time() + timeout
        while True:
            self._lists = getattr(self, "_lists", 0) + 1
            rid = f"tools-list-{self._lists}"
            self.send({"jsonrpc": "2.0", "id": rid, "method": "tools/list",
                       "params": {"_meta": META}})
            r = self.answer(rid, max(0.1, end - time.time())) or {}
            if any(t.get("name") == name for t in r.get("result", {}).get("tools", [])):
                return True
            if time.time() >= end:
                return False
            time.sleep(0.1)

    def wait(self, pred, timeout=10):
        end = time.time() + timeout
        with self.cond:
            while not pred(self.messages):
                left = end - time.time()
                if left <= 0:
                    return False
                self.cond.wait(left)
        return True

    def answer(self, rid, timeout=10):
        found = []

        def has(msgs):
            found[:] = [m for m in msgs if m.get("id") == rid and "method" not in m]
            return bool(found)
        return found[0] if self.wait(has, timeout) else None

    def close(self):
        # (shut down, not only closed: the reader's file object holds the
        # socket open too)
        try:
            self.s.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        self.s.close()
