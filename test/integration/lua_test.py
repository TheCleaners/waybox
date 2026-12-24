#!/usr/bin/env python3
"""Integration test: Lua scripts (init.lua).

A script that listens to events, binds keys, sets timers, misbehaves on
purpose, and checks its sandbox:
- window.new and window.close arrive (a closed window's handle reads nil);
- desktop.switch arrives, and wb.desktop() says the same desktop;
- a bound key runs with the focused window, whose action works (maximize);
- a one-shot timer fires; a repeating one cancels itself after 3 runs;
- an error is logged with the file and line, and Waybox goes on;
- an endless loop is stopped by the time budget, and after 3 times the
  binding is turned off; Waybox stays responsive;
- the whole standard library is there (io, os, require);
- a Reconfigure loads the scripts afresh;
- wb.spawn runs a command without waiting, and the callback gets its
  output and exit code (a list or a shell string);
- w:set_geometry moves and resizes a window; w:move_to_desktop sends it
  to another desktop.
Skips (77) when Waybox was built without Lua, or without wtype.

The sample scripts (data/scripts) are loaded too, and must load cleanly.

Usage: lua_test.py <waybox> <touch_client> <samples-dir>
"""
import json
import os
import queue
import re
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
import wbtest

SKIP = 77

INIT_LUA = r"""
wb.log("stdlib io=" .. type(io) .. " os.execute=" .. type(os.execute) .. " require=" .. type(require))
wb.on("window.new", function(w, info)
  wb.log("new " .. info.app_id .. " handle=" .. tostring(w.app_id))
end)
wb.on("window.close", function(w, info)
  wb.log("close " .. info.app_id .. " gone=" .. tostring(w.app_id == nil))
end)
wb.on("desktop.switch", function(d)
  local now = wb.desktop()
  wb.log("desktop " .. d .. " (current " .. now.current .. " of " .. now.count .. ")")
end)
wb.bind("W-y", function(w)
  wb.log("bind " .. (w and w.app_id or "none"))
  if w then w:toggle_maximize() end
end)
wb.bind("W-e", function() error("boom") end)
wb.bind("W-l", function() while true do end end)
wb.timer(150, function() wb.log("timer once") end)
wb.spawn({"sh", "-c", "printf 'hi there'; exit 3"}, function(out, code)
  wb.log("spawn list out=[" .. out .. "] code=" .. code)
end)
wb.spawn("echo $((6*7))", function(out, code)
  wb.log("spawn shell out=[" .. out:gsub("%s+$", "") .. "] code=" .. code)
end)
wb.bind("W-g", function(w)
  if w then w:set_geometry{x = 40, y = 60, width = 220, height = 140} end
end)
wb.bind("W-d", function(w)
  if w then w:move_to_desktop(2) end
end)
wb.bind("W-u", function()
  wb.action("GoToDesktop", { to = "next", wrap = false })
end)
local n, id = 0, nil
id = wb.every(50, function()
  n = n + 1
  if n == 3 then wb.cancel(id); wb.log("every done " .. n) end
end)
"""


class Client:
    def __init__(self, argv, env, stdin=False):
        self.proc = subprocess.Popen(argv, env=env, text=True,
                                     stdin=subprocess.PIPE if stdin else subprocess.DEVNULL,
                                     stdout=subprocess.PIPE)
        self.lines = queue.Queue()
        self.seen = []
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        for line in self.proc.stdout:
            self.lines.put(line.strip())

    def drain(self, seconds=0.3):
        end = time.time() + seconds
        while time.time() < end:
            try:
                self.seen.append(self.lines.get(timeout=max(0.01, end - time.time())))
            except queue.Empty:
                break
        return self.seen

    def wait_for(self, want, timeout=5.0):
        end = time.time() + timeout
        while time.time() < end:
            try:
                line = self.lines.get(timeout=max(0.01, end - time.time()))
            except queue.Empty:
                break
            self.seen.append(line)
            if line == want:
                return True
        return False

    def send(self, cmd):
        self.proc.stdin.write(cmd + "\n")
        self.proc.stdin.flush()
        if not self.wait_for("ok"):
            raise RuntimeError(f"the virtual pointer didn't answer {cmd!r}")



def ipc(runtime, display, request):
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as c:
        c.settimeout(5)
        c.connect(os.path.join(runtime, f"waybox-{display}.sock"))
        c.sendall((json.dumps(request) + "\n").encode())
        buf = b""
        while not buf.endswith(b"\n"):
            chunk = c.recv(65536)
            if not chunk:
                break
            buf += chunk
    return json.loads(buf)





def main():
    if len(sys.argv) != 4:
        print(__doc__)
        sys.exit(2)
    waybox, client_bin, samples = sys.argv[1:]
    sample_xml = "".join(f"<script>{os.path.join(samples, n)}</script>"
                         for n in sorted(os.listdir(samples)) if n.endswith(".lua"))
    # Scripts that take their time to load (within the budget): the programs
    # init.lua spawned have ended before Waybox runs its event loop.
    slow = tempfile.mkdtemp(prefix="wbtest-slow-", dir=os.environ["HOME"])
    for i in range(30):
        with open(os.path.join(slow, f"slow{i}.lua"), "w") as f:
            f.write("local t = os.clock() while os.clock() - t < 0.006 do end\n")
        sample_xml += f"<script>{os.path.join(slow, f'slow{i}.lua')}</script>"
    n_samples = sample_xml.count("<script>")
    if shutil.which("wtype") is None:
        print("SKIP: wtype not found", file=sys.stderr)
        sys.exit(SKIP)
    workdir = tempfile.mkdtemp(prefix="waybox-lua-", dir="/tmp")
    cfg = os.path.join(workdir, "config")
    os.makedirs(os.path.join(cfg, "waybox"))
    with open(os.path.join(cfg, "waybox", "rc.xml"), "w") as f:
        f.write("""<?xml version="1.0" encoding="UTF-8"?>
<openbox_config xmlns="http://openbox.org/3.4/rc">
  <desktops><number>2</number></desktops>
  <waybox><ipc enabled="yes"/><scripts budget="20">""" + sample_xml + """</scripts></waybox>
</openbox_config>
""")
    with open(os.path.join(cfg, "waybox", "init.lua"), "w") as f:
        f.write(INIT_LUA)
    runtime = os.path.join(workdir, "run")
    os.makedirs(runtime, 0o700)
    env = dict(os.environ, WLR_BACKENDS="headless", WLR_RENDERER="pixman",
               XDG_RUNTIME_DIR=runtime, WB_RC_XML="", WB_MENU_XML="", XDG_CONFIG_HOME=cfg,
               ASAN_OPTIONS=("detect_leaks=1:" if sys.platform.startswith("linux") else "") + "exitcode=99")
    env.pop("WAYLAND_DISPLAY", None)
    env.pop("DISPLAY", None)
    log_path = os.path.join(workdir, "waybox.log")
    log = open(log_path, "w")
    proc = subprocess.Popen([waybox, "--debug"], env=env, stdout=log,
                            stderr=subprocess.STDOUT)
    wbtest.reap_on_exit(proc)
    sock = None
    for _ in range(50):
        time.sleep(0.1)
        if proc.poll() is not None:
            break
        socks = [n for n in os.listdir(runtime)
                 if n.startswith("wayland-") and not n.endswith(".lock")]
        if socks:
            sock = socks[0]
            break
    if sock is None:
        log.close()
        print("SKIP: headless backend did not bring up a display", file=sys.stderr)
        proc.kill()
        sys.exit(SKIP)
    cenv = dict(env, WAYLAND_DISPLAY=sock)
    failures = []
    clients = []

    def logtext():
        log.flush()
        return open(log_path).read()

    def keys(*args):
        subprocess.run(["wtype", *args], env=cenv, capture_output=True, timeout=10)
        time.sleep(0.3)

    try:
        # Waited for, not slept on: the spawned commands' callbacks and the
        # timers come when they come on a busy machine (CI). Up to 10 s.
        awaited = ("wb-script: spawn list out=", "wb-script: spawn shell out=",
                   "wb-script: timer once", "wb-script: every done 3")
        for _ in range(100):
            time.sleep(0.1)
            text = logtext()
            if "wb-scripts loaded" in text and all(a in text for a in awaited):
                break
        text = logtext()
        if "wb-scripts loaded" not in text:
            print("SKIP: Waybox was built without Lua", file=sys.stderr)
            proc.kill()
            sys.exit(SKIP)
        if f"wb-scripts loaded: {1 + n_samples} file(s)" not in text:
            failures.append(f"not all of init.lua and {n_samples} sample scripts loaded")
        if re.search(r"wb-script \S*\s*\S*" + re.escape(samples), text):
            failures.append("a sample script failed to load")
        if "wb-script: stdlib io=table os.execute=function require=function" not in text:
            failures.append("the whole standard library isn't there")
        if "wb-script: timer once" not in text:
            failures.append("the one-shot timer didn't fire")
        if "wb-script: every done 3" not in text or text.count("every done") != 1:
            failures.append("the repeating timer didn't stop itself after 3 runs")
        if "wb-script: spawn list out=[hi there] code=3" not in text:
            failures.append("wb.spawn (a list) didn't give its output and exit code")
        if "wb-script: spawn shell out=[42] code=0" not in text:
            failures.append("wb.spawn (a shell string) didn't give its output")

        win = Client([client_bin, "no"], cenv)
        clients.append(win)
        if not win.wait_for("configured"):
            raise RuntimeError("the window never showed")
        time.sleep(0.5)
        if "wb-script: new touch-no handle=touch-no" not in logtext():
            failures.append("window.new didn't arrive with a live handle")

        keys("-M", "logo", "-k", "y", "-m", "logo")
        time.sleep(0.3)
        w = [x for x in ipc(runtime, sock, {"request": "get_windows"})["windows"]
             if x.get("app_id") == "touch-no"][0]
        if "wb-script: bind touch-no" not in logtext() or not w["maximized"]:
            failures.append("the bound key didn't run with the focused window, or its "
                            "action didn't work")

        keys("-M", "logo", "-k", "y", "-m", "logo")  # back from maximized
        keys("-M", "logo", "-k", "g", "-m", "logo")
        w = [x for x in ipc(runtime, sock, {"request": "get_windows"})["windows"]
             if x.get("app_id") == "touch-no"][0]
        if (w["x"], w["y"], w["width"], w["height"]) != (40, 60, 220, 140):
            failures.append(f"w:set_geometry didn't place the window: "
                            f"{(w['x'], w['y'], w['width'], w['height'])}")
        keys("-M", "logo", "-k", "d", "-m", "logo")
        w = [x for x in ipc(runtime, sock, {"request": "get_windows"})["windows"]
             if x.get("app_id") == "touch-no"][0]
        if w["desktop"] != 2:
            failures.append(f"w:move_to_desktop didn't send it to desktop 2: {w['desktop']}")
        ipc(runtime, sock, {"request": "action", "action": "SendToDesktop", "to": "1",
                            "follow": False, "window": "app_id:touch-no"})
        ipc(runtime, sock, {"request": "action", "action": "GoToDesktop", "to": "1"})
        time.sleep(0.3)

        keys("-M", "logo", "-k", "e", "-m", "logo")
        if not re.search(r"wb-script error in a key binding: \S*init\.lua:\d+: boom", logtext()):
            failures.append("a script error wasn't logged with its file and line")

        for _ in range(3):
            t0 = time.time()
            keys("-M", "logo", "-k", "l", "-m", "logo")
        text = logtext()
        # (the binding's only: a busy machine may stop a slow script too)
        stopped = len(re.findall(r"error in a key binding: .*took longer than its time budget", text))
        if stopped != 3:
            failures.append(f"the endless loop wasn't stopped by the budget ({stopped} times)")
        if "turned off: it kept running too long" not in text:
            failures.append("the looping binding wasn't turned off")
        r = ipc(runtime, sock, {"request": "get_version"})
        if not r.get("ok"):
            failures.append("Waybox stopped answering after the endless loop")

        r = ipc(runtime, sock, {"request": "action", "action": "GoToDesktop", "to": "2"})
        time.sleep(0.3)
        if "wb-script: desktop 2" not in logtext():
            failures.append("desktop.switch didn't arrive")
        elif "wb-script: desktop 2 (current 2 of 2)" not in logtext():
            failures.append("wb.desktop() doesn't say desktop 2 of 2: "
                            + re.findall(r"wb-script: desktop 2[^\n]*", logtext())[0])
        def current():
            for d in ipc(runtime, sock, {"request": "get_desktops"}).get("desktops", []):
                if d.get("current"):
                    return d["number"]
            return None
        # Options from Lua: no wrap past the last desktop.
        keys("-M", "logo", "-k", "u", "-m", "logo")
        time.sleep(0.3)
        if current() != 2:
            failures.append(f"wb.action's wrap = false wrapped: on desktop {current()}")
        ipc(runtime, sock, {"request": "action", "action": "GoToDesktop", "to": "1"})
        # And from the IPC: a window sent without following it.
        ipc(runtime, sock, {"request": "action", "action": "SendToDesktop", "to": "2",
                            "follow": False, "window": "app_id:touch-no"})
        time.sleep(0.3)
        if current() != 1:
            failures.append(f"the IPC's follow: false followed: on desktop {current()}")

        win.proc.kill()
        win.proc.wait()
        time.sleep(0.5)
        if "wb-script: close touch-no gone=true" not in logtext():
            failures.append("window.close didn't arrive with a handle that reads nil")

        n_loaded = logtext().count("wb-scripts loaded")
        ipc(runtime, sock, {"request": "action", "action": "Reconfigure"})
        time.sleep(0.5)
        if logtext().count("wb-scripts loaded") != n_loaded + 1:
            failures.append("a Reconfigure didn't load the scripts afresh")
    except (RuntimeError, OSError, KeyError, IndexError) as e:
        failures.append(str(e))
    finally:
        for c in clients:
            if c.proc.poll() is None:
                c.proc.kill()
                c.proc.wait()
    proc.send_signal(signal.SIGTERM)
    try:
        proc.wait(timeout=10)
    except subprocess.TimeoutExpired:
        proc.kill()
    log.close()
    contents = open(log_path).read()
    if proc.returncode not in (0, None):
        failures.append(f"waybox exit status {proc.returncode}")
    if any(s in contents for s in ("Sanitizer", "Assertion", "runtime error")):
        failures.append("sanitizer/assert output")
    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        print(f"log: {log_path}", file=sys.stderr)
        return 1
    shutil.rmtree(workdir, ignore_errors=True)
    print("integration lua: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
