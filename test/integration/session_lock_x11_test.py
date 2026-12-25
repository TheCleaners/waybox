#!/usr/bin/env python3
"""Integration test: locking Waybox nested in X11, by a locker that draws
nothing: the blank outputs' frame, once presented, is all "locked" needs
(no later frame need come). Three times over, each within 3 s.

Usage: session_lock_x11_test.py <waybox> <lock_client>
"""
import os
import select
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import wbtest


def main():
    waybox, lock_client = sys.argv[1:]
    work = tempfile.mkdtemp(prefix="waybox-lockx11-", dir="/tmp")
    try:
        return run(waybox, lock_client, work)
    finally:
        shutil.rmtree(work, ignore_errors=True)


def run(waybox, lock_client, work):
    os.makedirs(os.path.join(work, "config", "waybox"))
    runtime = os.path.join(work, "run")
    os.makedirs(runtime, 0o700)
    xvfb, display = wbtest.start_xvfb(["-screen", "0", "1024x768x24", "-nolisten", "tcp",
                                       "-noreset"], stdout=subprocess.DEVNULL,
                                      stderr=subprocess.DEVNULL)
    env = dict(os.environ, DISPLAY=display, WLR_BACKENDS="x11", WLR_RENDERER="pixman",
               XDG_RUNTIME_DIR=runtime, XDG_CONFIG_HOME=os.path.join(work, "config"),
               WB_RC_XML="", WB_MENU_XML="",
               ASAN_OPTIONS=("detect_leaks=1:" if sys.platform.startswith("linux") else "")
               + "exitcode=99")
    env.pop("WAYLAND_DISPLAY", None)
    log_path = os.path.join(work, "waybox.log")
    failures = []
    with open(log_path, "w") as log:
        proc = wbtest.reap_on_exit(subprocess.Popen([waybox, "--debug"], env=env, stdout=log,
                                                    stderr=subprocess.STDOUT))
        sock = None
        end = time.monotonic() + 15
        while sock is None and time.monotonic() < end and proc.poll() is None:
            time.sleep(0.1)
            sock = next((n for n in os.listdir(runtime)
                         if n.startswith("wayland-") and not n.endswith(".lock")), None)
        time.sleep(1.5)  # (its first frames done: nothing else asks for one)
        for n in range(3 if sock else 0):
            locker = wbtest.reap_on_exit(subprocess.Popen(
                [lock_client], env=dict(env, WAYLAND_DISPLAY=sock, LOCK_BARE="1"),
                stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True))
            start = time.monotonic()
            ready = select.select([locker.stdout], [], [], 3)[0]
            said = locker.stdout.readline().strip() if ready else "nothing"
            print(f"round {n}: {said} after {(time.monotonic() - start) * 1000:.0f} ms")
            if said != "locked":
                failures.append(f"round {n}: 3 s after locking the locker heard {said}")
                locker.kill()
                locker.wait()
                break
            locker.stdin.write("unlock\n")
            locker.stdin.flush()
            locker.wait(timeout=5)
            time.sleep(0.5)
        if sock is None:
            failures.append("waybox didn't start")
        proc.send_signal(signal.SIGTERM)
        try:
            if proc.wait(timeout=10) != 0:
                failures.append(f"waybox exited ({proc.returncode})")
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
            failures.append("waybox did not exit on SIGTERM")
    wbtest.stop_xvfb(xvfb)
    with open(log_path, errors="replace") as f:
        text = f.read()
    if any(s in text for s in ("Sanitizer", "Assertion", "runtime error")):
        failures.append("sanitizer/assert output")
    for f in failures:
        print(f"FAIL: {f}", file=sys.stderr)
    if failures:
        sys.stderr.write(text[-3000:])
        return 1
    print("integration session_lock_x11: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
