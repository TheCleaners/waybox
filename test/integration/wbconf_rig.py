"""wbconf in a headless Waybox, its every file in one private folder, driven
by steps (WBCONF_TEST_TOC) and waited for by what it prints rather than by
a fixed sleep. Used by wbconf_history_test.py and wbconf_reset_test.py."""
import os
import shutil
import signal
import subprocess
import tempfile
import threading
import time
import wbtest

SKIP = 77


class Rig:
    def __init__(self, waybox, wbconf, schema, name, outputs=1):
        self.wbconf = wbconf
        self.failures = []
        self.workdir = tempfile.mkdtemp(prefix=f"waybox-{name}-", dir="/tmp")
        self.cfg = os.path.join(self.workdir, "config")
        self.state = os.path.join(self.workdir, "state")
        self.history = os.path.join(self.state, "wbconf", "history")
        runtime = os.path.join(self.workdir, "run")
        os.makedirs(runtime, 0o700)
        data = os.path.join(os.path.dirname(schema.rstrip("/")))  # data/
        self.env = dict(
            os.environ, HOME=self.workdir, XDG_CONFIG_HOME=self.cfg, XDG_STATE_HOME=self.state,
            XDG_DATA_HOME=os.path.join(self.workdir, "data"),
            XDG_DATA_DIRS=os.path.join(self.workdir, "sys"),
            XDG_CONFIG_DIRS=os.path.join(self.workdir, "sysxdg"),
            XDG_RUNTIME_DIR=runtime, DBUS_SESSION_BUS_ADDRESS="disabled:",
            WLR_BACKENDS="headless", WLR_RENDERER="pixman", WLR_HEADLESS_OUTPUTS=str(outputs),
            WB_RC_XML="", WB_MENU_XML="", ASAN_OPTIONS="detect_leaks=0",
            WBCONF_DEFAULT_RC=os.path.join(data, "rc.xml"),
            WBCONF_DEFAULT_MENU=os.path.join(data, "menu.xml"),
            WBCONF_DEFAULT_AUTOSTART=os.path.join(data, "autostart"),
            WBCONF_SCHEMA_DIR=schema, GDK_BACKEND="wayland", GSK_RENDERER="cairo",
            # GSettings in a file in the private config folder, never dconf.
            GSETTINGS_BACKEND="keyfile", GSETTINGS_SCHEMA_DIR="/usr/share/glib-2.0/schemas",
            GIO_USE_VFS="local", NO_AT_BRIDGE="1", GTK_A11Y="none",
            G_DEBUG="fatal-criticals")
        self.env.pop("WAYLAND_DISPLAY", None)
        self.env.pop("DISPLAY", None)
        self.proc = None
        self.runtime = runtime
        self.waybox = waybox

    def start(self):
        """Waybox up (after the config files are written); False: no display."""
        self.log = open(os.path.join(self.workdir, "waybox.log"), "w")
        self.proc = subprocess.Popen([self.waybox], env=self.env, stdout=self.log,
                                     stderr=subprocess.STDOUT)
        wbtest.reap_on_exit(self.proc)
        end = time.monotonic() + 20
        while time.monotonic() < end and self.proc.poll() is None:
            socks = [n for n in os.listdir(self.runtime)
                     if n.startswith("wayland-") and not n.endswith(".lock")]
            if socks:
                self.env.update(WAYLAND_DISPLAY=socks[0], WAYBOX_PID=str(self.proc.pid))
                return True
            time.sleep(0.1)
        return False

    def run(self, steps, outside=None, **extra):
        """wbconf through `steps`: the lines it printed. `outside`: called
        once wbconf is up, before the steps (a file changed under it)."""
        if outside is not None:
            steps = ["status"] * 5 + steps  # (time for it on a busy machine)
        env = dict(self.env, WBCONF_TEST_TOC=";".join(steps + ["shortcut-visible"]), **extra)
        app = subprocess.Popen([self.wbconf], env=env, stdout=subprocess.DEVNULL,
                               stderr=subprocess.PIPE, text=True)
        wbtest.reap_on_exit(app)
        lines = []
        done = threading.Event()

        def read():
            pending = outside
            for line in app.stderr:
                if pending is not None and line.startswith("status-dump:"):
                    pending()
                    pending = None
                if line.startswith("shortcut-visible:"):
                    break  # the last step
                lines.append(line.rstrip("\n"))
            done.set()
            for _ in app.stderr:
                pass
        reader = threading.Thread(target=read, daemon=True)
        reader.start()
        ended = not done.wait(0.8 * len(steps) + 40)
        code = app.poll()
        app.kill()
        app.wait()
        reader.join(5)
        if ended or code is not None:
            self.fail(f"wbconf didn't get through {steps} ({code}): {lines[-12:]}")
        return lines

    def fail(self, text):
        self.failures.append(text)

    def check(self, ok, text):
        if not ok:
            self.fail(text)

    def path(self, *parts):
        return os.path.join(self.workdir, *parts)

    def write(self, path, text, mode=0o644):
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w") as f:
            f.write(text)
        os.chmod(path, mode)

    def close(self):
        if self.proc is not None and self.proc.poll() is None:
            self.proc.send_signal(signal.SIGTERM)
            try:
                self.proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
        shutil.rmtree(self.workdir, ignore_errors=True)


def read(path):
    """A file's text; None: there's none."""
    try:
        with open(path) as f:
            return f.read()
    except FileNotFoundError:
        return None


def mode(path):
    return os.stat(path).st_mode & 0o7777


def said(lines, prefix):
    """What each line starting with `prefix` says after it."""
    return [line[len(prefix):] for line in lines if line.startswith(prefix)]


def finish(rig, name):
    rig.close()
    for f in rig.failures:
        print(f"FAIL: {f}")
    if not rig.failures:
        print(f"integration {name}: OK")
    return 1 if rig.failures else 0
