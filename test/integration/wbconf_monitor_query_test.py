#!/usr/bin/env python3
"""Integration test: how wbconf's Monitors page asks which monitors there are.

A stand-in wlr-randr in PATH answers each question in turn (what the page
says is read from wbconf's debug messages).
1. In one window, Look Again after each: two monitors, a failure that says
   why on stderr, one that doesn't, answers that aren't a list of monitors
   (the monitors found before still shown after each of those), none
   connected, and one whose interpreter is missing.
2. No wlr-randr: said, not taken for a failure.
3. One that hangs, a program it started holding its output: the window
   comes up and saves meanwhile; it's stopped after the time allowed
   (shortened here).
4. A slow one: the window comes up and saves before it answers. Then two
   monitors changed (not saved) and asked again: the cards stay while it
   takes its time; the answer has one of those two unplugged and a third
   one: both changes are there to save, and a rule for a monitor not
   connected stays as it was, as do HDR's. Rules taken away by a reset (not saved)
   stay away when the monitors found have changed.
5. Closed while it's asking: wbconf ends, and wlr-randr with it.
Skips (exit 77) without wtype or a headless display.

Usage: wbconf_monitor_query_test.py <waybox> <wbconf> <schema-dir>
"""
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time

import wbtest

SKIP = 77
RC = """<?xml version="1.0" encoding="UTF-8"?>
<openbox_config xmlns="http://openbox.org/3.4/rc">
  <waybox>
    <outputs>
      <output name="B-1" position="0,0"/>
      <output name="ELSEWHERE-1" scale="3"/>
    </outputs>
    <hdr outputs="ELSEWHERE-1 B-1"/>
  </waybox>
  <keyboard><keybind key="A-F4"><action name="Close"/></keybind></keyboard>
</openbox_config>
"""


def monitor(name, x):
    return {"name": name, "description": name, "make": "Maker", "model": name, "serial": "1",
            "enabled": True, "position": {"x": x, "y": 0}, "transform": "normal", "scale": 1.0,
            "adaptive_sync": False,
            "modes": [{"width": 1920, "height": 1080, "refresh": 60.0, "current": True}]}


def says(value):
    return "cat <<'EOF'\n" + (value if isinstance(value, str) else json.dumps(value)) + "\nEOF\n"


def wait_for(cond, timeout=30.0):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if cond():
            return True
        time.sleep(0.05)
    return False


def alive(pid):
    """Running (a zombie, where nothing reaps orphans, isn't)."""
    try:
        os.kill(pid, 0)
        with open(f"/proc/{pid}/stat") as f:
            return f.read().rsplit(")", 1)[1].split()[0] != "Z"
    except ProcessLookupError:
        return False
    except OSError:
        return not os.path.exists("/proc/self/stat")  # (no Linux /proc: it's there)


def main():
    if len(sys.argv) != 4:
        print(__doc__)
        sys.exit(2)
    waybox, wbconf, schema = sys.argv[1:]
    if shutil.which("wtype") is None:
        print("SKIP: wtype not found", file=sys.stderr)
        sys.exit(SKIP)
    workdir = tempfile.mkdtemp(prefix="waybox-wbmonq-")
    path = lambda *p: os.path.join(workdir, *p)
    for d in ("config/waybox", "bin", "none", "answers"):
        os.makedirs(path(d))
    os.makedirs(path("run"), 0o700)
    rc_path = path("config", "waybox", "rc.xml")
    helper = path("bin", "wlr-randr")

    def answers(*scripts):
        """The stand-in's answers to the questions to come, in order."""
        shutil.rmtree(path("answers"))
        os.makedirs(path("answers"))
        for i, s in enumerate(scripts, 1):
            with open(path("answers", str(i)), "w") as f:
                f.write(s)
        with open(helper, "w") as f:
            f.write(f"#!/bin/sh\ncd '{path('answers')}' || exit 9\n"
                    "[ \"$*\" = --json ] || { echo 'not asked for JSON' >&2; exit 9; }\n"
                    "n=1\nwhile [ -e asked-$n ]; do n=$((n + 1)); done\n"
                    "echo $$ > asked-$n\n. ./$n\n")
        os.chmod(helper, 0o755)

    gate = path("go")
    slow = f"while [ ! -e '{gate}' ]; do sleep 0.05; done\n"

    env = dict(os.environ, WLR_BACKENDS="headless", WLR_RENDERER="pixman", HOME=workdir,
               XDG_CONFIG_HOME=path("config"), XDG_RUNTIME_DIR=path("run"),
               ASAN_OPTIONS="detect_leaks=0")
    env.pop("WAYLAND_DISPLAY", None)
    env.pop("DISPLAY", None)
    log_path = path("waybox.log")
    with open(rc_path, "w") as f:
        f.write(RC)
    with open(log_path, "w") as log:
        proc = wbtest.reap_on_exit(subprocess.Popen([waybox, "--debug"], env=env, stdout=log,
                                                    stderr=subprocess.STDOUT))
    socks = lambda: [n for n in os.listdir(path("run"))
                     if n.startswith("wayland-") and not n.endswith(".lock")]
    wait_for(lambda: proc.poll() is not None or socks())
    if proc.poll() is not None or not socks():
        print("SKIP: headless backend did not bring up a display", file=sys.stderr)
        sys.exit(SKIP)
    cenv = dict(env, WAYLAND_DISPLAY=socks()[0], GDK_BACKEND="wayland", GSK_RENDERER="cairo",
                GSETTINGS_BACKEND="memory", GIO_USE_VFS="local", NO_AT_BRIDGE="1",
                WBCONF_SCHEMA_DIR=schema, WAYBOX_PID=str(proc.pid),
                WBCONF_TEST_CHOICE="monitors-keep", G_MESSAGES_DEBUG="wbconf")
    failures = []

    class Window:
        """wbconf, and what its Monitors page has said: (shown, text)."""
        def __init__(self, test_set="", bindirs=(path("bin"), os.environ["PATH"]), **extra):
            up = wbtest.focus_waiter(log_path)
            wenv = dict(cenv, PATH=":".join(bindirs), WBCONF_TEST_SET=test_set, **extra)
            if not test_set:
                del wenv["WBCONF_TEST_SET"]
            self.app = wbtest.reap_on_exit(subprocess.Popen(
                [wbconf], env=wenv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True))
            self.said, self.err = [], []
            for stream, to in ((self.app.stdout, self._out), (self.app.stderr, self.err.append)):
                threading.Thread(target=lambda s=stream, t=to: [t(l) for l in s],
                                 daemon=True).start()
            if not up(self.app):
                raise RuntimeError(f"wbconf's window didn't come up: {''.join(self.err)[-2000:]}")

        def _out(self, line):
            if m := re.search(r"monitors: (\d+) shown: (.*)", line):
                self.said.append((int(m[1]), m[2].strip()))

        def answers(self):
            return [s for s in self.said if not s[1].startswith("Looking")]

        def key(self, k):
            subprocess.run(["wtype", "-M", "ctrl", k, "-m", "ctrl"], env=cenv,
                           capture_output=True, timeout=20)

        def end(self):
            code = self.app.poll()
            if code is None:
                self.app.kill()
            self.app.wait()
            if code is not None:
                failures.append(f"wbconf ended ({code}): {''.join(self.err)[-2000:]}")

    def rules():
        with open(rc_path) as f:
            return dict(re.findall(r'<output name="([^"]+)"([^>]*?)/?>', f.read()))

    def hdr():
        with open(rc_path) as f:
            return re.findall(r'<hdr outputs="([^"]*)"', f.read())

    def expect(what, got, want):
        if got != want:
            failures.append(f"{what}: {got}, not {want}")

    # A setting of rc.xml's own, to save while the monitors are asked for.
    margin = "margins.top=7"

    def saved_margin():
        with open(rc_path) as f:
            return "<top>7</top>" in f.read()

    def reset_rc():
        with open(rc_path, "w") as f:
            f.write(RC)

    try:
        # 1.
        two = [monitor("A-1", 0), monitor("B-1", 1920)]
        still = " Those found before are still shown."
        bad = "wlr-randr answered, but not with a list of monitors that can be read here."
        cases = [
            (says(two), (2, "")),
            ("echo; echo \"compositor doesn't support it\" >&2; echo more >&2; exit 1\n",
             (2, "wlr-randr couldn't list the monitors: compositor doesn't support it" + still)),
            (says(two) + "exit 3\n",
             (2, "wlr-randr couldn't list the monitors: exit status 3" + still)),
            (says("HEADLESS-1 1920x1080"), (2, bad + still)),
            ("", (2, bad + still)),
            (says({"name": "A-1"}), (2, bad + still)),
            (says([{"make": "x"}]), (2, bad + still)),
            (says([7]), (2, bad + still)),
            (says([{"name": "A-1", "modes": [3, {"width": "x"}], "position": 4, "scale": "2"}]),
             (1, "")),
            (says([]), (0, "No monitors are connected.")),
            ("exit 1\n", (0, "wlr-randr couldn't list the monitors: exit status 1")),
        ]
        answers(*(c[0] for c in cases))
        w = Window(";".join(["monitors-look=wait"] * (len(cases) - 1)))
        wait_for(lambda: len(w.answers()) >= len(cases))
        for (script, want), got in zip(cases, w.answers() + [None] * len(cases)):
            expect(f"answered {script!r}", got, want)
        with open(helper, "w") as f:
            f.write("#!/nonexistent/interpreter\n")
        w.end()
        w = Window()
        wait_for(lambda: w.answers())
        got = (w.answers() or [(0, "nothing")])[0][1]
        if not got.startswith("wlr-randr couldn't list the monitors: "):
            failures.append(f"one that can't be started: {got}")
        w.end()

        # 2.
        w = Window(bindirs=(path("none"),))
        wait_for(lambda: w.answers())
        expect("no wlr-randr", w.answers(), [(0, "Monitors are listed with wlr-randr, which isn't "
                                                 "installed. Install it to set them here.")])
        w.end()

        # 3.
        answers(f"sleep 100 &\necho $! > '{path('sleeper')}'\nwait\n")
        w = Window(margin, WBCONF_MONITORS_TIMEOUT_MS="6000")
        expect("hanging, as the window came up", w.answers(), [])
        w.key("s")
        if not wait_for(saved_margin, 5):
            failures.append("nothing saved while wlr-randr hung")
        expect("hanging, saved", w.answers(), [])
        wait_for(lambda: w.answers())
        expect("hung", w.answers(), [(0, "wlr-randr was stopped: no answer after 6 s.")])
        pid = int(open(path("answers", "asked-1")).read())
        if not wait_for(lambda: not alive(pid), 5):
            failures.append("the wlr-randr that hung still runs")
        os.kill(int(open(path("sleeper")).read()), signal.SIGTERM)
        w.end()

        # 4.
        reset_rc()
        answers(slow + says(two))
        w = Window(margin)
        w.key("s")
        if not wait_for(saved_margin, 10):
            failures.append("nothing saved while wlr-randr took its time")
        expect("slow, saved before it answered", w.answers(), [])
        open(gate, "w").close()
        wait_for(lambda: w.answers())
        expect("slow", w.answers(), [(2, "")])
        if rules() != {"B-1": ' position="0,0"', "ELSEWHERE-1": ' scale="3"'}:
            failures.append(f"rules changed by a save before the monitors were known: {rules()}")
        expect("HDR's monitors, saved before they were known", hdr(), ["ELSEWHERE-1 B-1"])
        w.end()

        reset_rc()
        os.remove(gate)
        answers(says(two), slow + says([monitor("A-1", 0), monitor("C-1", 1920)]))
        w = Window("monitor.A-1.scale=1.5;monitor.B-1.scale=2;monitors-look=1")
        time.sleep(0.5)
        expect("asked again, the cards meanwhile", w.said[-1:], [(2, "Looking for monitors…")])
        open(gate, "w").close()
        wait_for(lambda: len(w.answers()) >= 2)
        # (B-1's card stays: it has changes)
        expect("another monitor, one gone", w.answers(), [(2, ""), (3, "")])
        w.key("s")
        want = {"A-1": {"scale": "1.5"}, "B-1": {"position": "0,0", "scale": "2"},
                "ELSEWHERE-1": {"scale": "3"}}
        attrs = lambda: {n: dict(re.findall(r'(\w+)="([^"]*)"', a)) for n, a in rules().items()}
        if not wait_for(lambda: attrs() == want, 10):
            failures.append(f"saved after asking again: {attrs()}, not {want}")
        expect("HDR's monitors, saved after asking again", hdr(), ["ELSEWHERE-1 B-1"])
        w.end()

        # The rules taken away (Reset All), not saved, and other monitors found:
        # they stay away.
        reset_rc()
        answers(says(two), says([monitor("A-1", 0), monitor("B-1", 1920), monitor("C-1", 3840)]))
        w = Window("monitors-reset=1;monitors-look=wait")
        wait_for(lambda: len(w.answers()) >= 2)
        expect("a third monitor after a reset", w.answers(), [(2, ""), (3, "")])
        w.key("s")
        if not wait_for(lambda: rules() == {}, 10):
            failures.append(f"rules back after a reset and asking again: {rules()}")
        w.end()

        # 5.
        os.remove(gate)
        answers(slow)
        w = Window()
        if not wait_for(lambda: os.path.exists(path("answers", "asked-1"))
                        and open(path("answers", "asked-1")).read().strip()):
            raise RuntimeError("wlr-randr wasn't asked")
        pid = int(open(path("answers", "asked-1")).read())
        subprocess.run(["wtype", "-M", "alt", "-k", "F4", "-m", "alt"], env=cenv,
                       capture_output=True, timeout=20)
        if not wait_for(lambda: w.app.poll() is not None, 10):
            failures.append("wbconf didn't close while asking")
            w.app.kill()
        elif w.app.returncode != 0:
            failures.append(f"closed while asking: {w.app.returncode} {''.join(w.err)[-2000:]}")
        if not wait_for(lambda: not alive(pid), 5):
            failures.append("wlr-randr left running after the window closed")
            os.kill(pid, signal.SIGTERM)
    except (RuntimeError, OSError, ValueError) as e:
        failures.append(str(e))
    finally:
        open(gate, "w").close()
        if proc.poll() is None:
            proc.send_signal(signal.SIGTERM)
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill()
    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        print(f"(kept: {workdir})", file=sys.stderr)
        return 1
    shutil.rmtree(workdir, ignore_errors=True)
    print("integration wbconf_monitor_query: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
