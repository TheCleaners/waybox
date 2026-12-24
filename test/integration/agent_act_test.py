#!/usr/bin/env python3
"""Integration test: the compositor's act and destroy tools, through the
hub, on a headless Waybox with windows open (doc/agent-tools.md, "A
compositor's own tools").

The distribution's settings set Preset=full, so they run without
questions (asking is agent_questions' and agent_ask's).
1. focus_window: the window focused;
2. move_window, resize_window: its geometry;
3. set_window_state: maximized on and off, minimized on, then focused
   back; fullscreen on and off;
4. send_to_desktop: on desktop 2, the user's view still on 1;
   switch_desktop: the view on 2;
5. typed arguments: a string for x, an unknown state, no such window,
   no such desktop: refused, nothing done;
5b. whether windows answer: list_windows' answers null until checked,
   then true with how long ago; check_window: true at once; a client
   that hangs: false after the ping's timeout, true once it's back; an
   unknown window refused;
5c. X11 windows (with Xwayland and python-xlib): one that takes pings
   (_NET_WM_PING) answers true, and false while it hangs; one that takes
   none: null, and check_window says it can't be checked;
6. close_window: the window asked to close (the client says so);
6b. the focus guard (with wtype, a key pressed just before): focus_window
   marks the window urgent and raises it instead of focusing it;
   switch_desktop and minimizing or sending away the focused window are
   refused; once the user pauses, focus_window focuses;
6c. kill_window: force refused before a first call; a program asked to
   end goes (SIGTERM); one that ignores it stays, then goes with force
   (SIGKILL); an X11 window refused;
7. at "trusted": close_window offered, marked as asked about; kill_window's
   question names what it takes with it (the program, its windows); at
   "safe": none of these offered.

Usage: agent_act_test.py <waybox> <hub> <shim> <activate_client> <source root>
"""
import json
import re
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import wbtest

SKIP = 77
META = {"io.modelcontextprotocol/protocolVersion": "2026-07-28",
        "io.modelcontextprotocol/clientCapabilities": {}}


def start(waybox, hub, root, work, preset):
    run = os.path.join(work, "run")
    os.makedirs(run, 0o700)
    os.makedirs(os.path.join(work, "config", "agents", "tools"))
    with open(os.path.join(work, "config", "agents", "tools", "settings.ini"), "w") as f:
        f.write("[Agent Tools]\nEnabled=true\n")
    sysdir = os.path.join(work, "etc", "agents", "tools")
    os.makedirs(sysdir)
    with open(os.path.join(sysdir, "settings.ini"), "w") as f:
        f.write(f"[Agent Tools]\nPreset={preset}\n")
    env = dict(os.environ, WLR_BACKENDS="headless", WLR_RENDERER="pixman", XDG_RUNTIME_DIR=run,
               XDG_CONFIG_HOME=os.path.join(work, "config"), XDG_CONFIG_DIRS=os.path.join(work, "etc"),
               XDG_DATA_HOME=os.path.join(work, "data"), XDG_DATA_DIRS=os.path.join(root, "data"),
               WB_RC_XML="", WB_MENU_XML="", WAYBOX_AGENT_HUB=hub)
    for k in ("WAYLAND_DISPLAY", "DISPLAY", "WAYBOX_SOCK", "WAYBOX_PID", "AGENT_TOOLS_SOCKET"):
        env.pop(k, None)
    log_path = os.path.join(work, "waybox.log")
    log = open(log_path, "w")
    proc = subprocess.Popen([waybox, "--debug"], env=env, stdout=log, stderr=subprocess.STDOUT)
    wbtest.reap_on_exit(proc)
    return proc, log, log_path, env, run


def main():
    waybox, hub, shim, activate_client, root = sys.argv[1:6]
    failures = []
    work = tempfile.mkdtemp(prefix="waybox-agentact-", dir="/tmp")
    proc, log, log_path, env, run = start(waybox, hub, root, os.path.join(work, "full"), "full")
    procs = []
    extra = []

    def text(path=None):
        with open(path or log_path, errors="replace") as f:
            return f.read()

    def wait_for(pred, timeout=10.0):
        end = time.time() + timeout
        while time.time() < end:
            if pred():
                return True
            time.sleep(0.05)
        return pred()

    def agent(requests, e=None):
        lines = [{"jsonrpc": "2.0", "id": i, "method": m, "params": dict(p, _meta=META)}
                 for i, (m, p) in enumerate(requests)]
        r = subprocess.run([shim], env=e or env, timeout=20, capture_output=True, text=True,
                           input="".join(json.dumps(l) + "\n" for l in lines))
        return {m["id"]: m for m in map(json.loads, r.stdout.splitlines()) if "id" in m}

    def call(name, args, e=None):
        return agent([("tools/call", {"name": name, "arguments": args})], e).get(0, {})

    def windows():
        r = call("waybox__list_windows", {}).get("result", {})
        return {w["id"]: w for w in r.get("structuredContent", {}).get("windows", [])}

    def ok(r):
        return "result" in r and not r["result"].get("isError")

    try:
        sock = None
        for _ in range(100):
            time.sleep(0.05)
            s = [n for n in os.listdir(run) if n.startswith("wayland-") and not n.endswith(".lock")]
            if s:
                sock = s[0]
                break
        if sock is None:
            print("SKIP: headless backend did not bring up a display", file=sys.stderr)
            return SKIP
        if not wait_for(lambda: "org.waybox.Waybox: 19 tools" in text()):
            failures.append("the hub didn't take the compositor's 19 tools")
        clients = {}
        for app in ("wb-act-a", "wb-act-b"):
            w = subprocess.Popen([activate_client, app], env=dict(env, WAYLAND_DISPLAY=sock),
                                 stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
            procs.append(w)
            clients[app] = w
            w.stdout.readline()
        ws = windows()
        by_app = {w["app_id"]: i for i, w in ws.items()}
        a, b = by_app.get("wb-act-a"), by_app.get("wb-act-b")
        if not a or not b:
            failures.append(f"the test windows: {ws}")
            return 1
        # 1
        r = call("waybox__focus_window", {"window": a})
        if not ok(r) or not windows()[a]["focused"]:
            failures.append(f"focus_window: {r}")
        # 2
        r = call("waybox__move_window", {"window": a, "x": 120, "y": 80})
        w = windows()[a]
        if not ok(r) or (w["x"], w["y"]) != (120, 80):
            failures.append(f"move_window: {w}")
        r = call("waybox__resize_window", {"window": a, "width": 400, "height": 300})
        w = windows()[a]
        if not ok(r) or (w["width"], w["height"]) != (400, 300):
            failures.append(f"resize_window: {w}")
        # 3
        for state, key in (("maximized", "maximized"), ("fullscreen", "fullscreen")):
            call("waybox__set_window_state", {"window": a, "state": state, "on": True})
            on = windows()[a][key]
            call("waybox__set_window_state", {"window": a, "state": state, "on": False})
            off = windows()[a][key]
            if on is not True or off is not False:
                failures.append(f"{state}: on {on}, off {off}")
        call("waybox__set_window_state", {"window": a, "state": "minimized", "on": True})
        mini = windows()[a]["minimized"]
        call("waybox__focus_window", {"window": a})
        if mini is not True or windows()[a]["minimized"] is not False:
            failures.append("minimized on, then focused back")
        # 4
        r = call("waybox__send_to_desktop", {"window": b, "desktop": 2})
        d = call("waybox__list_desktops", {}).get("result", {}).get("structuredContent", {})
        current = [x["number"] for x in d.get("desktops", []) if x["current"]]
        if not ok(r) or windows()[b]["desktop"] != 2 or current != [1]:
            failures.append(f"send_to_desktop: {windows()[b]}, current {current}")
        r = call("waybox__switch_desktop", {"desktop": 2})
        if not ok(r) or r["result"]["structuredContent"].get("desktop") != 2:
            failures.append(f"switch_desktop: {r}")
        call("waybox__switch_desktop", {"desktop": 1})
        # (on another desktop: geometry refused honestly; state still set)
        r = call("waybox__move_window", {"window": b, "x": 10, "y": 10})
        if r.get("result", {}).get("isError") is not True or "isn't on the desktop" not in str(r):
            failures.append(f"moving a window on another desktop: {r}")
        call("waybox__set_window_state", {"window": b, "state": "maximized", "on": True})
        if windows()[b]["maximized"] is not True:
            failures.append("maximizing a window on another desktop")
        call("waybox__set_window_state", {"window": b, "state": "maximized", "on": False})
        # 5
        before = windows()[a]
        for name, args, kind in (
                ("waybox__move_window", {"window": a, "x": "120", "y": 0}, "error"),
                ("waybox__move_window", {"window": a, "x": 1e100, "y": 0}, "error"),
                ("waybox__resize_window", {"window": a, "width": 2.5, "height": 100}, "error"),
                ("waybox__switch_desktop", {"desktop": -1e300}, "error"),
                ("waybox__set_window_state", {"window": a, "state": "sideways", "on": True}, "error"),
                ("waybox__move_window", {"window": a}, "error"),
                ("waybox__focus_window", {"window": "nope"}, "isError"),
                ("waybox__send_to_desktop", {"window": a, "desktop": 99}, "isError")):
            r = call(name, args)
            refused = ("error" in r) if kind == "error" else r.get("result", {}).get("isError") is True
            if not refused:
                failures.append(f"{name} {args}: not refused: {r}")
        after = windows()[a]
        if (after["x"], after["y"], after["desktop"]) != (before["x"], before["y"], before["desktop"]):
            failures.append("a refused call changed the window")
        # 5b
        if windows()[a].get("answers") is not None and "answers_checked_s" not in windows()[a]:
            failures.append(f"answers without a check: {windows()[a]}")
        if not wait_for(lambda: windows()[a].get("answers") is True and
                        "answers_checked_s" in windows()[a], 3):
            failures.append(f"list_windows didn't check: {windows()[a]}")
        r = call("waybox__check_window", {"window": a})
        res = r.get("result", {}).get("structuredContent", {})
        if not ok(r) or res.get("answers") is not True or res.get("ms", 9999) > 1500:
            failures.append(f"check_window, answering: {r}")
        hung = clients["wb-act-b"]
        hung.stdin.write("hang 4500\n")
        hung.stdin.flush()
        hung.stdout.readline()  # hanging
        t0 = time.time()
        r = call("waybox__check_window", {"window": b})
        res = r.get("result", {}).get("structuredContent", {})
        if not ok(r) or res.get("answers") is not False or not 2.0 < time.time() - t0 < 4.5:
            failures.append(f"check_window, hung: {r} after {time.time() - t0:.1f} s")
        if windows()[b].get("answers") is not False:
            failures.append(f"list_windows after a hang: {windows()[b]}")
        hung.stdout.readline()  # back
        r = call("waybox__check_window", {"window": b})
        if r.get("result", {}).get("structuredContent", {}).get("answers") is not True:
            failures.append(f"check_window, back: {r}")
        r = call("waybox__check_window", {"window": "nope"})
        if r.get("result", {}).get("isError") is not True:
            failures.append(f"check_window, no such window: {r}")
        # 5c
        m = re.search(r"Xwayland on DISPLAY=(:\d+)", text())
        x11 = None
        if m and shutil.which("Xwayland"):
            try:
                import Xlib  # noqa: F401
                x11 = subprocess.Popen(
                    [sys.executable, os.path.join(os.path.dirname(__file__), "x11_client.py")],
                    env=dict(env, DISPLAY=m.group(1)), stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                    text=True)
                procs.append(x11)
            except ImportError:
                pass
        if x11 is not None:
            x11.stdin.write("pingable wb-x-ping 200 150 00ff00\nwindow wb-x-plain 200 150 0000ff\n")
            x11.stdin.flush()
            x11.stdout.readline()
            x11.stdout.readline()
            if not wait_for(lambda: {"wb-x-ping", "wb-x-plain"} <= {w["app_id"] for w in windows().values()}, 10):
                failures.append("the X11 windows didn't show")
            else:
                ids = {w["app_id"]: i for i, w in windows().items()}
                xp, xn = ids["wb-x-ping"], ids["wb-x-plain"]
                # (asked again if it was too slow: a loaded, sanitized run)
                for _ in range(5):
                    r = call("waybox__check_window", {"window": xp})
                    if r.get("result", {}).get("structuredContent", {}).get("answers") is True:
                        break
                else:
                    failures.append(f"check_window, an X11 window that answers: {r}")
                r = call("waybox__check_window", {"window": xn})
                if r.get("result", {}).get("isError") is not True or "takes no ping" not in str(r):
                    failures.append(f"check_window, an X11 window that takes no ping: {r}")
                if windows()[xn].get("answers") is not None:
                    failures.append(f"list_windows, an X11 window that takes no ping: {windows()[xn]}")
                x11.stdin.write("hang 4500\n")
                x11.stdin.flush()
                x11.stdout.readline()  # hanging
                t0 = time.time()
                r = call("waybox__check_window", {"window": xp})
                if r.get("result", {}).get("structuredContent", {}).get("answers") is not False or \
                        time.time() - t0 > 4.5:
                    failures.append(f"check_window, a hung X11 window: {r} after {time.time() - t0:.1f} s")
                x11.stdout.readline()  # back
                time.sleep(0.2)
                r = call("waybox__check_window", {"window": xp})
                if r.get("result", {}).get("structuredContent", {}).get("answers") is not True:
                    failures.append(f"check_window, an X11 window back: {r}")
                r = call("waybox__kill_window", {"window": xp})
                if r.get("result", {}).get("isError") is not True or "X11" not in str(r) or \
                        x11.poll() is not None:
                    failures.append(f"kill_window, an X11 window: {r}")
            x11.stdin.close()
            x11.wait(timeout=10)
        # 6b (keys from a virtual keyboard count as typing too)
        if shutil.which("wtype"):
            wenv = dict(env, WAYLAND_DISPLAY=sock)
            call("waybox__focus_window", {"window": a})
            time.sleep(1.7)
            subprocess.run(["wtype", "-k", "Shift_L"], env=wenv, capture_output=True, timeout=10)
            r = call("waybox__focus_window", {"window": b})
            w = windows()
            if not ok(r) or "held" not in r["result"].get("structuredContent", {}) or \
                    w[b]["focused"] or not w[b]["urgent"] or not w[a]["focused"]:
                failures.append(f"focus while typing: {r}, b {w[b]}, a focused {w[a]['focused']}")
            for name, args in (("waybox__switch_desktop", {"desktop": 2}),
                               ("waybox__set_window_state", {"window": a, "state": "minimized", "on": True}),
                               ("waybox__send_to_desktop", {"window": a, "desktop": 2})):
                subprocess.run(["wtype", "-k", "Shift_L"], env=wenv, capture_output=True, timeout=10)
                r = call(name, args)
                if r.get("result", {}).get("isError") is not True or "typing" not in str(r):
                    failures.append(f"{name} while typing: {r}")
            w = windows()
            if not w[a]["focused"] or w[a]["desktop"] != 1 or w[a]["minimized"]:
                failures.append(f"a refused call changed the focused window: {w[a]}")
            time.sleep(1.7)
            r = call("waybox__focus_window", {"window": b})
            if not ok(r) or not windows()[b]["focused"]:
                failures.append(f"focus once the user paused: {r}")
        # 6
        # (a close is a request: the client says it got one)
        r = call("waybox__close_window", {"window": b})
        # (bounded: a client that never hears of it mustn't hang the test)
        import select
        ready, _, _ = select.select([clients["wb-act-b"].stdout], [], [], 5)
        line = clients["wb-act-b"].stdout.readline().strip() if ready else ""
        if not ok(r) or line != "close requested":
            failures.append(f"close_window: {r}, the client said {line!r}")
        # 6c
        def spawn(app):
            w = subprocess.Popen([activate_client, app], env=dict(env, WAYLAND_DISPLAY=sock),
                                 stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
            procs.append(w)
            w.stdout.readline()
            wait_for(lambda: app in {x["app_id"] for x in windows().values()}, 5)
            return w, {x["app_id"]: i for i, x in windows().items()}.get(app)
        k1, k1id = spawn("wb-kill-1")
        r = call("waybox__kill_window", {"window": k1id, "force": True})
        if r.get("result", {}).get("isError") is not True or k1.poll() is not None:
            failures.append(f"force before a first call: {r}")
        r = call("waybox__kill_window", {"window": k1id})
        res = r.get("result", {}).get("structuredContent", {})
        if not ok(r) or res.get("signal") != "SIGTERM" or res.get("windows") != [k1id] or \
                not wait_for(lambda: k1.poll() is not None, 5):
            failures.append(f"kill_window, SIGTERM: {r}, still running: {k1.poll() is None}")
        k2, k2id = spawn("wb-kill-2")
        k2.stdin.write("ignore-term\n")
        k2.stdin.flush()
        k2.stdout.readline()
        call("waybox__kill_window", {"window": k2id})
        time.sleep(0.5)
        alive = k2.poll() is None
        r = call("waybox__kill_window", {"window": k2id, "force": True})
        if not alive or r.get("result", {}).get("structuredContent", {}).get("signal") != "SIGKILL" or \
                not wait_for(lambda: k2.poll() is not None, 5):
            failures.append(f"kill_window, force: alive after TERM {alive}, {r}")
        proc.send_signal(signal.SIGTERM)
        proc.wait(timeout=15)
        log.close()
        # 7
        for preset, want_close, want_marked in (("trusted", True, True), ("safe", False, False)):
            pw = os.path.join(work, preset)
            extra.append(pw)
            p2, l2, lp2, e2, run2 = start(waybox, hub, root, pw, preset)
            wait_for(lambda: "org.waybox.Waybox: 19 tools" in text(lp2))
            tools = {t["name"]: t for t in agent([("tools/list", {})], e2).get(0, {})
                     .get("result", {}).get("tools", [])}
            close = tools.get("waybox__close_window")
            if (close is not None) != want_close or \
                    (close is not None and (close.get("_meta", {}).get("org.freedesktop.agent/asks") is True)
                     != want_marked):
                failures.append(f"{preset}: close_window {close}")
            if preset == "safe" and any(n in tools for n in ("waybox__move_window", "waybox__focus_window")):
                failures.append(f"safe offers act tools: {sorted(tools)}")
            if preset == "trusted":
                # (asked: the card's line seen in the log; the agent leaves)
                s2 = next((n for n in os.listdir(run2) if n.startswith("wayland-") and not n.endswith(".lock")), None)
                kc = subprocess.Popen([activate_client, "wb-kill-3"], env=dict(e2, WAYLAND_DISPLAY=s2),
                                      stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
                procs.append(kc)
                kc.stdout.readline()
                ws2 = agent([("tools/call", {"name": "waybox__list_windows", "arguments": {}})], e2)
                kid = next((w["id"] for w in ws2.get(0, {}).get("result", {}).get("structuredContent", {})
                            .get("windows", []) if w["app_id"] == "wb-kill-3"), None)
                shim2 = subprocess.Popen([shim], env=e2, stdin=subprocess.PIPE, stdout=subprocess.DEVNULL,
                                         text=True)
                procs.append(shim2)
                shim2.stdin.write(json.dumps({"jsonrpc": "2.0", "id": 1, "method": "tools/call", "params": {
                    "name": "waybox__kill_window", "arguments": {"window": kid}, "_meta": META}}) + "\n")
                shim2.stdin.flush()
                if not wait_for(lambda: re.search(r"wb-ask consequence \d+ It ends that window's program "
                                                  r"\(process \d+\)", text(lp2)), 5):
                    failures.append("kill_window's question didn't name what it ends")
                shim2.kill()
                if kc.poll() is not None:
                    failures.append("kill_window ran without its question answered")
            p2.send_signal(signal.SIGTERM)
            p2.wait(timeout=15)
            l2.close()
    finally:
        for p in procs:
            if p.poll() is None:
                p.kill()
        if proc.poll() is None:
            proc.kill()
        if not log.closed:
            log.close()
    if failures:
        for f in failures:
            print("FAIL:", f, file=sys.stderr)
        print(text()[-2500:], file=sys.stderr)
        shutil.rmtree(work, ignore_errors=True)
        return 1
    shutil.rmtree(work, ignore_errors=True)
    print("ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
