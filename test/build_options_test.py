#!/usr/bin/env python3
"""Waybox's own meson setup, run in folders of its own (configured only,
nothing built). Checks: -Dwlroots-version takes a version (0.20) as well as
the module's name (wlroots-0.20); the summary names the wlroots found, what's
left out because something is missing (JSON-GLib, hidden from it here), and
what an option turned off. A wayland-protocols without a protocol the build
needs is refused as too old. The version is the project's own repository's:
in a tarball inside another repository, the project's version.

Usage: build_options_test.py <meson> <source root> <wlroots' version>
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile

SKIP = 77


def tarball_inside_another(root, work):
    """The source as a tarball has it, unpacked in a repository with a tag of
    its own (a package's); None without git, or in a tarball already."""
    if shutil.which("git") is None or not os.path.exists(os.path.join(root, ".git")):
        return None
    outer = os.path.join(work, "package")
    source = os.path.join(outer, "waybox")
    files = subprocess.run(["git", "-C", root, "ls-files", "-z", "--cached", "--others",
                            "--exclude-standard"], capture_output=True, text=True)
    if files.returncode != 0:
        return None  # (another user's checkout)
    for name in filter(None, files.stdout.split("\0")):
        if os.path.isfile(os.path.join(root, name)):
            os.makedirs(os.path.dirname(os.path.join(source, name)), exist_ok=True)
            shutil.copy2(os.path.join(root, name), os.path.join(source, name))
    with open(os.path.join(outer, "recipe"), "w") as f:
        f.write("a package\n")
    git = ["git", "-C", outer, "-c", "user.name=t", "-c", "user.email=t@example.org"]
    for args in (["init", "-q"], ["add", "recipe"], ["commit", "-q", "-m", "x", "--no-gpg-sign"],
                 ["tag", "packaging-9.9"]):
        subprocess.run(git + args, check=True, capture_output=True)
    return source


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
        # wayland-protocols older than what's needed.
        old = os.path.join(work, "pkg-config-old")
        with open(old, "w") as f:
            f.write('#!/bin/sh\ncase "$*" in *--modversion*wayland-protocols*) echo 1.42; exit;; esac\n'
                    f'exec "{real}" "$@"\n')
        os.chmod(old, 0o755)
        r = subprocess.run([meson, "setup", os.path.join(work, "build-old"), root, "-Dsanitize=disabled"],
                           stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=240,
                           env={**os.environ, "PKG_CONFIG": old, "LC_ALL": "C.UTF-8"})
        if r.returncode == 0 or not re.search(r"wayland-protocols.*(1\.42.*needed|Invalid version)",
                                              r.stdout + r.stderr):
            failures.append(f"wayland-protocols 1.42 isn't refused: {(r.stdout + r.stderr)[-600:]}")
        inside = tarball_inside_another(root, work)
        # Both at once: each takes some seconds.
        for wlroots in (series, "wlroots-" + series):
            out = open(os.path.join(work, wlroots + ".log"), "w+")
            source = inside if inside and wlroots == series else root
            setups.append((wlroots, out, subprocess.Popen(
                [meson, "setup", os.path.join(work, "build-" + wlroots), source,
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
        if inside and not failures:
            build = os.path.join(work, "build-" + series)
            r = subprocess.run([meson, "compile", "-C", build, "waybox/version.h"], capture_output=True,
                               text=True, timeout=60)
            header = os.path.join(build, "waybox", "version.h")
            text = open(header).read() if os.path.exists(header) else r.stdout[-600:] + r.stderr[-600:]
            with open(os.path.join(root, "meson.build")) as f:
                own = re.search(r"^  version: '([^']+)'", f.read(), re.M)[1]
            if f'"{own}"' not in text:
                failures.append(f"inside another repository the version isn't {own}: {text}")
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
