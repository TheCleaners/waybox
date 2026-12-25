#!/usr/bin/env python3
"""Integration test: a window's size and place through its states.

1. Resized with the mouse, or by itself: that's the size it goes back to
   after fullscreen and after maximized, the one it's told as the focus
   comes and goes, and the one the socket gives (not
   what it draws before it answers).
2. Maximized while fullscreen: fullscreen still, maximized after it, then
   its own size; and unmaximized while fullscreen.
3. Hidden while maximized, fullscreen, tiled or rolled up, then shown: an
   ordinary window again, none of it drawn meanwhile.
4. SnapToEdge up, then unmaximized: its titlebar on the screen.
5. A frame that comes or goes: a maximized or tiled window fits its monitor
   with it, or without.
6. Alt+drag leaves a fullscreen window where it is (the press is its own).
   Resizing a maximized window: not maximized then; a press alone changes
   nothing.
7. Maximized, fullscreen and tiled windows on a monitor that goes: on the
   one left, there also once they have their own size back.
8. An X11 window unmapped maximized: mapped again it still is, at that size,
   and has its own after; unmapped fullscreen: at its own size (skipped
   without Xwayland).

Usage: window_geometry_test.py <waybox> <input_client> <vpointer_client>
"""
import os
import re
import shutil
import subprocess
import sys
import time
import wbtest
import wbrig

RC = """<?xml version="1.0" encoding="UTF-8"?>
<openbox_config xmlns="http://openbox.org/3.4/rc">
  <waybox><virtualInput allow="always"/></waybox>
</openbox_config>
"""


def main():
    if len(sys.argv) != 4:
        print(__doc__)
        sys.exit(2)
    waybox, input_client, vpointer_client = sys.argv[1:]
    for tool in ("grim", "wtype"):
        if shutil.which(tool) is None:
            print(f"SKIP: {tool} not found", file=sys.stderr)
            return wbrig.SKIP
    return wbrig.run(lambda rig: test(rig, input_client, vpointer_client), waybox, RC, outputs=2)


def test(rig, input_client, vpointer_client):
    client = wbrig.Client([input_client], rig.env)
    pointer = wbrig.Client([vpointer_client], rig.env)
    expect = rig.expect
    screens = sorted(rig.outputs().values(), key=lambda o: o["x"])
    left, right = screens
    width, height = left["width"], left["height"]

    def at(x, y):
        pointer("move -9000 -9000")
        pointer(f"move {x} {y}")

    def drag(dx, dy):
        pointer("press")
        for _ in range(4):
            pointer(f"move {dx // 4} {dy // 4}")
        pointer("release")

    def place(name):
        """WxH+X+Y and its states, once the window has drawn what it was told."""
        client("sync")
        client("sync")
        w = rig.windows()[name]
        return (w["width"], w["height"], w["x"], w["y"],
                " ".join(s for s in ("maximized", "fullscreen", "shaded") if w[s]))

    def told(name):
        return [l for l in client.lines if l.startswith(f"conf {name} ")][-1].split(None, 2)[2]

    def size_and_state(name):
        p = place(name)
        return p[0], p[1], p[4]

    at(300, 300)
    client("top a 400 300 ssd")
    client("top tiny 50 40 ssd")  # (where its frame is: insets)
    rig.act("SnapToEdge", "tiny", direction="left")
    tw, th, tx, ty, _ = place("tiny")
    border, title = tx, ty
    client("destroy tiny")
    full = (width - 2 * border, height - title - border, border, title, "maximized")

    # 1.
    for how, change, want in (
            ("dragged", None, (600, 300)),
            ("by itself", "size a 640 480", (640, 480))):
        rig.act("MoveToCenter", "a")
        place("a")
        if change:
            client(change)
        else:
            _, _, x, y, _ = place("a")
            at(x + 400 + border // 2, y + 150)
            drag(200, 0)
        w, h, x, y, _ = place("a")
        expect((w, h), want, f"resized {how}")
        client("top other 100 100")
        place("a")
        expect(told("a"), "%dx%d" % want, f"resized {how}, another window focused, told")
        client("destroy other")
        expect(place("a")[:2], want, f"resized {how}, focused again")
        for on, off, state in (("fs", "unfs", "fullscreen"), ("max", "unmax", "maximized")):
            client(f"{on} a")
            expect(place("a")[4], state, f"resized {how}, then")
            client(f"{off} a")
            expect(place("a"), (*want, x, y, ""), f"resized {how}, {state} and back")
            expect(told("a"), "%dx%d" % want, f"resized {how}, {state} and back, told")
    # (drawing yet another size before it answers: that one isn't its own)
    own = place("a")
    client("max a")
    client("late a")
    client("unmax a")
    client("size a 700 500")
    expect(place("a"), own, "not maximized any more, another size drawn before it answered")
    client("answer a")
    client("size a %d %d" % own[:2])
    expect(place("a"), own, "then its own")

    # 2.
    background = rig.pixel(width - 5, height - 5)
    client("fs a")
    client("max a")
    expect(place("a"), (width, height, 0, 0, "maximized fullscreen"), "maximized while fullscreen")
    expect(told("a"), f"{width}x{height} max fs", "maximized while fullscreen, told")
    client("unfs a")
    expect(place("a"), full, "then not fullscreen")
    client("fs a")
    client("unmax a")
    expect(place("a"), (width, height, 0, 0, "fullscreen"), "unmaximized while fullscreen")
    client("unfs a")
    expect(place("a"), own, "its own size after both")

    # 3.
    for state, enter in (("maximized", lambda: client("max a")),
                         ("fullscreen", lambda: client("fs a")),
                         ("tiled", lambda: rig.act("SnapToEdge", "a", direction="left")),
                         ("rolled up", lambda: rig.act("Shade", "a"))):
        enter()
        w, h, x, y, _ = place("a")
        client("unmap a")
        client("sync")
        for part, px, py in (("titlebar", x + 60, y - title // 2), ("middle", x + w // 2, y + h // 2)):
            if py > 0:
                expect(rig.pixel(px, py), background, f"hidden while {state}, at its {part}")
        client("remap a")
        client("sync")
        expect(size_and_state("a"), (400, 300, ""), f"hidden while {state}, shown again")
        expect(told("a"), "400x300", f"hidden while {state}, shown again, told")
        x, y = place("a")[2:4]
        if rig.pixel(x + 200, y + 150) == background:
            rig.failures.append(f"hidden while {state}, shown again: not drawn")
        client("size a 420 320")
        expect(size_and_state("a"), (420, 320, ""), f"hidden while {state}, shown again, resized by itself")
        client("size a 400 300")
        client("max a")
        expect(place("a"), full, f"hidden while {state}, shown again, maximized")
        client("unmax a")

    # 4.
    rig.act("MoveToCenter", "a")
    rig.act("SnapToEdge", "a", direction="up")
    expect(place("a"), full, "SnapToEdge up")
    rig.act("Unmaximize", "a")
    expect(place("a"), (400, 300, (width - 400) // 2, title, ""), "SnapToEdge up, unmaximized")

    # 5.
    bare = (width, height, 0, 0, "maximized")
    client("max a")
    client("deco a csd")
    expect(place("a"), bare, "maximized, its frame gone")
    client("deco a ssd")
    expect(place("a"), full, "maximized, its frame back")
    expect(told("a"), "%dx%d max" % full[:2], "maximized, its frame back, told")
    rig.act("ToggleDecorations", "a")
    expect(place("a"), bare, "maximized, ToggleDecorations")
    client("unmax a")
    rig.act("SnapToEdge", "a", direction="left")
    expect(place("a"), (width // 2, height, 0, 0, ""), "tiled, no frame")
    rig.act("ToggleDecorations", "a")
    expect(place("a"), (width // 2 - 2 * border, *full[1:4], ""), "tiled, its frame back")
    rig.act("SnapToEdge", "a", direction="down")

    # 6.
    client("fs a")
    at(600, 300)
    alt = subprocess.Popen(["wtype", "-M", "alt", "-P", "Alt_L", "-s", "1200", "-p", "Alt_L", "-m", "alt"],
                           env=rig.env)
    wbtest.reap_on_exit(alt)
    n = len(client.lines)
    if not rig.wait_for(lambda: any(l.startswith("key a ") and l.endswith("down")
                                    for l in client.lines[n:]), 5):
        rig.failures.append("Alt didn't reach the window")
    drag(160, 100)
    expect(place("a"), (width, height, 0, 0, "fullscreen"), "fullscreen, Alt+drag")
    expect([l for l in client.lines[n:] if l.startswith("btn")], ["btn a 272 down", "btn a 272 up"],
           "fullscreen, Alt+drag: the window's clicks")
    alt.wait(timeout=5)
    client("unfs a")
    client("max a")
    at(width - 100, height - 100)
    rig.act("Resize", "a")
    pointer("move 3 2")
    pointer("press")
    pointer("release")
    expect(place("a"), full, "maximized, Resize and hardly moved")
    rig.act("Resize", "a")
    pointer("move -200 -100")
    pointer("press")
    pointer("release")
    expect(place("a"), (full[0] - 200, full[1] - 100, full[2], full[3], ""), "maximized, resized")
    expect(told("a"), "%dx%d" % (full[0] - 200, full[1] - 100), "maximized, resized, told")
    client("destroy a")

    # 7.
    at(right["x"] + 600, 300)
    for name in ("m", "f", "t"):
        client(f"top {name} 400 300 ssd")
        rig.act("MoveToCenter", name)
        expect(rig.windows()[name]["output"], right["name"], f"{name}'s monitor")
    client("fs f")
    rig.act("Focus", "m")
    client("max m")
    rig.act("SnapToEdge", "t", direction="right")
    place("t")
    rig.ipc(request="test_output", what="remove", name=right["name"])
    rig.wait_for(lambda: right["name"] not in rig.outputs())
    expect(place("m"), full, "maximized, its monitor gone")
    client("unmax m")
    client("unfs f")
    rig.act("SnapToEdge", "t", direction="down")
    for name in ("m", "f", "t"):
        w, h, x, y, state = place(name)
        expect((w, h, state), (400, 300, ""), f"{name}, its monitor gone, its own size")
        if not (border <= x <= width - 400 - border and title <= y <= height - 300 - border):
            rig.failures.append(f"{name}, its monitor gone, its own size: at {x},{y}, off the screen")
    for name in ("m", "f", "t"):
        client(f"destroy {name}")

    # 8.
    xdisplay = re.search(r"Xwayland on DISPLAY=(:\d+)", rig.log())
    try:
        import Xlib  # noqa: F401
    except ImportError:
        xdisplay = None
    if xdisplay is None or shutil.which("Xwayland") is None:
        print("no Xwayland or python-xlib: X11 windows not checked")
        return
    x11 = wbrig.Client([sys.executable, os.path.join(os.path.dirname(__file__), "x11_client.py")],
                       dict(rig.env, DISPLAY=xdisplay[1]))
    x11.send("window x 400 300 00ff00")
    x11.wait("mapped x", timeout=20)

    def x11_is(want, what, state=None):
        """As the X server has it (and Waybox: its size and states)."""
        n = len(x11.lines)

        def now():
            x11.send("geometry x")
            return rig.wait_for(lambda: x11.lines[n:], 2) and x11.lines[-1] == f"geometry x {want}"
        if not rig.wait_for(now, 5):
            rig.failures.append(f"X11, {what}: {x11.lines[-1:]}, not {want}")
        if state is not None:
            w = rig.windows().get("x", {})
            expect((w.get("maximized"), w.get("fullscreen")), state, f"X11, {what}")

    # (before Waybox has it, what it asks for can wait in wlroots' queue until
    # the next X event)
    rig.wait_for(lambda: "x" in rig.windows())
    x11_is("400x300", "mapped")
    maps = 1
    for ask, big, flags, again, flags_again in (
            ("maximize", "%dx%d max" % full[:2], (True, False), "%dx%d max" % full[:2], (True, False)),
            ("fullscreen", f"{width}x{height} fs", (False, True), "400x300", (False, False))):
        x11.send(f"{ask} x")
        x11_is(big, ask, flags)
        x11.send("hide x")
        rig.wait_for(lambda: "x" not in rig.windows())
        x11.send("show x")
        maps += 1
        x11.wait("mapped x", maps)
        rig.wait_for(lambda: "x" in rig.windows())
        x11_is(again, f"{ask}, unmapped and mapped again", flags_again)
        rig.act("Unmaximize", "x")
        x11_is("400x300", f"{ask}, mapped again, then not", (False, False))


if __name__ == "__main__":
    sys.exit(main())
