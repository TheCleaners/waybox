#!/usr/bin/env python3
"""Integration test: wbconf's sidebar, a tree of categories and sections.

Driven and described step by step (WBCONF_TEST_TOC, a dump on stderr:
">Name" a closed category, "vName" an open one, ".Name" a section, "*" the
one selected):
1. At the start: the first category open and selected, its sections
   under it, the others closed.
2. A section clicked (Edge Tiling, under Windows): its category opens,
   the section is selected; the first one, opened for being read, closes.
3. A category clicked twice: open, then closed.
4. A search: only the categories (and sections) with a match, open.
5. The search cleared, scrolled to the end: the last category open and
   its last section selected.
6. With "Open at the Last Page" and "Remember Expanded Sections" on (the
   sidebar's ⋯ menu): Monitors opened, Edge Tiling read; wbconf opened
   again starts there, Monitors still open. Then Expand All, Collapse All.

Usage: wbconf_toc_test.py <waybox> <wbconf> <schema-dir>
"""
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import wbtest


def main():
    if len(sys.argv) != 4:
        print(__doc__)
        sys.exit(2)
    waybox, wbconf, schema = sys.argv[1:]
    workdir = tempfile.mkdtemp(prefix="waybox-wbtoc-", dir="/tmp")
    cfg = os.path.join(workdir, "config")
    os.makedirs(os.path.join(cfg, "waybox"))
    with open(os.path.join(cfg, "waybox", "rc.xml"), "w") as f:
        f.write('<?xml version="1.0"?>\n<openbox_config xmlns="http://openbox.org/3.4/rc"/>\n')
    runtime = os.path.join(workdir, "run")
    os.makedirs(runtime, 0o700)
    env = dict(os.environ, WLR_BACKENDS="headless", WLR_RENDERER="pixman", HOME=workdir,
               XDG_CONFIG_HOME=cfg, XDG_RUNTIME_DIR=runtime, WB_RC_XML="", WB_MENU_XML="")
    env.pop("WAYLAND_DISPLAY", None)
    env.pop("DISPLAY", None)
    log = open(os.path.join(workdir, "waybox.log"), "w")
    proc = subprocess.Popen([waybox], env=env, stdout=log, stderr=subprocess.STDOUT)
    wbtest.reap_on_exit(proc)
    sock = wbtest.wait_display(proc, runtime, log)
    steps = ["dump", "click:Edge Tiling", "dump", "click:Monitors", "dump", "click:Monitors",
             "dump", "search:bell", "dump", "search:", "scroll:1", "dump"]
    wenv = dict(env, WAYLAND_DISPLAY=sock, GDK_BACKEND="wayland", GSK_RENDERER="cairo",
                DBUS_SESSION_BUS_ADDRESS="disabled:", GSETTINGS_BACKEND="memory",
                GIO_USE_VFS="local", NO_AT_BRIDGE="1", WBCONF_SCHEMA_DIR=schema,
                WAYBOX_PID=str(proc.pid))
    failures = []
    lines = wbtest.wbconf_steps(wbconf, wenv, steps)
    dumps = [l.split("|")[1:] for l in lines if l.startswith("toc-dump:")]
    if len(dumps) != 6:
        failures.append(f"{len(dumps)} dumps, not 6: {lines[-12:]}")
    else:
        def cats(d):
            return [x for x in d if x[0] in "v>"]

        def opened(d):
            return [x[1:].rstrip("*") for x in d if x[0] == "v"]

        def selected(d):
            return [x[1:].rstrip("*") for x in d if x.endswith("*")]

        start, wall, mon_open, mon_closed, search, end = dumps
        if opened(start) != ["Appearance"] or selected(start) != ["Appearance"] or \
                ".Fonts" not in start or len(cats(start)) < 8:
            failures.append(f"at the start: {start}")
        if opened(wall) != ["Windows"] or selected(wall) != ["Edge Tiling"] or \
                ".Fonts" in wall:
            failures.append(f"Edge Tiling clicked: {wall}")
        if "Monitors" not in opened(mon_open) or selected(mon_open) != ["Monitors"]:
            failures.append(f"Monitors clicked: {mon_open}")
        if "Monitors" in opened(mon_closed):
            failures.append(f"Monitors clicked again: {mon_closed}")
        if len(cats(search)) >= len(cats(start)) or not opened(search) or \
                set(opened(search)) != {c[1:].rstrip("*") for c in cats(search)}:
            failures.append(f"searching bell: {search}")
        last = [c[1:].rstrip("*") for c in cats(end)][-1] if cats(end) else None
        if last is None or last not in opened(end) or not selected(end):
            failures.append(f"scrolled to the end: {end}")
        elif "Windows" in opened(end):
            failures.append(f"a category opened for being read stayed open: {end}")
    # 6. Kept across runs, as the ⋯ menu says.
    with open(os.path.join(cfg, "waybox", "wbconf-view"), "w") as f:
        f.write("reopen-last=1\nremember-tree=1\n")

    def run(steps2):
        return [l.split("|")[1:] for l in wbtest.wbconf_steps(wbconf, wenv, steps2)
                if l.startswith("toc-dump:")]
    run(["click:Monitors", "click:Edge Tiling"])
    d = run(["dump", "expand-all", "dump", "collapse-all", "dump"])
    if len(d) != 3:
        failures.append(f"again: {len(d)} dumps, not 3")
    else:
        def opened2(x):
            return {c[1:].rstrip("*") for c in x if c[0] == "v"}
        sel = [c[1:].rstrip("*") for c in d[0] if c.endswith("*")]
        if sel != ["Edge Tiling"] or not {"Monitors", "Windows"} <= opened2(d[0]):
            failures.append(f"opened again, not where it was left: {d[0]}")
        if opened2(d[1]) != {c[1:].rstrip("*") for c in d[1] if c[0] in "v>"}:
            failures.append(f"Expand All: {d[1]}")
        if opened2(d[2]):
            failures.append(f"Collapse All: {d[2]}")
    proc.send_signal(signal.SIGTERM)
    try:
        proc.wait(timeout=10)
    except subprocess.TimeoutExpired:
        proc.kill()
    log.close()
    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        return 1
    shutil.rmtree(workdir, ignore_errors=True)
    print("integration wbconf toc: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
