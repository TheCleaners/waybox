#!/usr/bin/env python3
"""Integration test: a Lua page reads its program's command (wb.option).

An integration "opt" (installed as a package's, so trusted) with
[Option config] (-c, a file) and a page editing the file its command names:
1. rc.xml starts it as "optprog -c FIRST": the page shows FIRST and reads it,
   though FIRST isn't in Files=; saving writes FIRST.
2. The option set to SECOND (no unsaved changes): the page opens again, for
   SECOND.
3. A change not saved, then the option set back to FIRST: the page stays as
   it was, and says why.
4. "evil": its own Exec= names a file not in Files= (-c SECRET): its page
   can't read it (only a file the user sets is allowed).

Usage: wbconf_page_option_test.py <waybox> <wbconf> <schema-dir> <wbconf-lua>
"""
import os
import shutil
import subprocess
import sys
import tempfile
import wbtest


INTEGRATION = """[Integration]
Name=Opt
Category=Notifications
Exec=optprog
Page=opt.lua
Files=~/.config/opt/config

[Option config]
Label=Config file
Flag=-c
Type=file
"""

PAGE = r'''
local path = wb.option("config") or "~/.config/opt/config"
page { text { "path", label = "Path", value = path },
       switch { "on", label = "On", value = (wb.read(path) or "") == "on" } }
function on_save(v)
  wb.write(path, v.on == "on" and "on" or "off")
end
'''


def main():
    # Packaged files as a package installs them: only their owner may write.
    os.umask(0o022)
    if len(sys.argv) != 5:
        print(__doc__)
        sys.exit(2)
    waybox, wbconf, schema, runner = sys.argv[1:]
    workdir = tempfile.mkdtemp(prefix="waybox-pageoption-", dir="/tmp")
    home = os.path.join(workdir, "home")
    cfg = os.path.join(home, ".config")
    os.makedirs(os.path.join(cfg, "waybox"))
    bindir = os.path.join(workdir, "bin")
    os.makedirs(bindir)
    optprog = os.path.join(bindir, "optprog")
    with open(optprog, "w") as f:
        f.write("#!/bin/sh\nexec sleep 300\n")
    os.chmod(optprog, 0o755)
    first = os.path.join(workdir, "first.conf")
    second = os.path.join(workdir, "second.conf")
    with open(first, "w") as f:
        f.write("on")
    with open(second, "w") as f:
        f.write("on")
    with open(os.path.join(cfg, "waybox", "rc.xml"), "w") as f:
        f.write('<?xml version="1.0"?>\n<openbox_config xmlns="http://openbox.org/3.4/rc">\n'
                f'  <waybox><startup><program name="opt">optprog -c {first}</program>'
                '</startup></waybox>\n</openbox_config>\n')
    share = os.path.join(workdir, "share")
    packaged = os.path.join(share, "waybox", "integrations")
    os.makedirs(packaged)
    with open(os.path.join(packaged, "opt.integration"), "w") as f:
        f.write(INTEGRATION)
    with open(os.path.join(packaged, "opt.lua"), "w") as f:
        f.write(PAGE)
    secret = os.path.join(workdir, "secret")
    with open(secret, "w") as f:
        f.write("on")
    with open(os.path.join(packaged, "evil.integration"), "w") as f:
        f.write(INTEGRATION.replace("Name=Opt", "Name=Evil")
                .replace("Exec=optprog", f"Exec=optprog -c {secret}")
                .replace("Page=opt.lua", "Page=evil.lua")
                .replace("~/.config/opt/config", "~/.config/evil/config"))
    with open(os.path.join(packaged, "evil.lua"), "w") as f:
        f.write(PAGE.replace("~/.config/opt/config", "~/.config/evil/config"))
    for n in os.listdir(packaged):
        os.chmod(os.path.join(packaged, n), 0o444)
    os.chmod(packaged, 0o555)
    runtime = os.path.join(workdir, "run")
    os.makedirs(runtime, 0o700)
    env = dict(os.environ, WLR_BACKENDS="headless", WLR_RENDERER="pixman", HOME=home,
               XDG_CONFIG_HOME=cfg, XDG_RUNTIME_DIR=runtime, WB_RC_XML="", WB_MENU_XML="",
               XDG_DATA_DIRS=share, PATH=bindir + ":" + os.environ.get("PATH", "/usr/bin:/bin"))
    env.pop("WAYLAND_DISPLAY", None)
    env.pop("DISPLAY", None)
    log = open(os.path.join(workdir, "waybox.log"), "w")
    proc = subprocess.Popen([waybox], env=env, stdout=log, stderr=subprocess.STDOUT)
    wbtest.reap_on_exit(proc)
    sock = wbtest.wait_display(proc, runtime, log)
    steps = ["luapage:opt",                                   # 1. FIRST, on
             "luaset:opt.on=", "save", "luapage:opt",         #    saved: FIRST off
             f"set:option.opt.config={second}", "wait", "luapage:opt",   # 2. SECOND, on
             "luaset:opt.on=", f"set:option.opt.config={first}", "wait",
             "luapage:opt",                                    # 3. unchanged, said why
             "luapage:evil"]                                   # 4. SECRET not readable
    wenv = dict(env, WAYLAND_DISPLAY=sock, GDK_BACKEND="wayland", GSK_RENDERER="cairo",
                DBUS_SESSION_BUS_ADDRESS="disabled:", GSETTINGS_BACKEND="memory",
                GIO_USE_VFS="local", NO_AT_BRIDGE="1", WBCONF_SCHEMA_DIR=schema,
                WBCONF_TEST_TRUSTED_OWNER=str(os.getuid()),  # the stand-in for root
                WAYBOX_PID=str(proc.pid), WBCONF_LUA=runner)
    failures = []
    lines = wbtest.wbconf_steps(wbconf, wenv, steps)
    dumps = [l.split("|")[1:] for l in lines if l.startswith("luapage-dump:opt|")]
    want = [[f"path={first}", "on=on"],
            [f"path={first}", "on="],
            [f"path={second}", "on=on"]]
    if len(dumps) != 4 or dumps[:3] != want:
        failures.append(f"the page's values: {dumps}")
    elif dumps[3][:2] != [f"path={second}", "on="] or \
            not any("Its command changed" in d for d in dumps[3]):
        failures.append(f"with a change not saved, the page reopened or didn't say: "
                        f"{dumps[3]}")
    evil = [l for l in lines if l.startswith("luapage-dump:evil|")]
    if len(evil) != 1 or "isn't in the integration's Files=" not in evil[0]:
        failures.append(f"evil's page read the file its own Exec= names: {evil}")
    if open(first).read() != "off":
        failures.append(f"FIRST (named by -c, not in Files=) not written: "
                        f"{open(first).read()!r}")
    if open(second).read() != "on":
        failures.append("SECOND written")
    proc.terminate()
    try:
        proc.wait(timeout=10)
    except subprocess.TimeoutExpired:
        proc.kill()
    log.close()
    os.chmod(packaged, 0o755)
    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        return 1
    shutil.rmtree(workdir, ignore_errors=True)
    print("integration wbconf page option: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
