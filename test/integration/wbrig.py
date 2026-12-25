"""A headless Waybox and scripted clients, for tests that ask its socket
where its windows are.

run(test, rc, **options) starts one with rc.xml's contents `rc`, calls
test(rig), stops it, and returns the test's exit status: 0, 1 (rig.failures,
a crash or a sanitizer's report), or 77 without a headless display.
"""
import json
import os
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


class Client:
    """A test client: its output's lines, commands on its stdin."""

    def __init__(self, argv, env):
        self.p = wbtest.reap_on_exit(subprocess.Popen(argv, env=env, text=True,
                                                      stdin=subprocess.PIPE, stdout=subprocess.PIPE))
        self.lines = []
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        for line in self.p.stdout:
            self.lines.append(line.strip())

    def wait(self, want, count=1, timeout=10.0):
        end = time.monotonic() + timeout
        while self.lines.count(want) < count:
            if time.monotonic() > end:
                raise RuntimeError(f"no \"{want}\": {self.lines[-5:]}")
            time.sleep(0.01)

    def send(self, cmd):
        self.p.stdin.write(cmd + "\n")
        self.p.stdin.flush()

    def __call__(self, cmd):
        n = self.lines.count("ok")
        self.send(cmd)
        self.wait("ok", n + 1)


class Rig:
    def __init__(self, waybox, rc, workdir, outputs=1, env=None):
        cfg = os.path.join(workdir, "config")
        os.makedirs(os.path.join(cfg, "waybox"))
        with open(os.path.join(cfg, "waybox", "rc.xml"), "w") as f:
            f.write(rc)
        self.runtime = os.path.join(workdir, "run")
        os.makedirs(self.runtime, 0o700)
        self.env = dict(os.environ, WLR_BACKENDS="headless", WLR_RENDERER="pixman",
                        WLR_HEADLESS_OUTPUTS=str(outputs), WAYBOX_TEST_OUTPUTS="1",
                        XDG_RUNTIME_DIR=self.runtime, XDG_CONFIG_HOME=cfg,
                        WB_RC_XML="", WB_MENU_XML="",
                        ASAN_OPTIONS=("detect_leaks=1:" if sys.platform.startswith("linux") else "")
                        + "exitcode=99", **(env or {}))
        self.failures = []
        self.log_path = os.path.join(workdir, "waybox.log")
        with open(self.log_path, "w") as log:
            self.proc = wbtest.reap_on_exit(subprocess.Popen(
                [waybox, "--debug"], env=self.env, stdout=log, stderr=subprocess.STDOUT))
        self.up = self.wait_for(self._socket)
        if self.up:
            self.env["WAYLAND_DISPLAY"] = self._socket()

    def _socket(self):
        return next((n for n in os.listdir(self.runtime)
                     if re.fullmatch(r"wayland-\d+", n)
                     and os.path.exists(os.path.join(self.runtime, f"waybox-{n}.sock"))), None)

    def log(self):
        with open(self.log_path, errors="replace") as f:
            return f.read()

    def wait_for(self, pred, timeout=10.0):
        end = time.monotonic() + timeout
        while time.monotonic() < end and self.proc.poll() is None:
            if pred():
                return True
            time.sleep(0.02)
        return False

    def expect(self, got, want, what):
        if got != want:
            self.failures.append(f"{what}: {got}, not {want}")

    def ipc(self, **request):
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as c:
            c.settimeout(10)
            c.connect(os.path.join(self.runtime, f"waybox-{self.env['WAYLAND_DISPLAY']}.sock"))
            c.sendall((json.dumps(request) + "\n").encode())
            buf = b""
            while not buf.endswith(b"\n"):
                chunk = c.recv(65536)
                if not chunk:
                    break
                buf += chunk
        answer = json.loads(buf)
        if not answer.get("ok"):
            raise RuntimeError(f"{request}: {answer}")
        return answer

    def act(self, action, window=None, **options):
        if window is not None:
            options["window"] = "app_id:" + window
        return self.ipc(request="action", action=action, **options)

    def windows(self):
        return {w["app_id"]: w for w in self.ipc(request="get_windows")["windows"]}

    def outputs(self):
        return {o["name"]: o for o in self.ipc(request="get_outputs")["outputs"]}

    def pixel(self, x, y):
        """The color shown at a point of the layout."""
        ppm = subprocess.run(["grim", "-t", "ppm", "-g", f"{x},{y} 1x1", "-"], env=self.env,
                             capture_output=True, timeout=10, check=True).stdout
        return tuple(ppm[-3:])

    def stop(self):
        if self.proc.poll() is not None:
            self.failures.append(f"waybox exited early ({self.proc.returncode})")
            return
        self.proc.send_signal(signal.SIGTERM)
        try:
            self.proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()
            self.failures.append("waybox did not exit on SIGTERM")
        if self.proc.returncode != 0:
            self.failures.append(f"waybox exit status {self.proc.returncode}")


def run(test, waybox, rc, **options):
    workdir = tempfile.mkdtemp(prefix="waybox-rig-", dir="/tmp")
    try:
        rig = Rig(waybox, rc, workdir, **options)
        if not rig.up:
            print("SKIP: headless backend did not bring up a display", file=sys.stderr)
            rig.proc.kill()
            rig.proc.wait()
            return SKIP
        try:
            test(rig)
        except (OSError, ValueError, KeyError, IndexError, RuntimeError,
                subprocess.SubprocessError) as e:
            rig.failures.append(f"{type(e).__name__}: {e}")
        finally:
            rig.stop()
        log = rig.log()
        if any(s in log for s in ("Sanitizer", "Assertion", "runtime error")):
            rig.failures.append("sanitizer/assert output")
        for f in rig.failures:
            print(f"FAIL: {f}", file=sys.stderr)
        if rig.failures:
            sys.stderr.write(log[-3000:])
        return 1 if rig.failures else 0
    finally:
        shutil.rmtree(workdir, ignore_errors=True)
