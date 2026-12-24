#!/usr/bin/env python3
"""Integration test: the compositor's options.

1. Each --startup (or -s) runs: the session script's (autostart) and the
   user's after it.
2. --sm-disable (Openbox's) is accepted: it does nothing and says nothing,
   last or not.
3. An option's argument isn't taken for an option (a file named -rc.xml).
4. An unknown option: the help, exit 1.

Usage: options_test.py <waybox-binary>
"""
import os
import shutil
import subprocess
import sys
import tempfile
import time
import wbtest


def main():
    if len(sys.argv) != 2:
        print(__doc__)
        sys.exit(2)
    waybox = os.path.abspath(sys.argv[1])
    workdir = tempfile.mkdtemp(prefix="waybox-options-", dir="/tmp")
    failures = []
    try:
        runtime = os.path.join(workdir, "run")
        os.makedirs(runtime, 0o700)
        rc = "-rc.xml"
        with open(os.path.join(workdir, rc), "w") as f:
            f.write('<openbox_config xmlns="http://openbox.org/3.4/rc">\n'
                    '  <waybox><xwayland enabled="no"/></waybox>\n</openbox_config>\n')
        ran = [os.path.join(workdir, n) for n in ("first", "second")]
        env = dict(os.environ, WLR_BACKENDS="headless", WLR_RENDERER="pixman",
                   XDG_RUNTIME_DIR=runtime)
        for v in ("WAYLAND_DISPLAY", "DISPLAY", "WB_RC_XML", "WB_MENU_XML"):
            env.pop(v, None)

        log_path = os.path.join(workdir, "log")
        with open(log_path, "w") as log:
            proc = wbtest.reap_on_exit(subprocess.Popen(
                [waybox, "--sm-disable", "--config-file", rc, "--startup", f": > '{ran[0]}'",
                 "-s", f": > '{ran[1]}'", "--sm-disable"],
                cwd=workdir, env=env, stdout=log, stderr=subprocess.STDOUT))
        end = time.monotonic() + 30
        while time.monotonic() < end and proc.poll() is None and \
                not all(os.path.exists(p) for p in ran):
            time.sleep(0.05)
        missing = [os.path.basename(p) for p in ran if not os.path.exists(p)]
        with open(log_path) as f:
            said = f.read()
        if missing:
            failures.append(f"startup commands not run: {missing}; waybox said: {said[-600:]}")
        # (without --debug, only errors are logged)
        if "--sm-disable" in said or "implemented" in said or "requires an argument" in said:
            failures.append(f"--sm-disable said something: {said!r}")
        if proc.poll() is None:
            proc.terminate()
        if proc.wait(timeout=20) != 0:
            failures.append(f"exit status {proc.returncode}: {said[-600:]}")

        r = subprocess.run([waybox, "--no-such-option"], env=env, capture_output=True, text=True,
                           timeout=30)
        if r.returncode != 1 or "--config-file" not in r.stdout:
            failures.append(f"an unknown option: exit {r.returncode}, {r.stdout!r}")
    finally:
        shutil.rmtree(workdir, ignore_errors=True)
    for f in failures:
        print("FAIL:", f, file=sys.stderr)
    print("options:", "FAILED" if failures else "ok")
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
