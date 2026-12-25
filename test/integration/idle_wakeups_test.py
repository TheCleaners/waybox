#!/usr/bin/env python3
"""Integration test: little is woken for nothing.

1. A window whose program hangs: marked not responding promptly, then
   while it stays so Waybox's main thread wakes a few times a second at
   most (it polled for the answer every 40 ms); answering again, it's
   noticed within the next pings.
2. wbconf (when built) left open behind another window: its timer rests
   (it woke every 400 ms); focused again, it runs.

Skips (exit 77) without a headless display.

Usage: idle_wakeups_test.py <waybox> <activate_client> [<wbconf> <schema-dir>]
"""
import json
import os
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
import wbtest

SKIP = 77
SECONDS = 5


def wakeups(pid):
    """The main thread's: the times it slept."""
    with open(f"/proc/{pid}/task/{pid}/status") as f:
        return int(f.read().split("\nvoluntary_ctxt_switches:\t")[1].split("\n")[0])


def rate(pid):
    before, start = wakeups(pid), time.monotonic()
    time.sleep(SECONDS)
    return (wakeups(pid) - before) / (time.monotonic() - start)


def main():
    if len(sys.argv) not in (3, 5):
        print(__doc__)
        sys.exit(2)
    if not sys.platform.startswith("linux"):
        print("SKIP: counts wakeups in /proc", file=sys.stderr)
        return SKIP
    work = tempfile.mkdtemp(prefix="waybox-idlewake-", dir="/tmp")
    try:
        return run(work, *sys.argv[1:])
    finally:
        shutil.rmtree(work, ignore_errors=True)


def run(work, waybox, client, wbconf=None, schema=None):
    cfg = os.path.join(work, "config")
    runtime = os.path.join(work, "run")
    os.makedirs(os.path.join(cfg, "waybox"))
    os.makedirs(runtime, 0o700)
    with open(os.path.join(cfg, "waybox", "rc.xml"), "w") as f:
        f.write('<openbox_config xmlns="http://openbox.org/3.4/rc"><waybox><ipc enabled="yes"/>'
                '</waybox></openbox_config>')
    env = dict(os.environ, WLR_BACKENDS="headless", WLR_RENDERER="pixman",
               XDG_RUNTIME_DIR=runtime, XDG_CONFIG_HOME=cfg, WB_RC_XML="", WB_MENU_XML="",
               ASAN_OPTIONS="detect_leaks=0:exitcode=99")
    for k in ("WAYLAND_DISPLAY", "DISPLAY", "WAYBOX_SOCK", "WAYBOX_PID"):
        env.pop(k, None)
    log_path = os.path.join(work, "waybox.log")
    log = open(log_path, "w")
    proc = wbtest.reap_on_exit(subprocess.Popen([waybox, "--debug"], env=env, stdout=log,
                                                stderr=subprocess.STDOUT))
    failures = []

    def text():
        with open(log_path, errors="replace") as f:
            return f.read()

    def socket_name():
        return next((n for n in os.listdir(runtime)
                     if n.startswith("wayland-") and not n.endswith(".lock")
                     and os.path.exists(os.path.join(runtime, f"waybox-{n}.sock"))), None)

    def wait_for(check, timeout):
        end = time.monotonic() + timeout
        while time.monotonic() < end and proc.poll() is None:
            if check():
                return True
            time.sleep(0.02)
        return False

    if not wait_for(socket_name, 15):
        proc.kill()
        log.close()
        print("SKIP: headless backend did not bring up a display", file=sys.stderr)
        return SKIP
    sock = socket_name()
    cenv = dict(env, WAYLAND_DISPLAY=sock)

    def ipc(**request):
        with socket.socket(socket.AF_UNIX) as c:
            c.settimeout(30)
            c.connect(os.path.join(runtime, f"waybox-{sock}.sock"))
            c.sendall((json.dumps(request) + "\n").encode())
            buf = b""
            while not buf.endswith(b"\n"):
                part = c.recv(65536)
                if not part:
                    break
                buf += part
        return json.loads(buf)

    def window(app_id):
        p = wbtest.reap_on_exit(subprocess.Popen([client, app_id], env=cenv,
                                                 stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                                 text=True))
        if p.stdout.readline().strip() != "configured":
            failures.append(f"{app_id} didn't show")
        time.sleep(0.5)
        return p

    def focus(app_id):
        ipc(request="action", action="Focus", window=f"app_id:{app_id}")

    try:
        # 1. Hung.
        other = window("other")
        hung = window("hung")
        focus("other")
        os.kill(hung.pid, signal.SIGSTOP)
        focus("hung")
        if not wait_for(lambda: "wb-not-responding hung" in text(), 6):
            failures.append("the hung window wasn't marked")
        focus("other")
        time.sleep(0.5)
        r = rate(proc.pid)
        print(f"a window not responding: {r:.1f} wakeups a second")
        if r > 8:
            failures.append(f"a window not responding wakes Waybox {r:.1f} times a second")
        os.kill(hung.pid, signal.SIGCONT)
        if not wait_for(lambda: "wb-responding hung" in text(), 8):
            failures.append("the window answering again wasn't noticed")
        for p in (other, hung):
            p.kill()
            p.wait()

        # 2. wbconf.
        if wbconf is not None:
            before = text().count("Keyboard focus is now on surface")
            app = wbtest.reap_on_exit(subprocess.Popen(
                [wbconf], env=dict(cenv, GDK_BACKEND="wayland", GSK_RENDERER="cairo",
                                   DBUS_SESSION_BUS_ADDRESS="disabled:", GSETTINGS_BACKEND="memory",
                                   GTK_A11Y="none", NO_AT_BRIDGE="1", WBCONF_SCHEMA_DIR=schema,
                                   WAYBOX_PID=str(proc.pid)),
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
            if not wait_for(lambda: text().count("Keyboard focus is now on surface") > before, 40):
                failures.append("wbconf's window didn't come")
            time.sleep(4)  # (its idle work done)
            here = rate(app.pid)
            window("front")
            focus("front")
            time.sleep(1.5)
            behind = rate(app.pid)
            focus([w["app_id"] for w in ipc(request="get_windows")["windows"]
                   if w["app_id"] != "front"][0])
            time.sleep(0.5)
            again = rate(app.pid)
            print(f"wbconf: {here:.1f} wakeups a second with the focus, {behind:.1f} without, "
                  f"{again:.1f} with it again")
            if behind > 1:
                failures.append(f"wbconf behind another window wakes {behind:.1f} times a second")
            if here < 1.5 or again < 1.5:
                failures.append(f"wbconf with the focus doesn't look at its changes: {here:.1f}, "
                                f"then {again:.1f} wakeups a second")
            app.terminate()
            app.wait(timeout=20)
        if proc.poll() is not None:
            failures.append(f"waybox exited ({proc.returncode})")
    except (OSError, ValueError, IndexError, subprocess.TimeoutExpired) as e:
        failures.append(f"{type(e).__name__}: {e}")
    finally:
        if proc.poll() is None:
            proc.send_signal(signal.SIGTERM)
        try:
            proc.wait(timeout=20)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
            failures.append("waybox did not exit on SIGTERM")
        log.close()
    t = text()
    if any(s in t for s in ("Sanitizer", "Assertion", "runtime error")):
        failures.append("sanitizer/assert output")
    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        sys.stderr.write(t[-3000:])
        return 1
    print("integration idle_wakeups: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
