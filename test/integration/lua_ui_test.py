#!/usr/bin/env python3
"""Integration test: a script's level OSD, cards and notifications.

1. wb.osd{}: a level with its label (and a boost, clamped to its max);
   with an id, never narrower than the one before of that id; the string
   form as before.
2. wb.card: the keys go to a card that asked for them (Tab, Return), its
   field takes typing (BackSpace too) and its text comes with the answer;
   Escape answers 0, as its timeout does; a card that didn't ask has no
   keys, and a click on a button answers it; at most 3 open a script;
   wb.close_card closes without an answer; none in a policy.
3. wb.notify, with a stand-in daemon on a private bus: its fields sent
   (actions, urgency), an action and the closing heard; an update
   (replaces) keeps its id and its functions replace the first's;
   wb.notify_caps, both forms; the rate cap; none in a policy.
4. Without a daemon (no session bus): wb.notify logs it once, its
   on_closed never runs, and the next one is refused.
5. The volume-osd.lua sample, with a stand-in wpctl: the volume keys run
   it, and the level it reads is shown (muted too).
Skips (77) without Lua, wtype, dbus-daemon or Python's GObject bindings.

Usage: lua_ui_test.py <waybox> <touch_client> <vpointer_client> <samples-dir>
"""
import os
import queue
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
import wbtest

SKIP = 77
HERE = os.path.dirname(os.path.abspath(__file__))

RC_XML = """<?xml version="1.0" encoding="UTF-8"?>
<openbox_config xmlns="http://openbox.org/3.4/rc">
  <waybox><ipc enabled="yes"/></waybox>
</openbox_config>
"""

LUA = r"""
wb.bind("W-o", function()
  wb.osd{ text = "Volume", level = 0.62, icon = "audio-volume-medium-symbolic", ms = 800 }
end)
wb.bind("W-b", function() wb.osd{ level = 2, max = 1.5 } end)
wb.bind("W-s", function() wb.osd("plain osd", 800) end)
wb.bind("W-v", function() wb.osd{ text = "Headphones (USB audio adapter)", level = 0.5, id = "vol" } end)
wb.bind("W-w", function() wb.osd{ text = "Muted", level = 0, id = "vol" } end)
wb.bind("W-x", function() wb.osd{ text = "Muted", level = 0 } end)
wb.bind("W-c", function()
  wb.log("card id " .. tostring(wb.card{ title = "Keys card", buttons = {"One", "Two"},
    default = 2, focus = true, on_answer = function(i) wb.log("card answer " .. i) end }))
end)
wb.bind("W-f", function()
  wb.card{ title = "Field card", field = { placeholder = "name" }, buttons = {"Cancel", "OK"},
    default = 2, focus = true,
    on_answer = function(i, text) wb.log("field answer " .. i .. " [" .. text .. "]") end }
end)
wb.bind("W-e", function()
  wb.card{ title = "Esc", focus = true, on_answer = function(i) wb.log("esc answer " .. i) end }
end)
wb.bind("W-t", function()
  wb.card{ title = "Timed", ms = 300, on_answer = function(i) wb.log("timed answer " .. i) end }
end)
wb.bind("W-k", function()
  wb.card{ title = "Click me", body = "no keys asked", buttons = {"A", "B"},
    on_answer = function(i) wb.log("click answer " .. i) end }
end)
wb.bind("W-l", function()
  local ids = {}
  for i = 1, 4 do
    local id, why = wb.card{ title = "Many " .. i,
      on_answer = function() wb.log("a closed card answered") end }
    wb.log("many " .. i .. " " .. tostring(id ~= nil) .. " " .. tostring(why))
    ids[#ids + 1] = id
  end
  for _, id in ipairs(ids) do wb.log("close " .. tostring(wb.close_card(id))) end
  wb.log("close again " .. tostring(wb.close_card(ids[1])))
end)
local nid
wb.bind("W-n", function()
  nid = wb.notify{ summary = "Build done", body = "0 errors", icon = "emblem-ok-symbolic",
    urgency = "low", actions = {"Show", "Dismiss"},
    on_action = function(i) wb.log("note action " .. i) end,
    on_closed = function(r) wb.log("note closed " .. r) end }
  wb.log("note id " .. tostring(nid))
end)
wb.bind("W-u", function()
  local id = wb.notify{ replaces = nid, summary = "Build done (again)",
    on_closed = function(r) wb.log("updated closed " .. r) end }
  wb.log("update same " .. tostring(id == nid))
end)
wb.bind("W-a", function()
  local c = wb.notify_caps()
  wb.log("cached caps " .. (c and table.concat(c, ",") or "nil"))
  wb.notify_caps(function(caps) wb.log("caps " .. (caps and table.concat(caps, ",") or "nil")) end)
end)
wb.bind("W-r", function()
  local got, refused = 0, 0
  for i = 1, 15 do
    if wb.notify{ summary = "flood " .. i } then got = got + 1 else refused = refused + 1 end
  end
  wb.log("flood " .. got .. " " .. refused)
end)
wb.bind("W-d", function()
  for i = 1, 2 do
    wb.log("twice " .. tostring(wb.notify{ summary = "Twice " .. i,
      on_closed = function() wb.log("note closed") end }))
  end
end)
wb.bind("W-m", function()
  local id, why = wb.notify{ summary = "Nobody", on_closed = function() wb.log("nobody closed") end }
  wb.log("nobody " .. tostring(id ~= nil) .. " " .. tostring(why))
end)
wb.policy("place", function()
  wb.log("card in policy " .. tostring(wb.card{ title = "x" }))
  wb.log("notify in policy " .. tostring(wb.notify{ summary = "x" }))
  return nil
end)
"""


class Lines:
    """A process's output lines, read in the background."""

    def __init__(self, proc):
        self.proc = proc
        self.q = queue.Queue()
        self.seen = []
        threading.Thread(target=lambda: [self.q.put(l.rstrip("\n")) for l in proc.stdout],
                         daemon=True).start()

    def wait(self, pred, timeout=5.0):
        end = time.time() + timeout
        for line in self.seen:
            if pred(line):
                return line
        while time.time() < end:
            try:
                line = self.q.get(timeout=max(0.01, end - time.time()))
            except queue.Empty:
                break
            self.seen.append(line)
            if pred(line):
                return line
        return None


def session(waybox, workdir, tag, bus_address, steps, lua=LUA, path=None):
    cfg = os.path.join(workdir, f"config-{tag}")
    os.makedirs(os.path.join(cfg, "waybox"))
    with open(os.path.join(cfg, "waybox", "rc.xml"), "w") as f:
        f.write(RC_XML)
    with open(os.path.join(cfg, "waybox", "init.lua"), "w") as f:
        f.write(lua)
    runtime = os.path.join(workdir, f"run-{tag}")
    os.makedirs(runtime, 0o700)
    env = dict(os.environ, WLR_BACKENDS="headless", WLR_RENDERER="pixman",
               XDG_RUNTIME_DIR=runtime, WB_RC_XML="", WB_MENU_XML="", XDG_CONFIG_HOME=cfg,
               XDG_DATA_HOME=os.path.join(workdir, f"data-{tag}"),
               DBUS_SESSION_BUS_ADDRESS=bus_address,
               PATH=(path + os.pathsep if path else "") + os.environ.get("PATH", ""),
               ASAN_OPTIONS=("detect_leaks=1:" if sys.platform.startswith("linux") else "") + "exitcode=99")
    env.pop("WAYLAND_DISPLAY", None)
    env.pop("DISPLAY", None)
    log_path = os.path.join(workdir, f"waybox-{tag}.log")
    log = open(log_path, "w")
    proc = wbtest.reap_on_exit(subprocess.Popen([waybox, "--debug"], env=env, stdout=log,
                                                stderr=subprocess.STDOUT))
    sock = None
    for _ in range(50):
        time.sleep(0.1)
        if proc.poll() is not None:
            break
        socks = [n for n in os.listdir(runtime) if n.startswith("wayland-") and not n.endswith(".lock")]
        if socks:
            sock = socks[0]
            break
    if sock is None:
        log.close()
        proc.kill()
        print("SKIP: headless backend did not bring up a display", file=sys.stderr)
        sys.exit(SKIP)
    problems = []
    procs = []
    try:
        log.flush()
        if "wb-scripts loaded" not in open(log_path).read():
            print("SKIP: Waybox was built without Lua", file=sys.stderr)
            proc.kill()
            sys.exit(SKIP)
        steps(dict(env, WAYLAND_DISPLAY=sock), log_path, procs, problems)
    except (RuntimeError, OSError, KeyError, IndexError, ValueError) as e:
        problems.append(str(e))
    finally:
        for p in procs:
            if p.poll() is None:
                p.kill()
                p.wait()
    proc.send_signal(signal.SIGTERM)
    try:
        proc.wait(timeout=10)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait()
    log.close()
    contents = open(log_path).read()
    if proc.returncode not in (0, None):
        problems.append(f"waybox exit status {proc.returncode}")
    if any(s in contents for s in ("Sanitizer", "Assertion", "runtime error")):
        problems.append("sanitizer/assert output")
    return [f"{tag}: {p}" for p in problems]


def tools(cenv, log_path):
    def keys(*names):
        for name in names:
            if name.startswith("W-"):
                args = ["-M", "logo", "-k", name[2:], "-m", "logo"]
            elif name.startswith("text:"):
                args = [name[5:]]
            else:
                args = ["-k", name]
            subprocess.run(["wtype", *args], env=cenv, capture_output=True, timeout=10)
            time.sleep(0.25)

    def text():
        return open(log_path).read()

    def logged(s, timeout=3.0):
        end = time.time() + timeout
        while time.time() < end:
            if s in text():
                return True
            time.sleep(0.05)
        return False

    return keys, text, logged


def main():
    if len(sys.argv) != 5:
        print(__doc__)
        sys.exit(2)
    waybox, client_bin, vpointer, samples = sys.argv[1:]
    for tool in ("wtype", "dbus-daemon"):
        if shutil.which(tool) is None:
            print(f"SKIP: {tool} not found", file=sys.stderr)
            sys.exit(SKIP)
    try:
        import gi  # noqa: F401  (the stand-in daemon's)
    except ImportError:
        print("SKIP: no Python GObject bindings", file=sys.stderr)
        sys.exit(SKIP)
    workdir = tempfile.mkdtemp(prefix="waybox-luaui-", dir="/tmp")
    failures = []
    try:
        _, address = wbtest.private_bus(workdir)
        denv = dict(os.environ, DBUS_SESSION_BUS_ADDRESS=address)
        daemon = wbtest.reap_on_exit(subprocess.Popen(
            [sys.executable, os.path.join(HERE, "notifications_standin.py")], env=denv,
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True))
        dl = Lines(daemon)
        if dl.wait(lambda l: l == "ready", 10) is None:
            print("SKIP: the notification stand-in didn't start", file=sys.stderr)
            sys.exit(SKIP)

        def to_daemon(cmd):
            daemon.stdin.write(cmd + "\n")
            daemon.stdin.flush()

        def steps(cenv, log_path, procs, problems):
            keys, text, logged = tools(cenv, log_path)

            # 1. The OSD
            keys("W-o")
            if not logged("wb-desktop-popup Volume level 62%"):
                problems.append("wb.osd{} didn't show the level with its label")
            keys("W-b")
            if not logged("wb-desktop-popup  level 150%"):
                problems.append("a level past its max wasn't clamped to it (150%)")
            keys("W-s")
            if not logged("wb-desktop-popup plain osd"):
                problems.append("wb.osd(text) no longer shows its text")
            keys("W-v", "W-w", "W-x")
            logged("wb-desktop-popup Muted level 0% (")
            widths = [int(w) for w in re.findall(
                r"wb-desktop-popup (?:Headphones \(USB audio adapter\)|Muted) level \d+% \((\d+) px\)", text())]
            if len(widths) != 3 or widths[1] != widths[0] or widths[2] >= widths[0]:
                problems.append(f"an OSD's id didn't keep its width (only while the same id): {widths}")

            # 2. Cards
            keys("W-c")
            if not logged("wb-script-card open init.lua: Keys card"):
                problems.append("wb.card didn't open a card naming its script")
            keys("Tab", "Return")
            if not logged("wb-script: card answer 1"):
                problems.append("Tab then Return didn't answer the card's first button")
            keys("W-f", "text:abx", "BackSpace", "text:c", "Return")
            if not logged("wb-script: field answer 2 [abc]"):
                problems.append("the card's field didn't take the typing, or its answer lacked it")
            keys("W-e", "Escape")
            if not logged("wb-script: esc answer 0"):
                problems.append("Escape didn't answer 0")
            keys("W-t")
            if not logged("wb-script: timed answer 0", 2.0):
                problems.append("a card's timeout didn't answer 0")
            keys("W-k", "Return")
            time.sleep(0.3)
            if "click answer" in text():
                problems.append("a card that didn't ask for the keys took Return")
            m = re.search(r"wb-script-card open init\.lua: Click me at (-?\d+),(-?\d+) (\d+)x(\d+)", text())
            if not m:
                raise RuntimeError("the click card's place wasn't logged")
            x, y, w, h = map(int, m.groups())
            ptr = subprocess.Popen([vpointer], env=cenv, stdin=subprocess.PIPE,
                                   stdout=subprocess.PIPE, text=True)
            procs.append(ptr)
            answers = queue.Queue()
            threading.Thread(target=lambda: [answers.put(l.strip()) for l in ptr.stdout],
                             daemon=True).start()

            def pointer(cmd):
                ptr.stdin.write(cmd + "\n")
                ptr.stdin.flush()
                try:
                    while answers.get(timeout=5) != "ok":
                        pass
                except queue.Empty:
                    raise RuntimeError(f"the virtual pointer didn't answer {cmd!r}")
            pointer("move -5000 -5000")
            pointer(f"move {x + w - 30} {y + h - 30}")
            pointer("press")
            pointer("release")
            if not logged("wb-script: click answer 2"):
                problems.append("a click on a card's second button didn't answer 2")
            keys("W-l")
            if not logged("wb-script: many 4 false too many cards open"):
                problems.append("a fourth card from one script wasn't refused")
            if text().count("wb-script: close true") != 3 or not logged("wb-script: close again false"):
                problems.append("wb.close_card didn't close the open cards (and only them)")
            if "a closed card answered" in text():
                problems.append("a card closed by its script was answered")

            # 3. Notifications
            keys("W-n")
            line = dl.wait(lambda l: l.startswith("notify ") and "Build done|" in l)
            if line != "notify 1 Build done|0 errors|1,Show,2,Dismiss":
                problems.append(f"wb.notify sent {line!r}")
            hints = dl.wait(lambda l: l.startswith("hints 1 "))
            if hints is None or "urgency=0" not in hints:
                problems.append(f"urgency low wasn't sent: {hints!r}")
            time.sleep(0.3)
            to_daemon("invoke 1 1")
            if not logged("wb-script: note action 1") or not logged("wb-script: note closed dismissed"):
                problems.append("a notification's action or closing wasn't heard")
            keys("W-n")
            dl.wait(lambda l: l.startswith("notify 2 Build done|"))
            time.sleep(0.3)
            keys("W-u")
            if dl.wait(lambda l: l.startswith("notify 2 Build done (again)|")) is None:
                problems.append("an update (replaces) didn't replace the notification")
            if not logged("wb-script: update same true"):
                problems.append("an update didn't keep its notification's id")
            time.sleep(0.3)
            to_daemon("dismiss 2")
            if not logged("wb-script: updated closed dismissed"):
                problems.append("an update's on_closed wasn't called")
            if text().count("wb-script: note closed") != 1:
                problems.append("a replaced notification's first on_closed still ran")
            keys("W-a")
            if not logged("wb-script: cached caps body,actions") or not logged("wb-script: caps body,actions"):
                problems.append("wb.notify_caps didn't give the daemon's capabilities")
            keys("W-r")
            m = re.search(r"wb-script: flood (\d+) (\d+)", text()) if logged("wb-script: flood") else None
            if not m or int(m.group(2)) == 0 or int(m.group(1)) > 10:
                problems.append(f"the rate cap didn't hold: {m.group(0) if m else None}")

            # (a window: the place policy runs)
            c = subprocess.Popen([client_bin, "yes"], env=cenv, stdout=subprocess.PIPE, text=True)
            procs.append(c)
            if Lines(c).wait(lambda l: l == "configured") is None:
                raise RuntimeError("the test window never showed")
            if not logged("wb-script: card in policy nil") or not logged("wb-script: notify in policy nil"):
                problems.append("a card or notification inside a policy wasn't refused")

        failures += session(waybox, workdir, "ui", address, steps)

        def no_daemon(cenv, log_path, procs, problems):
            keys, text, logged = tools(cenv, log_path)
            keys("W-d")  # (two sent before the first fails)
            if not logged("wb-script: no notification daemon"):
                problems.append("no daemon wasn't logged")
            keys("W-m")
            if not logged("wb-script: nobody false no notification daemon"):
                problems.append("a notification with no daemon wasn't refused")
            time.sleep(0.3)
            if text().count("no notification daemon (") != 1:
                problems.append("no daemon was logged more than once")
            if "note closed" in text() or "nobody closed" in text():
                problems.append("on_closed ran with no daemon")

        failures += session(waybox, workdir, "nodaemon", "unix:path=" + os.path.join(workdir, "nobus"),
                            no_daemon)

        bin_dir = os.path.join(workdir, "bin")
        os.makedirs(bin_dir)
        calls = os.path.join(workdir, "wpctl-calls")
        muted = os.path.join(workdir, "muted")
        with open(os.path.join(bin_dir, "wpctl"), "w") as f:
            f.write("#!/bin/sh\n"
                    f'echo "$*" >> "{calls}"\n'
                    'case "$1" in\n'
                    f'  get-volume) if [ -e "{muted}" ]; then echo "Volume: 1.20 [MUTED]"; '
                    'else echo "Volume: 1.20"; fi ;;\n'
                    f'  set-mute) touch "{muted}" ;;\n'
                    "esac\n")
        os.chmod(os.path.join(bin_dir, "wpctl"), 0o755)

        def sample(cenv, log_path, procs, problems):
            keys, text, logged = tools(cenv, log_path)
            keys("XF86AudioRaiseVolume")
            if not logged("wb-desktop-popup Volume level 120%"):
                problems.append("volume-osd.lua didn't show the level wpctl gave")
            keys("XF86AudioMute")
            if not logged("wb-desktop-popup Muted level 120%"):
                problems.append("volume-osd.lua didn't show the volume muted")
            got = open(calls).read().splitlines() if os.path.exists(calls) else []
            want = ["set-volume -l 1.5 @DEFAULT_AUDIO_SINK@ 5%+", "get-volume @DEFAULT_AUDIO_SINK@",
                    "set-mute @DEFAULT_AUDIO_SINK@ toggle", "get-volume @DEFAULT_AUDIO_SINK@"]
            if got != want:
                problems.append(f"volume-osd.lua ran wpctl as {got}")

        with open(os.path.join(samples, "volume-osd.lua")) as f:
            failures += session(waybox, workdir, "sample", "disabled:", sample, f.read(), bin_dir)
    finally:
        shutil.rmtree(workdir, ignore_errors=True)
    for f in failures:
        print(f"FAIL: {f}", file=sys.stderr)
    if failures:
        return 1
    print("integration lua ui: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
