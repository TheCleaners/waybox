#!/usr/bin/env python3
"""waybox-menu (data/menu), as rofi drives it. Checks: an entry's command
and a pipe menu's run through /bin/sh, as Waybox runs them (variables, ~,
redirections, pipes); the script doesn't wait for the program; an entry
that can't run is said on stderr and in a notification; a pipe menu that
fails leaves the rest of the menu there and is said on stderr.

Usage: waybox_menu_test.py <data/menu>
"""
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time

MENU = """<openbox_menu xmlns="http://openbox.org/3.4/menu">
  <menu id="root-menu" label="Waybox">
    <item label="_Terminal"><action name="Execute"><execute>$TERMINAL -x</execute></action></item>
    <menu id="pipe" label="Pipe" execute="cat ~/pipe.xml | cat"/>
    <menu id="broken" label="Broken" execute="no-such-program-here"/>
    <item label="Last"><action name="Execute"><execute>true</execute></action></item>
  </menu>
</openbox_menu>
"""
PIPE = """<openbox_pipe_menu><menu id="p" label="Inside">
  <item label="Piped"><action name="Execute"><execute>true</execute></action></item>
</menu></openbox_pipe_menu>
"""


def wait_for(path, timeout=20):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if os.path.exists(path):
            with open(path) as f:
                text = f.read()
            if text.endswith("\n"):
                return text
        time.sleep(0.05)
    return None


def main():
    script = sys.argv[1]
    work = tempfile.mkdtemp(prefix="waybox-menu-")
    failures = []
    try:
        def write(name, text, mode=0o644):
            path = os.path.join(work, name)
            with open(path, "w") as f:
                f.write(text)
            os.chmod(path, mode)
            return path

        menu = write("menu.xml", MENU)
        write("pipe.xml", PIPE)
        noted = os.path.join(work, "noted")
        write("terminal", f'#!/bin/sh\necho "terminal $*" > "{work}/ran"\n', 0o755)
        # (written whole, then moved: never read half)
        write("notify-send", f'#!/bin/sh\nfor a; do echo "$a"; done > "{noted}.new"\n'
              f'mv "{noted}.new" "{noted}"\n', 0o755)
        env = {"PATH": f"{work}:/usr/bin:/bin:/usr/local/bin", "HOME": work, "WB_MENU_XML": menu,
               "TERMINAL": f"{work}/terminal", "LC_ALL": "C.UTF-8",
               "DBUS_SESSION_BUS_ADDRESS": "disabled:"}

        def run(chosen=None):
            """The script, as rofi runs it: (what it prints, the
            file its stderr goes to)."""
            errors = os.path.join(work, "stderr")
            extra = {"ROFI_RETV": "0"} if chosen is None else \
                {"ROFI_RETV": "1", "ROFI_INFO": json.dumps(chosen)}
            # (stderr to a file: what's said after the script ends too)
            with open(errors, "w") as err:
                r = subprocess.run([sys.executable, script], stdin=subprocess.DEVNULL,
                                   stdout=subprocess.PIPE, stderr=err, env={**env, **extra},
                                   timeout=60)
            if r.returncode != 0:
                with open(errors) as f:
                    failures.append(f"{chosen}: exit {r.returncode}: {f.read()}")
            return r.stdout.decode(), errors

        out, errors = run()
        rows = [line for line in out.split("\n") if "\0info\x1f" in line]
        infos = [json.loads(r.split("\0info\x1f")[1].split("\x1f")[0]) for r in rows]
        by_label = {i.get("label"): i for i in infos if "exec" in i}
        for label in ("Terminal", "Piped", "Last"):
            if label not in by_label:
                failures.append(f"no {label!r} entry (through sh, past a broken pipe menu): {infos}")
        with open(errors) as f:
            said = f.read()
        if "failed (status 127): no-such-program-here" not in said:
            failures.append(f"the broken pipe menu wasn't said: {said!r}")

        run(by_label.get("Terminal", {"exec": "$TERMINAL -x"}))
        got = wait_for(os.path.join(work, "ran"))
        if got != "terminal -x\n":
            failures.append(f"$TERMINAL -x ran {got!r}")

        run({"exec": 'echo "$HOME" | cat > ~/redirected'})
        got = wait_for(os.path.join(work, "redirected"))
        if got != work + "\n":
            failures.append(f"a redirection and a pipe: {got!r}")

        # Not waited for: it goes on only once the script has ended.
        go, went = os.path.join(work, "go"), os.path.join(work, "went")
        run({"exec": f'while ! test -e "{go}"; do sleep 0.05; done; echo on > "{went}"'})
        write("go", "")
        if wait_for(went) != "on\n":
            failures.append("a program didn't outlive the script")

        if os.path.exists(noted):
            with open(noted) as f:
                failures.append(f"notified though all ran: {f.read()!r}")

        not_program = write("not-a-program", "text\n")
        for command, why in (("no-such-program-here --secret", "not found"),
                             (not_program, "can't be run")):
            if os.path.exists(noted):
                os.unlink(noted)
            _, errors = run({"exec": command, "label": "An Entry"})
            note = wait_for(noted) or ""
            lines = note.splitlines()
            if "An Entry" not in lines or why not in note or "--secret" in note:
                failures.append(f"{command}: notified {note!r}")
            with open(errors) as f:
                said = f.read()
            if "An Entry" not in said or why not in said:
                failures.append(f"{command}: stderr {said!r}")
    finally:
        shutil.rmtree(work, ignore_errors=True)
    for f in failures:
        print("FAIL:", f)
    print("waybox_menu:", "FAILED" if failures else "ok")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
