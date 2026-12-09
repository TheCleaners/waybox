#!/usr/bin/env python3
"""Integration test: the hub's own capture tool (doc/agent-tools.md, "The
hub's own tools: capture and input"), on a headless Waybox with the real
hub; the distribution's settings set Preset=full, so calls run unasked.

1. tools/list: desktop__capture_window, read-only, from "The desktop";
2. a capture: the window's PNG, its size and its own pixels (the client's
   green), marked untrusted; the compositor's indicator says so
   ("captured"), the window outlined, both gone once the hold is over;
   minimized, captured all the same, the indicator but no outline;
2b. private windows: one by the user's rule, one by its own desktop
   file (X-AgentTools-Sensitive; found by its app id, by StartupWMClass):
   refused, their titles withheld from window_titles; one whose own wish
   the user's rule overrides (<private>no</private>): captured; a file
   named as a reverse-DNS id's last part isn't its (nothing guessed):
   captured;
3. max_size: the image no longer than it on its longer side;
4. no such window: refused, nothing captured;
5. the screen locked: refused (by the hub: the compositor's own refusal
   is agent_compositor's);
6. with a small MaxResult and a window that doesn't compress: asked again
   smaller, then refused as too large for the hub to return;
7. at "safe": not offered.

Skips (exit 77) without a headless display.

Usage: agent_capture_test.py <waybox> <hub> <shim> <activate_client> <lock_client> <source root>
"""
import base64
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import zlib
import wbtest

SKIP = 77
META = {"io.modelcontextprotocol/protocolVersion": "2026-07-28",
        "io.modelcontextprotocol/clientCapabilities": {}}


def start(waybox, hub, root, work, preset, tunables=""):
    run = os.path.join(work, "run")
    os.makedirs(run, 0o700)
    os.makedirs(os.path.join(work, "config", "agents", "tools"))
    with open(os.path.join(work, "config", "agents", "tools", "settings.ini"), "w") as f:
        f.write("[Agent Tools]\nEnabled=true\n")
    sysdir = os.path.join(work, "etc", "agents", "tools")
    os.makedirs(sysdir)
    with open(os.path.join(sysdir, "settings.ini"), "w") as f:
        f.write(f"[Agent Tools]\nPreset={preset}\n" + (f"[Tunables]\n{tunables}\n" if tunables else ""))
    env = dict(os.environ, WLR_BACKENDS="headless", WLR_RENDERER="pixman", XDG_RUNTIME_DIR=run,
               XDG_CONFIG_HOME=os.path.join(work, "config"), XDG_CONFIG_DIRS=os.path.join(work, "etc"),
               XDG_DATA_HOME=os.path.join(work, "data"), XDG_DATA_DIRS=os.path.join(root, "data"),
               WB_RC_XML=os.path.join(work, "rc.xml"), WB_MENU_XML="", WAYBOX_AGENT_HUB=hub)
    with open(os.path.join(work, "rc.xml"), "w") as f:
        f.write('<?xml version="1.0"?>\n<openbox_config xmlns="http://openbox.org/3.4/rc"><applications>'
                '<application class="*"><decor>yes</decor></application>'
                '<application class="wb-private"><private>yes</private></application>'
                '<application class="wb-vendor-ok"><private>no</private></application>'
                '</applications></openbox_config>\n')
    apps = os.path.join(work, "data", "applications")
    os.makedirs(apps)
    for app in ("wb-vendor", "wb-vendor-ok"):
        with open(os.path.join(apps, app + ".desktop"), "w") as f:
            f.write(f"[Desktop Entry]\nType=Application\nName={app}\nExec=true\nX-AgentTools-Sensitive=true\n")
    # (a desktop file named otherwise than the app id: by StartupWMClass;
    # one named as the id's last part: not the app's)
    with open(os.path.join(apps, "some-other-name.desktop"), "w") as f:
        f.write("[Desktop Entry]\nType=Application\nName=Wm\nExec=true\nStartupWMClass=wb-wmclass\n"
                "X-AgentTools-Sensitive=true\n")
    with open(os.path.join(apps, "wblast.desktop"), "w") as f:
        f.write("[Desktop Entry]\nType=Application\nName=Last\nExec=true\nX-AgentTools-Sensitive=true\n")
    for k in ("WAYLAND_DISPLAY", "DISPLAY", "WAYBOX_SOCK", "WAYBOX_PID", "AGENT_TOOLS_SOCKET"):
        env.pop(k, None)
    log_path = os.path.join(work, "waybox.log")
    log = open(log_path, "w")
    proc = subprocess.Popen([waybox, "--debug"], env=env, stdout=log, stderr=subprocess.STDOUT)
    wbtest.reap_on_exit(proc)
    return proc, log, log_path, env, run


def png_info(data):
    """(width, height, the first pixel's RGBA) of an 8-bit PNG, RGBA or (as
    Cairo writes an opaque image) RGB."""
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        return None
    at, w, h, depth, kind, idat = 8, 0, 0, 0, 0, b""
    while at < len(data):
        length, tag = struct.unpack(">I4s", data[at:at + 8])
        body = data[at + 8:at + 8 + length]
        if tag == b"IHDR":
            w, h, depth, kind = struct.unpack(">IIBB", body[:10])
        elif tag == b"IDAT":
            idat += body
        at += 12 + length
    raw = zlib.decompress(idat)
    # (the first row's first pixel is itself whatever its filter: nothing
    # left of it or above it)
    first = None
    if depth == 8 and kind == 6:
        first = tuple(raw[1:5])
    elif depth == 8 and kind == 2:
        first = tuple(raw[1:4]) + (255,)
    return w, h, first


def main():
    waybox, hub, shim, activate_client, lock_client, root = sys.argv[1:7]
    failures = []
    work = tempfile.mkdtemp(prefix="waybox-agentcapture-", dir="/tmp")
    runs = []

    def session(name, preset, tunables=""):
        proc, log, log_path, env, run = start(waybox, hub, root, os.path.join(work, name), preset, tunables)
        runs.append((proc, log))

        def text():
            with open(log_path, errors="replace") as f:
                return f.read()

        def agent(requests):
            lines = [{"jsonrpc": "2.0", "id": i, "method": m, "params": dict(p, _meta=META)}
                     for i, (m, p) in enumerate(requests)]
            r = subprocess.run([shim], env=env, timeout=20, capture_output=True, text=True,
                               input="".join(json.dumps(l) + "\n" for l in lines))
            return {m["id"]: m for m in map(json.loads, r.stdout.splitlines()) if "id" in m}

        sock = None
        for _ in range(100):
            time.sleep(0.05)
            s = [n for n in os.listdir(run) if n.startswith("wayland-") and not n.endswith(".lock")]
            if s:
                sock = s[0]
                break
        return env, sock, text, agent

    def wait_for(pred, timeout=10.0):
        end = time.time() + timeout
        while time.time() < end:
            if pred():
                return True
            time.sleep(0.05)
        return pred()

    def window(agent, app):
        r = agent([("tools/call", {"name": "waybox__list_windows", "arguments": {}})]).get(0, {})
        ws = r.get("result", {}).get("structuredContent", {}).get("windows", [])
        return next((w["id"] for w in ws if w["app_id"] == app), None)

    def capture(agent, args):
        return agent([("tools/call", {"name": "desktop__capture_window", "arguments": args})]).get(0, {})

    def image(r):
        for c in r.get("result", {}).get("content", []):
            if c.get("type") == "image" and c.get("mimeType") == "image/png":
                return png_info(base64.b64decode(c["data"]))
        return None

    procs = []
    try:
        env, sock, text, agent = session("full", "full")
        if sock is None:
            print("SKIP: headless backend did not bring up a display", file=sys.stderr)
            return SKIP
        wait_for(lambda: "org.waybox.Waybox: 16 tools" in text())
        win = subprocess.Popen([activate_client, "wb-capture"], env=dict(env, WAYLAND_DISPLAY=sock),
                               stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        procs.append(win)
        win.stdout.readline()
        wid = window(agent, "wb-capture")
        if wid is None:
            failures.append("the test window isn't listed")
            return 1
        # 1
        listed = agent([("tools/list", {})]).get(0, {}).get("result", {}).get("tools", [])
        tool = next((t for t in listed if t["name"] == "desktop__capture_window"), None)
        if tool is None or tool.get("annotations", {}).get("readOnlyHint") is not True or \
                "window" not in tool.get("inputSchema", {}).get("required", []):
            failures.append(f"capture_window listed: {tool}")
        # 2
        r = capture(agent, {"window": wid})
        info = image(r)
        if info != (300, 200, (0x40, 0xa0, 0x40, 0xff)):
            failures.append(f"the capture: {info} {str(r)[:300]}")
        if r.get("result", {}).get("_meta", {}).get("org.freedesktop.agent/untrusted") is not True:
            failures.append(f"a capture not marked untrusted: {r.get('result', {}).get('_meta')}")
        if not wait_for(lambda: "wb-indicator captured" in text(), 5):
            failures.append("the indicator didn't show the capture")
        if f"wb-capture-outline {wid}" not in text():
            failures.append("the captured window wasn't outlined")
        if not wait_for(lambda: text().rfind("wb-indicator hidden") > text().rfind("wb-indicator captured"), 8):
            failures.append("the indicator kept showing the capture")
        if not wait_for(lambda: text().rfind("wb-cycle-outline hidden") > text().rfind("wb-capture-outline"), 3):
            failures.append("the outline outlived the hold")
        agent([("tools/call", {"name": "waybox__set_window_state",
                               "arguments": {"window": wid, "state": "minimized", "on": True}})])
        outlined = text().count("wb-capture-outline")
        if image(capture(agent, {"window": wid})) is None or text().count("wb-capture-outline") != outlined:
            failures.append("a minimized window: not captured, or outlined")
        agent([("tools/call", {"name": "waybox__focus_window", "arguments": {"window": wid}})])
        # 2b
        ids = {}
        for app in ("wb-private", "wb-vendor", "wb-vendor-ok", "wb-wmclass", "org.example.wblast"):
            w = subprocess.Popen([activate_client, app], env=dict(env, WAYLAND_DISPLAY=sock),
                                 stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
            procs.append(w)
            w.stdout.readline()
            ids[app] = window(agent, app)
        for app in ("wb-private", "wb-vendor", "wb-wmclass"):
            r = capture(agent, {"window": ids[app]})
            if image(r) is not None or "private window" not in json.dumps(r):
                failures.append(f"{app}: captured, or not refused as private: {str(r)[:300]}")
        if image(capture(agent, {"window": ids["org.example.wblast"]})) is None:
            failures.append("a desktop file named as the id's last part was taken for the app's")
        if image(capture(agent, {"window": ids["wb-vendor-ok"]})) is None:
            failures.append("the user's <private>no</private> didn't override the app's own wish")
        r = agent([("tools/call", {"name": "waybox__window_titles", "arguments": {}})]).get(0, {})
        titles = {w["id"]: w for w in r.get("result", {}).get("structuredContent", {}).get("windows", [])}
        if titles.get(ids["wb-private"], {}).get("private") is not True or \
                titles.get(ids["wb-private"], {}).get("title") is not None or \
                titles.get(ids["wb-vendor-ok"], {}).get("private"):
            failures.append(f"window_titles and private windows: {titles}")
        # 3
        info = image(capture(agent, {"window": wid, "max_size": 100}))
        if info is None or max(info[0], info[1]) != 100:
            failures.append(f"max_size 100: {info}")
        # 4
        r = capture(agent, {"window": "not-a-window"})
        if image(r) is not None or "no such window" not in json.dumps(r):
            failures.append(f"no such window: {r}")
        # 5
        locker = subprocess.Popen([lock_client], env=dict(env, WAYLAND_DISPLAY=sock),
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=subprocess.DEVNULL, text=True)
        procs.append(locker)
        # (the hub refuses while locked before asking the compositor; the
        # compositor's own refusal is agent_compositor's)
        if not wait_for(lambda: "changed Locked=true" in text(), 5):
            failures.append("the screen didn't lock")
        else:
            r = capture(agent, {"window": wid})
            if image(r) is not None or "locked" not in json.dumps(r):
                failures.append(f"locked: {str(r)[:300]}")
        locker.kill()
        # 6
        env6, sock6, text6, agent6 = session("small", "full", "MaxResult=16 KiB")
        wait_for(lambda: "org.waybox.Waybox: 16 tools" in text6())
        noisy = subprocess.Popen([activate_client, "wb-noise", "noise"], env=dict(env6, WAYLAND_DISPLAY=sock6),
                                 stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        procs.append(noisy)
        noisy.stdout.readline()
        nid = window(agent6, "wb-noise")
        r = capture(agent6, {"window": nid})
        tries = [l for l in text6().splitlines() if "wb-capture " + str(nid) in l]
        if image(r) is not None or "MaxResult" not in json.dumps(r) or len(tries) < 2:
            failures.append(f"past MaxResult: {len(tries)} tries, {str(r)[:300]}")
        # 7
        env7, sock7, text7, agent7 = session("safe", "safe")
        wait_for(lambda: "org.waybox.Waybox: 16 tools" in text7())
        names = [t["name"] for t in agent7([("tools/list", {})]).get(0, {}).get("result", {}).get("tools", [])]
        if not names or "desktop__capture_window" in names:
            failures.append(f"at safe: {names}")
    finally:
        for p in procs:
            if p.poll() is None:
                p.kill()
        for proc, log in runs:
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    proc.kill()
            log.close()
    if failures:
        for f in failures:
            print("FAIL:", f, file=sys.stderr)
        for name in ("full", "small", "safe"):
            p = os.path.join(work, name, "waybox.log")
            if os.path.exists(p):
                print(f"--- {name}", open(p, errors="replace").read()[-2500:], file=sys.stderr)
        shutil.rmtree(work, ignore_errors=True)
        return 1
    shutil.rmtree(work, ignore_errors=True)
    print("ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
