#!/usr/bin/env python3
"""Waybox's own meson setup, run in folders of its own (configured only,
nothing built). Checks: -Dwlroots-version takes a version (0.20) as well as
the module's name (wlroots-0.20); the summary names the wlroots found, what's
left out because something is missing (JSON-GLib, hidden from it here), and
what an option turned off.

Usage: build_options_test.py <meson> <source root> <wlroots' version>
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile

SKIP = 77


def main():
    meson, root, version = sys.argv[1:]
    series = ".".join(version.split(".")[:2])
    real = shutil.which(os.environ.get("PKG_CONFIG", "pkg-config")) or shutil.which("pkgconf")
    if real is None:
        print("SKIP: no pkg-config")
        return SKIP
    work = tempfile.mkdtemp(prefix="waybox-setup-")
    failures = []
    setups = []
    try:
        hiding = os.path.join(work, "pkg-config")
        with open(hiding, "w") as f:
            f.write('#!/bin/sh\ncase " $*" in *" json-glib"*) exit 1;; esac\n'
                    f'exec "{real}" "$@"\n')
        os.chmod(hiding, 0o755)
        # Both at once: each takes some seconds.
        for wlroots in (series, "wlroots-" + series):
            out = open(os.path.join(work, wlroots + ".log"), "w+")
            setups.append((wlroots, out, subprocess.Popen(
                [meson, "setup", os.path.join(work, "build-" + wlroots), root,
                 "-Dwlroots-version=" + wlroots, "-Dsvg=disabled", "-Dsanitize=disabled"],
                stdin=subprocess.DEVNULL, stdout=out, stderr=subprocess.STDOUT,
                env={**os.environ, "PKG_CONFIG": hiding, "LC_ALL": "C.UTF-8"})))
        for wlroots, out, proc in setups:
            status = proc.wait(timeout=240)
            out.seek(0)
            text = out.read()
            if status != 0:
                failures.append(f"-Dwlroots-version={wlroots}: {text[-600:]}")
                continue
            said = dict(re.findall(r"^ +(\S.*?) *: (.*?)\s*$", text, re.M))
            if said.get("wlroots") != version:
                failures.append(f"{wlroots}: the summary's wlroots: {said.get('wlroots')!r}")
            wbconf = said.get("Settings (wbconf)", "")
            if not re.fullmatch(r"no: (GTK 4 and )?JSON-GLib not found", wbconf):
                failures.append(f"{wlroots}: the summary's wbconf: {wbconf!r}")
            if said.get("SVG icons") != "no (-Dsvg=disabled)":
                failures.append(f"{wlroots}: the summary's SVG icons: {said.get('SVG icons')!r}")
    finally:
        for _, out, proc in setups:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
            out.close()
        shutil.rmtree(work, ignore_errors=True)
    for f in failures:
        print("FAIL:", f)
    print("build_options:", "FAILED" if failures else "ok")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
