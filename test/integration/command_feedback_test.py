#!/usr/bin/env python3
"""Integration test: a notice when a command the user started fails.

A headless Waybox on a private bus with a stand-in notification daemon.
1. Keys (wtype) whose commands fail: a program not found (a chain's key, one
   ending in "&"), one that can't be run, one that crashes: a notice each,
   naming the key and the program, never an argument (nor the log).
2. A menu item, chosen with the keyboard: named by its label; a mouse
   button on the desktop (where wlrctl is there).
3. No notice: exit 0, a stand-in launcher cancelled (exit 1, having written
   to stderr), a program that runs on, and a failing command run by a
   program (waybox-msg), not the user.
4. A failing key held down (repeat="yes"): one notice, updated in place.
5. A command from a key gets what one from waybox-msg (not watched) does:
   environment, signal mask and dispositions, descriptors, and a process
   group and session led by another process.
6. None of Waybox's children is left a zombie.
7. Without a daemon: Waybox's own on-screen display says it.
Skips (exit 77) without wtype, dbus-daemon, PyGObject or a headless display.

Usage: command_feedback_test.py <waybox> <waybox-msg>
"""
import os
import queue
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
from xml.sax.saxutils import escape

import wbtest

SKIP = 77
HERE = os.path.dirname(os.path.abspath(__file__))
ARGUMENT = "only-in-the-arguments"
PACE = 0.4  # seconds between notices of the same failure


def skip(why):
    print(f"SKIP: {why}", file=sys.stderr)
    sys.exit(SKIP)


def wait_for(cond, timeout=15.0):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if cond():
            return True
        time.sleep(0.05)
    return False


class Daemon:
    def __init__(self, address):
        self.proc = wbtest.reap_on_exit(subprocess.Popen(
            [sys.executable, os.path.join(HERE, "notifications_standin.py")],
            env=dict(os.environ, DBUS_SESSION_BUS_ADDRESS=address),
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True))
        self.lines = queue.Queue()
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        for line in self.proc.stdout:
            self.lines.put(line.rstrip("\n"))
        self.lines.put(None)

    def next(self, prefix, timeout):
        end = time.monotonic() + timeout
        while (left := end - time.monotonic()) > 0:
            try:
                line = self.lines.get(timeout=left)
            except queue.Empty:
                return None
            if line is None:
                return None
            if line.startswith(prefix):
                return line
        return None

    def note(self, timeout=15.0):
        """The next notice: (id, "summary|body"), or None."""
        line = self.next("notify ", timeout)
        if line is None:
            return None
        _, nid, text = line.split(" ", 2)
        return nid, text.rsplit("|", 1)[0]


def bind(key, command, attr=""):
    return (f'<keybind key="{key}"{attr}><action name="Execute"><command>{escape(command)}'
            '</command></action></keybind>\n')


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        sys.exit(2)
    waybox, msg = sys.argv[1:]
    for tool in ("wtype", "dbus-daemon"):
        if shutil.which(tool) is None:
            skip(f"{tool} not found")
    try:
        import gi  # noqa: F401
    except ImportError:
        skip("PyGObject not found")

    workdir = tempfile.mkdtemp(prefix="waybox-cmdfail-")
    path = lambda *p: os.path.join(workdir, *p)
    os.makedirs(path("waybox"))
    os.makedirs(path("bin"))

    def script(name, text, mode=0o755):
        with open(path("bin", name), "w") as f:
            f.write("#!/bin/sh\n" + text)
        os.chmod(path("bin", name), mode)
        return path("bin", name)

    launcher = script("launcher", f"echo cancelled >&2\necho x > {path('cancelled')}\nexit 1\n")
    stays = script("stays", f"echo $$ > {path('stays.pid')}\nexec sleep 60\n")
    plain = script("plain", "exit 0\n", 0o644)
    # What a command inherits. (sh's own variables differ by nothing here.)
    about = script("about", 'exec > "$1.new"\n'
                   "env | grep -v '^_=' | sort\n"
                   "grep -E '^Sig(Blk|Ign)' /proc/self/status\n"
                   "for f in /proc/$$/fd/*; do l=$(readlink \"$f\") && "
                   "echo \"${f##*/} $l\"; done"
                   f" | sed 's,{workdir}/about[^ ]*,OUT,'\n"
                   "set -- \"$1\" $(sed 's/.*) //' /proc/$$/stat)\n"  # state ppid pgrp session
                   "echo \"leads: $([ $$ = $4 ] && echo yes || echo no) $([ $4 = $5 ] && echo same)"
                   " $([ -e /proc/$4 ] && echo there || echo gone)\"\n"
                   'mv "$1.new" "$1"\n')
    with open(path("waybox", "rc.xml"), "w") as f:
        f.write('<?xml version="1.0" encoding="UTF-8"?>\n'
                '<openbox_config xmlns="http://openbox.org/3.4/rc"><keyboard>\n'
                + bind("F1", f"wb-missing --token={ARGUMENT}")
                + '<keybind key="C-F2">' + bind("b", f"TOKEN={ARGUMENT} wb-missing-b {ARGUMENT} &")
                + '</keybind>\n'
                + bind("F3", plain) + bind("W-F4", "kill -SEGV $$")
                + bind("F5", launcher) + bind("F6", f"touch {path('zero')}") + bind("F7", stays)
                + bind("F8", f"echo x >> {path('held')}; wb-missing-held", ' repeat="yes"')
                + bind("F9", f"{about} {path('about-key')}")
                + '<keybind key="F10"><action name="ShowMenu"><menu>root-menu</menu></action></keybind>\n'
                + '</keyboard><mouse><context name="Root"><mousebind button="Middle" action="Press">'
                '<action name="Execute"><command>wb-missing-mouse</command></action></mousebind>'
                '</context></mouse></openbox_config>\n')
    with open(path("waybox", "menu.xml"), "w") as f:
        f.write('<?xml version="1.0" encoding="UTF-8"?>\n'
                '<openbox_menu xmlns="http://openbox.org/3.4/menu"><menu id="root-menu" label="M">'
                '<item label="My Editor"><action name="Execute"><command>wb-missing-editor '
                f'{ARGUMENT}</command></action></item></menu></openbox_menu>\n')
    os.makedirs(path("run"), 0o700)
    failures = []

    def session(address, log_name, steps):
        env = dict(os.environ, WLR_BACKENDS="headless", WLR_RENDERER="pixman",
                   XDG_CONFIG_HOME=workdir, XDG_RUNTIME_DIR=path("run"),
                   DBUS_SESSION_BUS_ADDRESS=address,
                   WAYBOX_TEST_NOTICE_PACE_MS=str(int(PACE * 1000)),
                   ASAN_OPTIONS=("detect_leaks=1:" if sys.platform.startswith("linux") else "")
                   + "exitcode=99")
        env.pop("WAYLAND_DISPLAY", None)
        env.pop("DISPLAY", None)
        with open(path(log_name), "w") as log:
            proc = wbtest.reap_on_exit(subprocess.Popen([waybox, "--debug"], env=env, stdout=log,
                                                        stderr=subprocess.STDOUT))
        socks = lambda: [n for n in os.listdir(path("run"))
                         if n.startswith("wayland-") and not n.endswith(".lock")]
        wait_for(lambda: proc.poll() is not None or socks())
        if proc.poll() is not None or not socks():
            skip("headless backend did not bring up a display")
        cenv = dict(env, WAYLAND_DISPLAY=socks()[0])
        time.sleep(0.5)
        try:
            steps(proc, cenv, lambda: open(path(log_name), errors="replace").read())
        finally:
            if proc.poll() is None:
                proc.send_signal(signal.SIGTERM)
            try:
                code = proc.wait(timeout=20)
            except subprocess.TimeoutExpired:
                proc.kill()
                code = "none (killed)"
        if code != 0:
            failures.append(f"Waybox exited with {code}")
        text = open(path(log_name), errors="replace").read()
        if any(m in text for m in ("Sanitizer", "Assertion", "runtime error")):
            failures.append("sanitizer/assert output")
            sys.stderr.write(text)
        if ARGUMENT in text:
            failures.append(f"an argument is in {log_name}")

    def keys(cenv, *args):
        subprocess.run(["wtype", *args], env=cenv, capture_output=True, timeout=20)

    _, address = wbtest.private_bus(workdir)
    daemon = Daemon(address)
    if daemon.next("ready", 15) is None:
        skip("the notification stand-in didn't start")

    def with_daemon(proc, cenv, log):
        def expect(what, want):
            got = daemon.note()
            if got is None or got[1] != want:
                failures.append(f"{what}: {got}, not {want!r}")
            time.sleep(3 * PACE)  # (past the pacing)
            return got

        # 1.
        keys(cenv, "-k", "F1")
        expect("not found", "F1|“wb-missing …”: command not found")
        keys(cenv, "-M", "ctrl", "-k", "F2", "-m", "ctrl", "-k", "b")
        expect("a chain, in the background", "Ctrl+F2 B|“wb-missing-b …”: command not found")
        keys(cenv, "-k", "F3")
        expect("not executable",
               f"F3|“{plain}”: can't be run (no permission, or not a program)"
               if len(plain) <= 64 else
               "F3|Its command: can't be run (no permission, or not a program)")
        keys(cenv, "-M", "logo", "-k", "F4", "-m", "logo")
        got = daemon.note()
        if got is None or not got[1].startswith("Super+F4|“kill …”: crashed ("):
            failures.append(f"a crash: {got}")
        time.sleep(3 * PACE)

        # 2.
        keys(cenv, "-k", "F10", "-s", "500", "-k", "Down", "-k", "Return")
        expect("a menu item", "My Editor|“wb-missing-editor …”: command not found")
        if shutil.which("wlrctl"):
            subprocess.run(["wlrctl", "pointer", "click", "middle"], env=cenv,
                           capture_output=True, timeout=20)
            expect("a mouse button", "Middle button|“wb-missing-mouse”: command not found")

        # 3.
        keys(cenv, "-k", "F5", "-k", "F6", "-k", "F7")
        for name in ("cancelled", "zero", "stays.pid"):
            if not wait_for(lambda: os.path.exists(path(name))):
                failures.append(f"{name}: its command didn't run")
        ran = path("by-program")
        subprocess.run([msg, "action", "Execute", f"command=touch {ran}; wb-missing"], env=cenv,
                       capture_output=True, timeout=20)
        if not wait_for(lambda: os.path.exists(ran)):
            failures.append("waybox-msg's command didn't run")
        got = daemon.note(3.0)
        if got is not None:
            failures.append(f"a notice where nothing certain failed: {got}")

        # 4.
        keys(cenv, "-P", "F8", "-s", "1800", "-p", "F8")
        count = lambda: len(open(path("held")).read().split()) if os.path.exists(path("held")) else 0
        if count() < 8:
            failures.append(f"the held key ran its command {count()} times: not a flood")
        notes = []
        while (note := daemon.note(1.5)) is not None:
            notes.append(note)
        if not notes or set(notes) != {(notes[0][0], "F8|“echo …”: command not found")}:
            failures.append(f"a held key: {notes}: not one notice, updated in place")
        if len(notes) > min(9, count() / 2):
            failures.append(f"{count()} failures gave {len(notes)} notices")

        # 5.
        keys(cenv, "-k", "F9")
        subprocess.run([msg, "action", "Execute", f"command={about} {path('about-msg')}"], env=cenv,
                       capture_output=True, timeout=20)
        both = [path("about-key"), path("about-msg")]
        if not wait_for(lambda: all(os.path.exists(p) for p in both)):
            failures.append("what a command inherits wasn't written")
        else:
            a, b = ([l for l in open(p).read().splitlines()] for p in both)
            if a != b:
                failures.append(f"inherits differently: {sorted(set(a) ^ set(b))}")
            if sys.platform.startswith("linux") and "leads: no same gone" not in a:
                failures.append(f"its group and session: {a[-1:]}")

        # 6.
        if sys.platform.startswith("linux"):
            def zombies():
                out = []
                for pid in filter(str.isdigit, os.listdir("/proc")):
                    try:
                        with open(f"/proc/{pid}/stat") as f:
                            stat = f.read()
                    except OSError:
                        continue
                    state, ppid = stat.rsplit(")", 1)[1].split()[:2]
                    if state == "Z" and int(ppid) == proc.pid:
                        out.append(pid)
                return out
            if not wait_for(lambda: not zombies(), 5):
                failures.append(f"left as zombies: {zombies()}")
        pid = int(open(path("stays.pid")).read())
        if pid > 1:
            try:
                os.kill(pid, signal.SIGTERM)
            except ProcessLookupError:
                failures.append("the program that runs on was ended")

    def without_daemon(proc, cenv, log):
        keys(cenv, "-k", "F1")
        want = "wb-desktop-popup F1: “wb-missing …”: command not found on 1"
        if not wait_for(lambda: want in log()):
            failures.append("without a daemon: nothing on the screen")

    session(address, "waybox.log", with_daemon)
    session("disabled:", "alone.log", without_daemon)

    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        print(f"(kept: {workdir})", file=sys.stderr)
        return 1
    shutil.rmtree(workdir, ignore_errors=True)
    print("integration command_feedback: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
