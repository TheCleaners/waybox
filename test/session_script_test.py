#!/usr/bin/env python3
"""The session script (data/waybox.sh), with a stand-in for the compositor
that prints what it was given. Checks: the system's environment file is
read first and the user's over it (one line is enough; a full copy works
as it is); the X initialization runs once, whichever file does it;
Openbox's environment only without either; the script's own --startup
comes first, and the user's arguments after it.

Usage: session_script_test.py <source root>
"""
import os
import shutil
import subprocess
import sys
import tempfile

STUB = """#!/bin/sh
echo "DESKTOP=$XDG_CURRENT_DESKTOP"
echo "TYPE=$XDG_SESSION_TYPE"
echo "TERMINAL=$TERMINAL"
echo "FOO=$FOO"
echo "SKIP=$WB_SKIP_XINITRC"
for a; do echo "ARG=$a"; done
"""


def main():
    data = os.path.join(sys.argv[1], "data")
    work = tempfile.mkdtemp(prefix="waybox-session-")
    failures = []
    try:
        etc, lib, home = (os.path.join(work, d) for d in ("etc", "lib", "home"))
        system = os.path.join(etc, "xdg", "waybox")
        user = os.path.join(home, ".config", "waybox")
        openbox = os.path.join(home, ".config", "openbox")
        xinit = os.path.join(work, "xinitrc.d")
        for d in (system, user, openbox, lib, xinit):
            os.makedirs(d)

        def write(path, text, mode=0o644):
            with open(path, "w") as f:
                f.write(text)
            os.chmod(path, mode)

        with open(os.path.join(data, "waybox.sh")) as f:
            text = f.read()
        for name, value in (("sysconfdir", etc), ("libexecdir", lib), ("bindir", work),
                            ("localedir", work), ("package", "waybox")):
            text = text.replace(f"@{name}@", value)
        script = os.path.join(work, "waybox")
        write(script, text, 0o755)
        write(os.path.join(lib, "waybox"), STUB, 0o755)
        for name in ("rc.xml", "menu.xml"):
            shutil.copy(os.path.join(data, name), system)
        with open(os.path.join(data, "environment")) as f:
            shipped = f.read()
        if "/etc/X11/xinit/xinitrc.d" not in shipped:
            failures.append("the environment file has no xinitrc.d: this test needs changing")
        shipped = shipped.replace("/etc/X11/xinit/xinitrc.d", xinit)
        xinit_runs = os.path.join(work, "xinit-runs")
        write(os.path.join(xinit, "10-count.sh"), f'echo run >> "{xinit_runs}"\n')

        def run(system_env, user_env, *args, **env):
            for folder, content in ((system, system_env), (user, user_env)):
                path = os.path.join(folder, "environment")
                if content is None:
                    if os.path.exists(path):
                        os.unlink(path)
                else:
                    write(path, content)
            if os.path.exists(xinit_runs):
                os.unlink(xinit_runs)
            r = subprocess.run([script, *args], stdin=subprocess.DEVNULL, capture_output=True,
                               text=True, timeout=30, env={
                "PATH": "/usr/bin:/bin:/usr/local/bin", "HOME": home, "XDG_RUNTIME_DIR": work,
                "XDG_DATA_DIRS": work, "DBUS_SESSION_BUS_ADDRESS": "disabled:", **env})
            if r.returncode != 0 or r.stderr:
                failures.append(f"exit {r.returncode}, stderr {r.stderr!r}")
            return r.stdout.splitlines()

        def want(what, out, *lines):
            for line in lines:
                if line not in out:
                    failures.append(f"{what}: no {line!r} in {out}")

        # The system's alone.
        out = run(shipped, None)
        want("system's", out, "DESKTOP=Waybox", "TYPE=wayland", "TERMINAL=xdg-terminal-exec")

        # One line of the user's: the system's variables too.
        out = run(shipped, "export FOO=1\n", XDG_CURRENT_DESKTOP="waybox:wlroots")
        want("one line", out, "FOO=1", "DESKTOP=Waybox", "TYPE=wayland",
             "TERMINAL=xdg-terminal-exec")

        # The user's win.
        out = run(shipped, "export TERMINAL=foot\n")
        want("the user's over it", out, "TERMINAL=foot", "DESKTOP=Waybox")

        # The login's own is kept, where neither file sets another.
        for user_env in (None, "export FOO=1\n"):
            out = run(shipped, user_env, TERMINAL="alacritty")
            want("the login's", out, "TERMINAL=alacritty")

        # A full copy, changed; the user's alone.
        copy = shipped.replace("TERMINAL=${TERMINAL:-xdg-terminal-exec}", "TERMINAL=kitty")
        for system_env in (shipped, None):
            out = run(system_env, copy)
            want("a full copy", out, "TERMINAL=kitty", "DESKTOP=Waybox")

        # The X initialization, under a display manager's X: once, from the
        # system's file, or from a copy (one made before it could be told
        # not to, too).
        before = copy.replace('test -z "$WB_SKIP_XINITRC" && ', "")
        if before == copy:
            failures.append("the environment file doesn't look at WB_SKIP_XINITRC")
        for what, user_env in (("no file", None), ("one line", "export FOO=1\n"),
                               ("a comment", "# not xinitrc.d here\n"),
                               ("a copy", copy), ("an older copy", before)):
            out = run(shipped, user_env, DISPLAY=":99")
            runs = 0
            if os.path.exists(xinit_runs):
                with open(xinit_runs) as f:
                    runs = len(f.readlines())
            if runs != 1:
                failures.append(f"{what}: the X initialization ran {runs} times, not once")
            want(what, out, "SKIP=")

        # Openbox's, only without either.
        write(os.path.join(openbox, "environment"), "export FOO=openbox\n")
        out = run(None, None)
        want("Openbox's", out, "FOO=openbox")
        for envs in ((shipped, None), (None, "export TERMINAL=foot\n")):
            out = run(*envs)
            want("not Openbox's", out, "FOO=")

        # The script's --startup, then the user's arguments (the compositor
        # runs each --startup: integration/options_test.py).
        out = run(shipped, None, "-s", "foot")
        args = [line[4:] for line in out if line.startswith("ARG=")]
        if args[:1] != ["--startup"] or args[2:] != ["-s", "foot"]:
            failures.append(f"the compositor's arguments: {args}")
    finally:
        shutil.rmtree(work, ignore_errors=True)
    for f in failures:
        print("FAIL:", f)
    print("session_script:", "FAILED" if failures else "ok")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
