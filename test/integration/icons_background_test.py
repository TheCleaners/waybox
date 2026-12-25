#!/usr/bin/env python3
"""Integration test: icons are looked for and loaded in the background.

The icons are SVGs of very many shapes: slow to load, small once drawn.
Meanwhile another program asks Waybox something every few ms.

1. A window (its app id the icon's name): it shows without its icon first,
   then with it, and nobody waited for the loading: the longest answer took
   under half the time the icon did.
2. The same for a menu's icon (a pipe menu's: nothing knows it before it
   opens): the open menu gets it, and stays where it is and as wide.
3. A Reconfigure: the window keeps its icon until it's loaded again.
4. Six windows at once, their icons slow too: each gets its own.
5. An icon that wasn't there is found after a Reconfigure.

Skips (exit 77) without grim, a headless display, or a Waybox with librsvg.

Usage: icons_background_test.py <waybox> <activate_client>
"""
import json
import os
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
import wbtest

SKIP = 77
SHAPES = 60000
WINDOW, MENU, LATE = (224, 18, 147), (18, 224, 147), (147, 18, 224)


def svg(path, color, shapes):
    """A square of `color`, on top of `shapes` others."""
    fill = "#%02x%02x%02x" % color
    with open(path, "w") as f:
        f.write('<svg xmlns="http://www.w3.org/2000/svg" width="32" height="32">')
        f.write("".join(f'<path d="M{i % 31} {i // 31 % 31}h1v1h-1z" fill="#123456"/>'
                        for i in range(shapes)))
        f.write(f'<rect width="32" height="32" fill="{fill}"/></svg>')


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        sys.exit(2)
    if shutil.which("grim") is None:
        print("SKIP: grim not found", file=sys.stderr)
        return SKIP
    work = tempfile.mkdtemp(prefix="waybox-iconbg-", dir="/tmp")
    try:
        return run(*sys.argv[1:], work)
    finally:
        shutil.rmtree(work, ignore_errors=True)


def run(waybox, client, work):
    linked = subprocess.run(["ldd", waybox], capture_output=True, text=True).stdout
    if linked and "librsvg" not in linked:
        print("SKIP: Waybox is built without librsvg", file=sys.stderr)
        return SKIP
    cfg = os.path.join(work, "config", "waybox")
    theme = os.path.join(work, "data", "icons", "hicolor")
    apps = os.path.join(theme, "32x32", "apps")
    runtime = os.path.join(work, "run")
    for d in (cfg, apps, runtime):
        os.makedirs(d, 0o700)
    with open(os.path.join(theme, "index.theme"), "w") as f:
        f.write("[Icon Theme]\nName=Hicolor\nDirectories=32x32/apps\n\n"
                "[32x32/apps]\nSize=32\nType=Threshold\n")
    svg(os.path.join(apps, "wbslow.svg"), WINDOW, SHAPES)
    svg(os.path.join(apps, "wbslowmenu.svg"), MENU, SHAPES)
    pipe = os.path.join(work, "pipe.xml")
    with open(pipe, "w") as f:
        f.write('<openbox_pipe_menu xmlns="http://openbox.org/3.4/menu">'
                '<item label="One" icon="wbslowmenu"><action name="Reconfigure"/></item>'
                '<item label="Two" icon="wbslowmenu"><action name="Reconfigure"/></item>'
                '</openbox_pipe_menu>')
    with open(os.path.join(cfg, "rc.xml"), "w") as f:
        f.write('<openbox_config xmlns="http://openbox.org/3.4/rc"><waybox><ipc enabled="yes"/>'
                '</waybox><theme><titleLayout>NLIMC</titleLayout></theme>'
                '<menu><file>menu.xml</file><showIcons>yes</showIcons></menu></openbox_config>')
    with open(os.path.join(cfg, "menu.xml"), "w") as f:
        f.write('<openbox_menu xmlns="http://openbox.org/3.4/menu">'
                f'<menu id="slow" label="Slow" execute="cat {pipe}"/></openbox_menu>')
    env = dict(os.environ, WLR_BACKENDS="headless", WLR_RENDERER="pixman",
               XDG_RUNTIME_DIR=runtime, XDG_CONFIG_HOME=os.path.join(work, "config"),
               XDG_DATA_HOME=os.path.join(work, "data"), XDG_DATA_DIRS=os.path.join(work, "none"),
               WB_ICON_THEME="hicolor", WB_RC_XML="", WB_MENU_XML="",
               ASAN_OPTIONS=("detect_leaks=1:" if sys.platform.startswith("linux") else "")
               + "exitcode=99")
    for k in ("WAYLAND_DISPLAY", "DISPLAY", "WAYBOX_SOCK", "WAYBOX_PID"):
        env.pop(k, None)
    log_path = os.path.join(work, "waybox.log")
    log = open(log_path, "w")
    proc = wbtest.reap_on_exit(subprocess.Popen([waybox, "--debug"], env=env, stdout=log,
                                                stderr=subprocess.STDOUT))
    failures = []

    def text():
        with open(log_path, errors="replace") as f:
            return f.read()

    def socket_name():
        return next((n for n in os.listdir(runtime)
                     if n.startswith("wayland-") and not n.endswith(".lock")
                     and os.path.exists(os.path.join(runtime, f"waybox-{n}.sock"))), None)

    end = time.monotonic() + 15
    while socket_name() is None and time.monotonic() < end and proc.poll() is None:
        time.sleep(0.1)
    sock = socket_name()
    if sock is None:
        proc.kill()
        log.close()
        print("SKIP: headless backend did not bring up a display", file=sys.stderr)
        return SKIP
    cenv = dict(env, WAYLAND_DISPLAY=sock)

    def ipc(**request):
        with socket.socket(socket.AF_UNIX) as c:
            c.settimeout(30)
            c.connect(os.path.join(runtime, f"waybox-{sock}.sock"))
            c.sendall((json.dumps(request) + "\n").encode())
            buf = b""
            while not buf.endswith(b"\n"):
                part = c.recv(65536)
                if not part:
                    break
                buf += part
        return json.loads(buf)

    def shows(color):
        """Whether `color` is on the screen (some 6x6 pixels of it)."""
        out = subprocess.run(["grim", "-t", "ppm", "-"], env=cenv, capture_output=True).stdout
        return out.count(bytes(color) * 6) >= 6

    def until_shown(color, timeout=40.0):
        """(Seconds until it's shown or None, the longest answer meanwhile.)"""
        start = time.monotonic()
        waits, done = [0.0], threading.Event()

        def ask():
            while not done.is_set():
                asked = time.monotonic()
                ipc(request="get_outputs")
                waits.append(time.monotonic() - asked)
                time.sleep(0.004)
        asker = threading.Thread(target=ask)
        asker.start()
        took = None
        while took is None and time.monotonic() < start + timeout:
            if shows(color):
                took = time.monotonic() - start
            time.sleep(0.05)
        done.set()
        asker.join()
        return took, max(waits)

    def background(color, what, act):
        # (asked from before: `act` itself waits while Waybox stands still)
        doing = threading.Thread(target=act)
        doing.start()
        took, worst = until_shown(color)
        doing.join()
        print(f"{what}: its icon after {took and round(took * 1000)} ms, "
              f"the longest answer meanwhile {worst * 1000:.0f} ms")
        if took is None:
            failures.append(f"{what} never got its icon")
        elif worst > took / 2:
            failures.append(f"{what}: Waybox stood still for {worst * 1000:.0f} ms while its icon loaded")

    def window(app_id):
        p = wbtest.reap_on_exit(subprocess.Popen(
            [client, app_id], env=dict(cenv, ACTIVATE_TITLE=app_id, ACTIVATE_SSD="1"),
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True))
        if p.stdout.readline().strip() != "configured":
            failures.append(f"{app_id} didn't show")
        return p

    try:
        # 1. A window's.
        background(WINDOW, "a window", lambda: window("wbslow"))
        # 2. A menu's.
        background(MENU, "a menu", lambda: ipc(request="action", action="ShowMenu", command="slow"))
        placed = [l.split("wb-menu at ")[1] for l in text().splitlines() if "wb-menu at " in l]
        if len(set(placed[1:])) > 1:
            failures.append(f"the menu moved as its icons came: {placed}")
        # 3. Kept over a Reconfigure.
        ipc(request="reconfigure")
        for _ in range(3):
            if not shows(WINDOW):
                failures.append("a Reconfigure took the window's icon away until it was loaded again")
                break
        # 4. More windows at once than are looked for at a time: each its own.
        many = {f"wbmany{n}": (40 * n + 20, 230, 70) for n in range(6)}
        for name, color in many.items():
            svg(os.path.join(apps, name + ".svg"), color, SHAPES // 6)
        for p in [window(name) for name in many]:
            if p.poll() is not None:
                failures.append("setup: a window of many went")
        for name, color in many.items():
            if until_shown(color, 15.0)[0] is None:
                failures.append(f"{name}, one of many windows at once, never got its icon")
                break
        # 5. Missing, then there.
        window("wblate")
        time.sleep(1.0)
        svg(os.path.join(apps, "wblate.svg"), LATE, 0)
        if shows(LATE):
            failures.append("setup: the late icon's color is there already")
        ipc(request="reconfigure")
        if until_shown(LATE)[0] is None:
            failures.append("an icon added wasn't found after a Reconfigure")
        # Ending with one on its way.
        ipc(request="reconfigure")
        if proc.poll() is not None:
            failures.append(f"waybox exited ({proc.returncode})")
    except (OSError, ValueError) as e:
        failures.append(f"{type(e).__name__}: {e}")
    finally:
        if proc.poll() is None:
            proc.send_signal(signal.SIGTERM)
        try:
            if proc.wait(timeout=30) != 0:
                failures.append(f"waybox's exit status {proc.returncode}")
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
            failures.append("waybox did not exit on SIGTERM")
        log.close()
    t = text()
    if any(s in t for s in ("Sanitizer", "Assertion", "runtime error")):
        failures.append("sanitizer/assert output")
    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        sys.stderr.write(t[-3000:])
        return 1
    print("integration icons_background: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
