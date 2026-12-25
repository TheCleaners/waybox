#!/usr/bin/env python3
"""Integration test: a signal while Waybox starts doesn't end it.

Reconfigure (SIGUSR1, SIGUSR2) sent as soon as the log names the keyboard,
long before the event loop runs: Waybox finishes starting, then reconfigures.
SIGTERM sent then: it ends cleanly (status 0), not by the signal. On the X11
backend in Xvfb, as headless Waybox has no keyboard to log.

Skips (exit 77) without Xvfb.

Usage: startup_signal_test.py <waybox-binary>
"""
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import wbtest

SKIP = 77


def main():
    if len(sys.argv) != 2:
        print(__doc__)
        sys.exit(2)
    if shutil.which("Xvfb") is None:
        print("SKIP: Xvfb not found", file=sys.stderr)
        return SKIP
    xvfb, display = wbtest.start_xvfb(["-screen", "0", "800x600x24", "-nolisten", "tcp", "-noreset"],
                                      stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    wbtest.reap_on_exit(xvfb)
    if display is None:
        print("SKIP: Xvfb did not start", file=sys.stderr)
        return SKIP
    failures = []
    early = 0
    for sig in (signal.SIGUSR1, signal.SIGUSR2, signal.SIGTERM):
        workdir = tempfile.mkdtemp(prefix="waybox-startsig-", dir="/tmp")
        run = os.path.join(workdir, "run")
        os.makedirs(run, 0o700)
        env = dict(os.environ, DISPLAY=display, WLR_BACKENDS="x11", WLR_RENDERER="pixman",
                   XDG_RUNTIME_DIR=run, XDG_CONFIG_HOME=os.path.join(workdir, "config"),
                   WB_RC_XML="", WB_MENU_XML="")
        log_path = os.path.join(workdir, "waybox.log")
        with open(log_path, "w") as log:
            proc = subprocess.Popen([sys.argv[1], "--debug"], env=env, stdout=log, stderr=subprocess.STDOUT)
        wbtest.reap_on_exit(proc)

        def said(what, timeout):
            end = time.monotonic() + timeout
            while True:
                with open(log_path, errors="replace") as f:
                    if what in f.read():
                        return True
                if time.monotonic() > end or proc.poll() is not None:
                    return False

        if not said("wb-keymap", 30):
            failures.append(f"no keyboard, or Waybox ended (status {proc.poll()})")
            continue
        early += not said("Successfully started server", 0)
        proc.send_signal(sig)
        if sig != signal.SIGTERM:
            if not said("Reconfigured", 20):
                failures.append(f"{sig.name} while starting: status {proc.poll()}, not reconfigured")
            proc.terminate()
        try:
            status = proc.wait(timeout=30)
        except subprocess.TimeoutExpired:
            status = "still running"
        if status != 0:
            failures.append(f"{sig.name} while starting: Waybox's status {status}")
        shutil.rmtree(workdir, ignore_errors=True)
    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        return 1
    if early == 0:
        print("SKIP: every signal came after the start", file=sys.stderr)
        return SKIP
    print(f"integration startup signal: OK ({early} of 3 while starting)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
