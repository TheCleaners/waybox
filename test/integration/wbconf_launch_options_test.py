#!/usr/bin/env python3
"""Integration test: wbconf's Launch Options page and its session check.

System entries (a private XDG_DATA_DIRS): a browser with two actions, an
app the user also has an entry of their own for, a D-Bus activated one and
a Flatpak. Driven as in the window (WBCONF_TEST_TOC), then from the
command line (wbconf --apply-launch-options, as the session script runs
it):
- the browser's options give a copy in $XDG_DATA_HOME/applications, every
  Exec changed (env first, arguments after the program, quoted per the
  spec, field codes kept), marked with its source and the source's hash;
  the user's own entry is changed in place; the store records both;
- the page lists the change before Save, says plainly what the D-Bus and
  Flatpak entries are, and refuses an unclosed quote;
- the source updated: the copy is made again from it; the user's entry
  rewritten without the change: put back; nothing to do: nothing written;
- the copy deleted: wbconf's start makes it again;
- options removed: the copy is gone and the user's entry is exactly as it
  was, the store empty.
Skips (exit 77) without a headless display.

Usage: wbconf_launch_options_test.py <waybox> <wbconf> <schema-dir>
"""
import hashlib
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import wbtest

SKIP = 77
ARROW = "→"

BROWSER = """[Desktop Entry]
Type=Application
Name=Browser
Exec=browser %u
Icon=web-browser
Actions=new-window;private;

[Desktop Action new-window]
Name=New Window
Exec=browser --new-window

[Desktop Action private]
Name=Private
Exec="/opt/My Browser/browser" --private %u
"""
MINE_SYSTEM = "[Desktop Entry]\nType=Application\nName=Mine\nExec=mine-system\n"
MINE_USER = "[Desktop Entry]\nType=Application\nName=Mine\nExec=mine %F\nX-Own=1\n"
DBUS = "[Desktop Entry]\nType=Application\nName=Bus App\nExec=busapp\nDBusActivatable=true\n"
FLAT = ("[Desktop Entry]\nType=Application\nName=Flat\n"
        "Exec=/usr/bin/flatpak run --branch=stable org.example.Flat @@u %U @@\n"
        "X-Flatpak=org.example.Flat\n")
HIDDEN = "[Desktop Entry]\nType=Application\nName=Gone\nExec=gone\nHidden=true\n"


def write(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w") as f:
        f.write(text)


def read(path):
    with open(path) as f:
        return f.read()


def main():
    if len(sys.argv) != 4:
        print(__doc__)
        sys.exit(2)
    waybox, wbconf, schema = sys.argv[1:]
    workdir = tempfile.mkdtemp(prefix="waybox-wblaunch-", dir="/tmp")
    try:
        return run_test(waybox, wbconf, schema, workdir)
    finally:
        shutil.rmtree(workdir, ignore_errors=True)


def run_test(waybox, wbconf, schema, workdir):
    cfg = os.path.join(workdir, "config")
    write(os.path.join(cfg, "waybox", "rc.xml"),
          '<?xml version="1.0"?>\n<openbox_config xmlns="http://openbox.org/3.4/rc"/>\n')
    data = os.path.join(workdir, "data")
    apps = os.path.join(data, "applications")
    sysapps = os.path.join(workdir, "sys", "applications")
    write(os.path.join(sysapps, "browser.desktop"), BROWSER)
    write(os.path.join(sysapps, "mine.desktop"), MINE_SYSTEM)
    write(os.path.join(sysapps, "busapp.desktop"), DBUS)
    write(os.path.join(sysapps, "flat.desktop"), FLAT)
    write(os.path.join(sysapps, "gone.desktop"), HIDDEN)
    write(os.path.join(apps, "mine.desktop"), MINE_USER)
    store = os.path.join(cfg, "waybox", "launch-options")
    runtime = os.path.join(workdir, "run")
    os.makedirs(runtime, 0o700)
    env = dict(os.environ, WLR_BACKENDS="headless", WLR_RENDERER="pixman", HOME=workdir,
               XDG_CONFIG_HOME=cfg, XDG_DATA_HOME=data,
               XDG_DATA_DIRS=os.path.join(workdir, "sys"),
               XDG_STATE_HOME=os.path.join(workdir, "state"), XDG_RUNTIME_DIR=runtime,
               WB_RC_XML="", WB_MENU_XML="", ASAN_OPTIONS="detect_leaks=0")
    env.pop("WAYLAND_DISPLAY", None)
    env.pop("DISPLAY", None)
    failures = []

    # The command-line check first, with nothing stored: nothing written.
    cli_env = dict(env, DBUS_SESSION_BUS_ADDRESS="disabled:")
    r = subprocess.run([wbconf, "--apply-launch-options"], env=cli_env, capture_output=True,
                       text=True, timeout=30)
    if r.returncode != 0 or r.stdout or os.path.exists(store) or \
            os.path.exists(os.path.join(apps, "browser.desktop")):
        failures.append(f"nothing stored, yet: rc={r.returncode} {r.stdout!r} {r.stderr[-300:]!r}")

    log = open(os.path.join(workdir, "waybox.log"), "w")
    proc = subprocess.Popen([waybox], env=env, stdout=log, stderr=subprocess.STDOUT)
    wbtest.reap_on_exit(proc)
    sock = None
    for _ in range(50):
        time.sleep(0.1)
        if proc.poll() is not None:
            break
        socks = [n for n in os.listdir(runtime)
                 if n.startswith("wayland-") and not n.endswith(".lock")]
        if socks:
            sock = socks[0]
            break
    if sock is None:
        log.close()
        print("SKIP: headless backend did not bring up a display", file=sys.stderr)
        proc.kill()
        return SKIP
    base = dict(env, WAYLAND_DISPLAY=sock, GDK_BACKEND="wayland", GSK_RENDERER="cairo",
                DBUS_SESSION_BUS_ADDRESS="disabled:", GSETTINGS_BACKEND="memory",
                GIO_USE_VFS="local", NO_AT_BRIDGE="1", WBCONF_SCHEMA_DIR=schema,
                WAYBOX_PID=str(proc.pid))

    def run(steps):
        e = dict(base, WBCONF_TEST_TOC=";".join(steps))
        app = subprocess.Popen([wbconf], env=e, stdout=subprocess.DEVNULL,
                               stderr=subprocess.PIPE, text=True)
        wbtest.reap_on_exit(app)
        time.sleep(0.8 * (len(steps) + 2) + 1.5)
        if app.poll() is not None:
            _, err = app.communicate()
            failures.append(f"wbconf ended ({app.returncode}): {err[-600:]}")
            return []
        app.kill()
        _, err = app.communicate()
        return err.splitlines()

    def dumps(out):
        return [dict(p.split("=", 1) for p in l.split("|")[1:] if "=" in p) | {
                    "notes": [p[5:] for p in l.split("|") if p.startswith("note=")]}
                for l in out if l.startswith("launch-dump:")]

    try:
        out = run(["launch:pick=browser.desktop",
                   "launch:args=--ozone-platform=wayland --title='Two words'",
                   "launch:env=GDK_SCALE=2", "launch:dump", "changes", "save", "launch:dump",
                   "launch:pick=mine.desktop", "launch:args=--password-store=gnome-libsecret",
                   "save", "launch:pick=busapp.desktop", "launch:dump",
                   "launch:pick=flat.desktop", "launch:args=--ozone-platform=wayland",
                   "launch:dump", "launch:args='open", "launch:dump", "save",
                   "status"])
        d = dumps(out)
        if len(d) != 5:
            failures.append(f"{len(d)} page dumps, not 5: {out[-12:]}")
            d += [{}] * 5
        # A Flatpak's arguments: after its app id, before @@u %U @@.
        if d[3].get("runs") != ("/usr/bin/flatpak run --branch=stable org.example.Flat "
                                "--ozone-platform=wayland @@u %U @@"):
            failures.append(f"a Flatpak runs: {d[3].get('runs')!r}")
        d.pop(3)
        want = "GDK_SCALE=2 --ozone-platform=wayland --title='Two words'"
        if d[0].get("browser.desktop") != want + "*":
            failures.append(f"before Save: {d[0]}")
        if d[0].get("runs") != ("env GDK_SCALE=2 browser --ozone-platform=wayland "
                                '"--title=Two words" %u'):
            failures.append(f"what runs: {d[0].get('runs')!r}")
        if "Not saved yet" not in d[0].get("status", ""):
            failures.append(f"status before Save: {d[0].get('status')!r}")
        changes = [l for l in out if l.startswith("changes-dump:")]
        # (Values are cut to one short line there.)
        if not changes or f"|Launch Options › Applications › Browser=none {ARROW} GDK_SCALE=2 --ozone" \
                not in changes[0]:
            failures.append(f"not in the changes list: {changes}")
        if d[1].get("browser.desktop") != want or "In effect through" not in d[1].get("status", ""):
            failures.append(f"after Save: {d[1]}")
        # Listed: the four applications, not the one the system entry hides.
        if d[0].get("shown") != "4":
            failures.append(f"{d[0].get('shown')} applications listed, not 4")
        status = [l for l in out if l.startswith("status-dump:")]
        if not status or "but not the launch options" not in status[-1] or \
                "quote" not in status[-1]:
            failures.append(f"saved with an open quote: {status}")
        if not any("D-Bus" in n for n in d[2].get("notes", [])):
            failures.append(f"no D-Bus note: {d[2]}")
        notes = d[3].get("notes", [])
        if not any("the arguments go to the app" in n and
                   "flatpak override --user --env=VARIABLE=value org.example.Flat" in n
                   for n in notes):
            failures.append(f"no Flatpak note: {notes}")
        if not any(n.startswith("Can't be saved") and "quote" in n for n in notes):
            failures.append(f"no note on the open quote: {notes}")

        source_hash = "sha256:" + hashlib.sha256(BROWSER.encode()).hexdigest()
        copy = os.path.join(apps, "browser.desktop")
        if not os.path.exists(copy):
            failures.append("no copy of the browser's entry")
        else:
            text = read(copy)
            for line in ("Exec=env GDK_SCALE=2 browser --ozone-platform=wayland "
                         '"--title=Two words" %u',
                         "Exec=env GDK_SCALE=2 browser --ozone-platform=wayland "
                         '"--title=Two words" --new-window',
                         'Exec=env GDK_SCALE=2 "/opt/My Browser/browser" '
                         '--ozone-platform=wayland "--title=Two words" --private %u',
                         "X-Waybox-Launch-Options-Source=" +
                         os.path.join(sysapps, "browser.desktop"),
                         "X-Waybox-Launch-Options-Source-Hash=" + source_hash,
                         "Name=New Window", "Icon=web-browser"):
                if line not in text.splitlines():
                    failures.append(f"the copy lacks {line!r}:\n{text}")
        mine = read(os.path.join(apps, "mine.desktop"))
        if mine != MINE_USER.replace("Exec=mine %F",
                                     "Exec=mine --password-store=gnome-libsecret %F"):
            failures.append(f"the user's entry, in place:\n{mine}")
        if read(os.path.join(sysapps, "browser.desktop")) != BROWSER:
            failures.append("the system entry was changed")
        st = read(store) if os.path.exists(store) else ""
        for line in ("[browser.desktop]", "Arguments=--ozone-platform=wayland --title='Two words'",
                     "Environment.GDK_SCALE=2", "Mode=generated", "[mine.desktop]",
                     "Arguments=--password-store=gnome-libsecret", "Mode=in-place"):
            if line not in st.splitlines():
                failures.append(f"the store lacks {line!r}:\n{st}")
        if "flat.desktop" in st:
            failures.append("options with an open quote were saved")

        # The session check: a package updated the browser, the app
        # rewrote its own entry.
        updated = BROWSER.replace("Name=Browser\n", "Name=Browser 2\nKeywords=web;\n")
        write(os.path.join(sysapps, "browser.desktop"), updated)
        rewritten = "[Desktop Entry]\nType=Application\nName=Mine\nExec=mine %F\nX-Own=2\n"
        write(os.path.join(apps, "mine.desktop"), rewritten)
        r = subprocess.run([wbconf, "--apply-launch-options"], env=cli_env,
                           capture_output=True, text=True, timeout=30)
        if r.returncode != 0 or "browser.desktop: made again from" not in r.stdout or \
                "mine.desktop: put back in" not in r.stdout:
            failures.append(f"the check said: rc={r.returncode} {r.stdout!r} {r.stderr[-300:]!r}")
        text = read(copy)
        new_hash = "sha256:" + hashlib.sha256(updated.encode()).hexdigest()
        if "Name=Browser 2" not in text or "X-Waybox-Launch-Options-Source-Hash=" + new_hash \
                not in text or "Exec=env GDK_SCALE=2 browser --ozone-platform=wayland " \
                '"--title=Two words" %u' not in text:
            failures.append(f"not made again from the updated source:\n{text}")
        mine = read(os.path.join(apps, "mine.desktop"))
        if mine != rewritten.replace("Exec=mine %F", "Exec=mine --password-store=gnome-libsecret %F"):
            failures.append(f"not put back in the rewritten entry:\n{mine}")
        before = (read(copy), read(os.path.join(apps, "mine.desktop")), read(store))
        r = subprocess.run([wbconf, "--apply-launch-options"], env=cli_env,
                           capture_output=True, text=True, timeout=30)
        after = (read(copy), read(os.path.join(apps, "mine.desktop")), read(store))
        if r.returncode != 0 or r.stdout or before != after:
            failures.append(f"nothing to do, yet: {r.stdout!r} {r.stderr[-300:]!r}")

        # wbconf's start puts a deleted copy back; then both removed.
        os.unlink(copy)
        out = run(["launch:pick=browser.desktop", "launch:remove",
                   "launch:pick=mine.desktop", "launch:remove", "changes", "save",
                   "launch:dump"])
        if not any("browser.desktop: written from" in l for l in out):
            failures.append(f"wbconf's start didn't write the copy again: {out[-10:]}")
        changes = [l for l in out if l.startswith("changes-dump:")]
        if not changes or not changes[0].startswith("changes-dump:2|") or \
                "|Launch Options › Applications › Mine=--password-st" not in changes[0] or \
                not changes[0].endswith(f"{ARROW} none"):
            failures.append(f"removal not in the changes list: {changes}")
        if os.path.exists(copy):
            failures.append("the copy is still there")
        mine = read(os.path.join(apps, "mine.desktop"))
        if mine != rewritten:
            failures.append(f"the user's entry isn't as it was:\n{mine}")
        st = read(store)
        if "[" in st:
            failures.append(f"the store still has entries:\n{st}")
        d = dumps(out)
        if not d or "No options" not in d[-1].get("status", ""):
            failures.append(f"after removing: {d}")
    except (RuntimeError, OSError, subprocess.TimeoutExpired) as e:
        failures.append(str(e))
    finally:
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
    print("integration wbconf launch options: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
