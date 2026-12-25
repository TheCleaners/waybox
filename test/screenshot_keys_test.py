#!/usr/bin/env python3
"""The shipped rc.xml's screenshot keys, with a stand-in grim: the picture
goes in the pictures folder xdg-user-dir names, and in $HOME without it.

Usage: screenshot_keys_test.py <data/rc.xml>
"""
import os
import shutil
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET

NS = "{http://openbox.org/3.4/rc}"


def main():
    commands = [e.text for e in ET.parse(sys.argv[1]).iter(NS + "execute")
                if e.text and "grim " in e.text]
    failures = [] if len(commands) == 2 else [f"screenshot commands: {commands}"]
    work = tempfile.mkdtemp(prefix="waybox-shot-")
    try:
        bindir, home = os.path.join(work, "bin"), os.path.join(work, "home")
        os.makedirs(bindir)
        os.makedirs(home)

        def program(name, text):
            path = os.path.join(bindir, name)
            with open(path, "w") as f:
                f.write("#!/bin/sh\n" + text)
            os.chmod(path, 0o755)

        program("slurp", "echo '0,0 10x10'\n")
        program("grim", 'for a; do last=$a; done; echo "$last"\n')
        os.symlink(shutil.which("date"), os.path.join(bindir, "date"))
        for folder in (home, "/pictures here"):
            if folder != home:
                program("xdg-user-dir", f'test "$1" = PICTURES && echo "{folder}"\n')
            for command in commands:
                # (PATH: only the stand-ins, so xdg-user-dir is there or not)
                out = subprocess.run(["/bin/sh", "-c", command], capture_output=True, text=True,
                                     env={"PATH": bindir, "HOME": home}, timeout=30).stdout.strip()
                if os.path.dirname(out) != folder or not out.endswith(".png"):
                    failures.append(f"{command}: to {out!r}, not in {folder}")
    finally:
        shutil.rmtree(work, ignore_errors=True)
    for f in failures:
        print("FAIL:", f)
    print("screenshot_keys:", "FAILED" if failures else "ok")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
