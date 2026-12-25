#!/usr/bin/env python3
"""Integration test: two monitors, and what is shown on which.

Shared desktops:
1. A monitor switched off: its panel isn't drawn on the other one, nor keeps
   the keyboard; on again, both are back. Hidden and shown again by its
   program, it's drawn again.
2. A taskbar is told which monitors a window is on: as it opens, when it's
   moved, while it's on both, and once one of them is gone.
3. Fullscreen on the monitor a program names, asked before its window opens
   and after, and while it's fullscreen on the other; back where it was.
4. <monitor>1</monitor> is the leftmost, in a condition as in MoveResizeTo.
5. An idle inhibitor counts while its window can be seen: not unmapped,
   minimized, rolled up, on another desktop, behind the lock screen, or on
   a monitor that's off.

Desktops per monitor:
6. A window on its monitor's other desktop, focused: shown, that monitor's
   desktop switched and not the other's.
7. A desktop removed or added at the current one: the focused window's
   monitor's; every monitor goes on showing the windows it showed.

Usage: monitors_test.py <waybox> <input_client> <vpointer_client> <lock_client>
"""
import re
import shutil
import subprocess
import sys
import wbrig

RC = """<?xml version="1.0" encoding="UTF-8"?>
<openbox_config xmlns="http://openbox.org/3.4/rc">
  <desktops><number>4</number><popupTime>0</popupTime>PER_MONITOR</desktops>
  <keyboard>
    <keybind key="W-i"><action name="If">
      <query target="focus"><monitor>1</monitor></query>
      <then><action name="MoveResizeTo"><monitor>1</monitor><x>50</x><y>60</y></action></then>
      <else><action name="MoveResizeTo"><monitor>2</monitor><x>70</x><y>80</y></action></else>
    </action></keybind>
  </keyboard>
  <waybox><virtualInput allow="always"/></waybox>
</openbox_config>
"""


def main():
    if len(sys.argv) != 5:
        print(__doc__)
        sys.exit(2)
    waybox, *clients = sys.argv[1:]
    for tool in ("grim", "wtype", "wlr-randr"):
        if shutil.which(tool) is None:
            print(f"SKIP: {tool} not found", file=sys.stderr)
            return wbrig.SKIP
    return (wbrig.run(lambda rig: shared(rig, *clients), waybox, RC.replace("PER_MONITOR", ""),
                      outputs=2)
            or wbrig.run(lambda rig: per_monitor(rig, *clients), waybox,
                         RC.replace("PER_MONITOR", "<perMonitor>yes</perMonitor>"), outputs=2))


def start(rig, input_client, vpointer_client):
    client = wbrig.Client([input_client], rig.env)
    pointer = wbrig.Client([vpointer_client], rig.env)

    def at(x, y):
        pointer("move -9000 -9000")
        pointer(f"move {x} {y}")
    return client, at


def shared(rig, input_client, vpointer_client, lock_client):
    client, at = start(rig, input_client, vpointer_client)
    expect = rig.expect
    left, right = sorted(rig.outputs().values(), key=lambda o: o["x"])
    width, height, L, R = left["width"], left["height"], left["name"], right["name"]

    def place(name):
        client("sync")
        client("sync")
        w = rig.windows()[name]
        return w["width"], w["height"], w["x"], w["y"]

    def randr(*args):
        subprocess.run(["wlr-randr", *args], env=rig.env, capture_output=True, timeout=10, check=True)
        client("sync")
        client("sync")

    def key_to():
        n = len(client.lines)
        subprocess.run(["wtype", "-k", "q"], env=rig.env, timeout=10, check=True)
        client("sync")
        return [l.split()[1] for l in client.lines[n:] if l.startswith("key ") and l.endswith("down")]

    # 1.
    at(300, 300)
    client("top a 300 200")
    background = rig.pixel(600, 500)
    client(f"layer panel 3 1 {width - 20} {height - 20} {R}")
    expect(rig.pixel(600, 500), background, "a panel on the right one, the left one")
    panel = rig.pixel(right["x"] + 600, 500)
    if panel == background:
        rig.failures.append("the panel isn't drawn on its monitor")
    expect(key_to(), ["panel"], "a panel with the keyboard: a key")
    randr("--output", R, "--off")
    expect(rig.pixel(600, 500), background, "the right one off, the left one")
    expect(key_to(), ["a"], "the right one off: a key")
    randr("--output", R, "--on", "--pos", f"{right['x']},0")
    expect(rig.pixel(right["x"] + 600, 500), panel, "the right one on again, its panel")
    expect(rig.pixel(600, 500), background, "the right one on again, the left one")
    expect(key_to(), ["panel"], "the right one on again: a key")
    client("unmap panel")
    expect(key_to(), ["a"], "the panel hidden: a key")
    client("remap panel")
    expect(key_to(), ["panel"], "the panel shown again: a key")
    expect(rig.pixel(right["x"] + 600, 500), panel, "the panel shown again")
    client("destroy panel")

    # 2.
    client("taskbar")

    def monitors(name):
        client("sync")
        on = set()
        for line in client.lines:
            what, _, rest = line.partition(" ")
            if what == "gone":
                on.discard(rest)  # (nothing more is said of it)
            elif rest.startswith(name + " ") and what in ("enter", "leave"):
                (on.add if what == "enter" else on.discard)(rest.split()[1])
        return sorted(on)

    expect(monitors("a"), [L], "a taskbar: a window on the left one")
    rig.act("MoveResizeTo", "a", monitor="2", x="100", y="100")
    expect(monitors("a"), [R], "a taskbar: moved to the right one")
    rig.act("MoveRelative", "a", x="-200", y="0")
    expect(monitors("a"), sorted([L, R]), "a taskbar: moved onto both")
    client("max a")
    expect(len(monitors("a")), 1, "a taskbar: maximized, monitors")
    client("unmax a")
    rig.act("MoveResizeTo", "a", monitor="2", x="100", y="100")
    randr("--output", R, "--off")
    expect(monitors("a"), [L], "a taskbar: its monitor off")
    randr("--output", R, "--on", "--pos", f"{right['x']},0")
    expect(monitors("a"), [R], "a taskbar: its monitor on again")
    rig.act("MoveRelative", "a", x="0", y="3000")
    expect(monitors("a"), [R], "a taskbar: moved below every monitor, the nearest")
    rig.act("MoveResizeTo", "a", monitor="1", x="300", y="100")
    randr("--output", R, "--pos", "400,0")
    expect(monitors("a"), sorted([L, R]), "a taskbar: a monitor moved under part of it")
    randr("--output", R, "--pos", f"{right['x']},0")
    expect(monitors("a"), [L], "a taskbar: and back")

    # 3.
    rig.act("MoveResizeTo", "a", monitor="1", x="100", y="100")
    own = place("a")
    on_left, on_right = (width, height, 0, 0), (width, height, right["x"], 0)
    client(f"fs a {R}")
    expect(place("a"), on_right, "fullscreen asked for on the right one")
    client(f"fs a {L}")
    expect(place("a"), on_left, "then on the left one")
    client(f"fs a {R}")
    client("fs a")
    expect(place("a"), on_right, "then on none in particular")
    client("unfs a")
    expect(place("a"), own, "not fullscreen any more")
    client(f"fsfirst b 300 200 {R}")
    expect(place("b"), on_right, "asked for before it opened, on the right one")
    client("destroy b")

    # 4.
    rig.act("Focus", "a")
    for monitor, want in (("1", (50, 60)), ("2", (right["x"] + 70, 80))):
        rig.act("MoveResizeTo", "a", monitor=monitor, x="300", y="300")
        subprocess.run(["wtype", "-M", "logo", "-k", "i", "-m", "logo"], env=rig.env, timeout=10,
                       check=True)
        expect(place("a")[2:], want, f"on monitor {monitor}: moved within the one the condition holds for")

    # 5.
    def inhibited(want, what):
        client("sync")
        client("sync")
        found = re.findall(r"wb-idle inhibited (\d)", rig.log())
        expect(bool(found) and found[-1] == "1", want, f"idle inhibited, {what}")

    client("top v 300 200 ssd")
    client("inhibit v")
    inhibited(True, "its window shown")
    for what, away, back in (
            ("minimized", lambda: rig.act("Iconify", "v"), lambda: rig.act("Focus", "v")),
            ("rolled up", lambda: rig.act("Shade", "v"), lambda: rig.act("Unshade", "v")),
            ("rolled up again", lambda: rig.act("Shade", "v"), lambda: rig.act("ToggleDecorations", "v")),
            ("on another desktop", lambda: rig.act("GoToDesktop", to="2"),
             lambda: rig.act("GoToDesktop", to="1")),
            ("unmapped", lambda: client("unmap v"), lambda: client("remap v"))):
        away()
        inhibited(False, f"its window {what}")
        back()
        inhibited(True, f"its window {what}, then shown again")
    locker = wbrig.Client([lock_client], rig.env)
    locker.wait("locked")
    inhibited(False, "locked")
    locker.send("unlock")
    locker.p.wait(timeout=5)
    inhibited(True, "unlocked")
    client("destroy v")
    inhibited(False, "its window gone")
    client(f"layer panel 2 0 100 20 {R}")
    client("inhibit panel")
    inhibited(True, "a panel's")
    randr("--output", R, "--off")
    inhibited(False, "a panel's, its monitor off")
    randr("--output", R, "--on", "--pos", f"{right['x']},0")
    inhibited(True, "a panel's, its monitor on again")
    client("unmap panel")
    inhibited(False, "a panel's, unmapped")
    client("remap panel")
    inhibited(True, "a panel's, mapped again")


def per_monitor(rig, input_client, vpointer_client, _lock_client):
    client, at = start(rig, input_client, vpointer_client)
    left, right = sorted(rig.outputs().values(), key=lambda o: o["x"])

    def state():
        """Each monitor's desktop, the windows shown, and the focused one."""
        client("sync")
        on = {m["output"]: m["desktop"] for m in rig.ipc(request="get_desktops")["monitors"]}
        w = rig.windows()
        return (on[left["name"]], on[right["name"]], sorted(n for n in w if w[n]["shown"]),
                [n for n in w if w[n]["focused"]])

    def desktops():
        return {n: w["desktop"] for n, w in rig.windows().items()}

    at(right["x"] + 300, 300)
    client("top right1 300 200")
    rig.act("GoToDesktop", to="3")
    client("top right3 300 200")
    at(300, 300)
    client("top left1 300 200")
    rig.expect(state(), (1, 3, ["left1", "right3"], ["left1"]), "at first")

    # 6.
    rig.act("Focus", "right1")
    rig.expect(state(), (1, 1, ["left1", "right1"], ["right1"]), "right1 focused")
    rig.act("Focus", "right3")
    rig.expect(state(), (1, 3, ["left1", "right3"], ["right3"]), "right3 focused")

    # 7.
    rig.act("Focus", "left1")
    rig.act("AddDesktop", where="current")
    rig.expect(state(), (1, 4, ["left1", "right3"], ["left1"]), "one added after the left one's")
    rig.expect(desktops(), {"left1": 1, "right1": 1, "right3": 4}, "one added: the windows' desktops")
    rig.act("GoToDesktop", to="2")
    client("top left2 300 200")
    rig.expect(state(), (2, 4, ["left2", "right3"], ["left2"]), "the left one on the new one")
    rig.act("RemoveDesktop", where="current")
    rig.expect(state(), (1, 3, ["left1", "left2", "right3"], ["left2"]), "it's removed")
    rig.expect(desktops(), {"left1": 1, "left2": 1, "right1": 1, "right3": 3},
               "one removed: the windows' desktops")
    rig.act("GoToDesktop", to="2")
    rig.act("RemoveDesktop", where="current")
    rig.expect(state(), (1, 2, ["left1", "left2", "right3"], ["left2"]), "an empty one shown, removed")


if __name__ == "__main__":
    sys.exit(main())
