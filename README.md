# Waybox

[![build](https://github.com/TheCleaners/waybox/actions/workflows/build.yml/badge.svg?branch=master)](https://github.com/TheCleaners/waybox/actions/workflows/build.yml?query=branch%3Amaster)
[![CodeQL](https://github.com/TheCleaners/waybox/actions/workflows/github-code-scanning/codeql/badge.svg)](https://github.com/TheCleaners/waybox/actions/workflows/github-code-scanning/codeql)
[![OpenSSF Scorecard](https://api.scorecard.dev/projects/github.com/TheCleaners/waybox/badge)](https://scorecard.dev/viewer/?uri=github.com/TheCleaners/waybox)
[![license: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)

A \*box-style (minimalist) Wayland compositor modeled on Openbox.

![A 50-second tour with the Onyx-Citrus theme: the root menu, server-side titlebars, tiling with Super+arrows, the window menu and rolling a window up, desktops shown in Waybar, the Alt+Tab switcher, and wbconf](screenshots/tour.gif)

This is the [TheCleaners](https://github.com/TheCleaners/waybox) fork of
[wizbright/waybox](https://github.com/wizbright/waybox). It began as a
crash-fixing pass and grew into a C++20 rework that adds a native root menu,
server-side decorations, Openbox theming, an Alt+Tab switcher and a settings
GUI. It still reads Openbox-style `rc.xml`, `menu.xml` and `themerc` files.
For background, see
[wizbright/waybox#48](https://github.com/wizbright/waybox/issues/48).

- [Features](#features)
- [Building](#building)
- [Running](#running)
- [Configuration](#configuration)
- [Screenshots](#screenshots)
- [Companion programs](#companion-programs)
- [Contributing](#contributing)

## Features

### Window management

- **Server-side decorations**: themed titlebars, borders and buttons, with
  resize cursors and grab borders. Client-side decorations are respected, and
  decorations can be toggled per window or set with an app rule.
- **Native root menu**: right-click the desktop. It is built from `menu.xml`,
  with an applications menu, submenus, pipe menus, icons and keyboard
  navigation. You can hand it off to an external launcher such as rofi
  instead.
- **Virtual desktops** as in Openbox: `<desktops>` in `rc.xml`, the
  `GoToDesktop`, `SendToDesktop` and `ToggleOmnipresent` actions
  (Ctrl+Alt+Left/Right, Shift+Alt+Left/Right and Super+F1–F4 by default),
  and a `<desktop>` app rule. Alt+Tab stays on the current desktop, and
  focusing a window from a taskbar goes to its desktop. Panels see and switch
  desktops through `ext-workspace-v1` (Waybar's `ext/workspaces` module).
- **X11 programs** through Xwayland, started on first use: Steam, Wine,
  older toolkits. X11 windows get the same frames, placement, desktops,
  focus and actions as Wayland ones; dialogs open centered over their parent,
  and menus and tooltips appear where the program puts them. Turn it off
  with `<xwayland enabled="no"/>`.
- **Window menu**: right-click a title bar or press Alt+Space to send the
  window to another desktop, minimize, maximize, move, resize, roll it up or
  close it.
- **Alt+Tab switcher** with an on-screen list, in most-recently-used order.
- **Openbox themes** (`themerc`) with per-place fonts.
- **Edge tiling**: drag a window to a monitor edge to tile it to the left or
  right half, a corner quarter, or maximized at the top, with a preview of
  where it goes. Dragging it away restores its size. Super+arrows do the
  same from the keyboard (`SnapToEdge`); `<waybox><edgeTiling>` turns it off.
- **Placement and snapping**: new windows open on the monitor with the
  pointer; Smart, Center or UnderMouse placement; snapping
  to edges and other windows; maximizing that respects panels; separate
  horizontal and vertical maximize; shading.
- **Bindings and rules**: Openbox key chains, mouse/context bindings,
  Alt+drag to move or resize, and per-application rules (position, size,
  state, focus, decorations, desktop).
- **Screen locking** with swaylock or any other `ext-session-lock-v1` locker.
  While locked, every output is covered, compositor bindings are off, and
  only the locker gets input. If the locker crashes, the screen stays locked
  and blank until a new locker unlocks it. The lock screen is opaque by
  design; for a blurred-desktop look, give swaylock a blurred screenshot
  (`grim - | magick - -blur 0x8 /tmp/lock.png && swaylock -i /tmp/lock.png`).
- **wbconf**: a GTK4 settings tool in the style of obconf, with a live theme
  preview. Its History lists past saves with what each changed, and can undo
  any of them.

### Protocols

| Area | Protocols |
|---|---|
| Displays | `wlr-output-management` (wlr-randr, kanshi), per-monitor settings in `rc.xml` (`<waybox><outputs>`), `wp-fractional-scale` (sharp text in foot and others at 1.25×, 1.5× and so on), `xdg-output`, `gamma-control`, `output-power-management` (screens off when idle: `swayidle timeout 600 'wlopm --off \*' resume 'wlopm --on \*'`) |
| Shell | `xdg-shell`, `xdg-decoration`, `layer-shell`, `xdg-activation`, `xdg-toplevel-icon`, `xdg-dialog` (modal dialogs take focus from their window), `xdg-foreign` (dialogs of other programs, such as portal file choosers, centered over their window), `xdg-toplevel-drag` (browser tabs torn off into a window follow the pointer), `xdg-toplevel-tag` (rules can match a window's stable tag), `xdg-system-bell` (a flash and/or a command, if set), `xdg-session-management` (windows of programs that ask reopen where they were; opt out with `<sessionRestore enabled="no"/>`) |
| Security | `ext-session-lock` (swaylock); virtual keyboard and pointer, ignored while locked by default (`<virtualInput>`); `security-context` (programs in Flatpak and other sandboxes don't get capture, input injection, background clipboard, window control, layer-shell, locking or output control) |
| Taskbars | `wlr-foreign-toplevel-management`, `ext-foreign-toplevel-list`, `ext-workspace` (desktops in Waybar) |
| Input | touchscreens (touch for programs that use it; elsewhere, and on titlebars and menus, a finger works as the pointer), `pointer-gestures` (touchpad swipe, pinch and hold reach the window under the pointer), `pointer-constraints`, `relative-pointer` (pointer lock for games, held only while the window has keyboard focus), `pointer-warp` (a window with the pointer in it may move it within itself); `text-input-v3` and `input-method-v2` (input methods such as fcitx5 and ibus, with their candidate popups at the text cursor; wbconf can start one and set the variables programs need: `<waybox><inputMethod>`) |
| Clipboard | `primary-selection`, `ext-data-control`, `wlr-data-control` (clipboard managers such as cliphist and clipman) |
| Capture | `ext-image-copy-capture` (grim, screen recorders), with whole outputs and single windows as sources (window capture needs wlroots 0.20); `wlr-screencopy` for older tools |
| X11 | Xwayland (lazy start, `DISPLAY` exported to the session) |
| Graphics | `alpha-modifier` (a program sets a surface's opacity), `linux-dmabuf` v4, `linux-drm-syncobj` (explicit sync, on the DRM backend), `drm-lease` (VR headsets for SteamVR and Monado; headsets are kept off the desktop), `tearing-control` (fullscreen games with vsync off; opt-in: `<waybox><tearing allow="yes"/>`) |
| Color | `color-management`, `color-representation`, and HDR10 output (`<waybox><hdr>`), with the Vulkan renderer (the default on real displays) and wlroots 0.20 |
| Keyboard shortcuts | `keyboard-shortcuts-inhibit` and, for X11 programs, `xwayland-keyboard-grab` (VM viewers, remote desktops and games that grab the keyboard take Alt+Tab and the like while focused; Super+Escape takes them back) |
| Other | `wl_fixes` v2 (clients can free registries, and acknowledge removed globals such as unplugged outputs instead of risking a disconnect), `presentation-time`, `viewporter`, `single-pixel-buffer`, `content-type`, `cursor-shape`, `idle-notify`, `idle-inhibit` |

### Robustness

The code is C++20, with RAII wrappers around wlroots listeners. Debug builds
run with AddressSanitizer and UndefinedBehaviorSanitizer. Unit tests and
headless integration tests run in CI.

## Building

You need Meson (or muon), a C++20 compiler and wlroots 0.19 or 0.20, plus
the libraries below. librsvg (SVG menu icons), GTK4 and JSON-GLib (wbconf),
LuaJIT or Lua 5.4+ (scripting, see `waybox-lua(5)`), gettext (translations),
scdoc and Texinfo (the manuals) and Xwayland (X11 programs, needed at run time
only) are optional: `meson setup` ends with what it left out and why. Waybox
builds and runs on Linux and FreeBSD.

**Debian / Ubuntu**

```sh
sudo apt install meson ninja-build g++ pkg-config libwlroots-0.20-dev \
  libwayland-dev wayland-protocols libxkbcommon-dev libxml2-dev libevdev-dev \
  libinput-dev libcairo2-dev libpango1.0-dev librsvg2-dev libgtk-4-dev \
  libjson-glib-dev libluajit-5.1-dev gettext scdoc texinfo xwayland
```

**Alpine**

```sh
apk add meson g++ wlroots-dev wayland-dev wayland-protocols libxkbcommon-dev \
  libxml2-dev libevdev-dev libinput-dev cairo-dev pango-dev librsvg-dev \
  gtk4.0-dev json-glib-dev luajit-dev gettext scdoc texinfo xwayland
```

**FreeBSD**

```sh
pkg install meson ninja pkgconf wlroots020 wayland wayland-protocols \
  libxkbcommon libxml2 libevdev evdev-proto libinput cairo pango librsvg2-rust \
  gtk4 json-glib luajit-openresty gettext-tools scdoc texinfo xwayland
```

Then build and test:

```sh
meson setup build
ninja -C build
meson test -C build
```

| Option | Effect |
|---|---|
| `-Dbuildtype=release` | Optimized build. Sanitizers are on by default only for debug builds. |
| `-Dsanitize=enabled\|disabled` | Force ASan and UBSan on or off. |
| `-Dwlroots-version=0.19` | Pick a specific wlroots when several are installed. |
| `-Dsvg=disabled`, `-Dwbconf=disabled`, `-Dlua=disabled` | Skip the optional pieces. |
| `-Dman-pages=disabled`, `-Dinfo=disabled` | Skip the manual pages (scdoc) or the Texinfo manual (makeinfo). |
| `-Dtests_only=true` | Build only the unit tests, which don't need wlroots. |

## Running

`ninja -C build install` installs a `waybox` session script and a
`waybox.desktop` session entry. Start `waybox` from a TTY, or choose Waybox
in your display manager. To try it inside another Wayland session without
installing, give it the configuration files too:

```sh
WB_RC_XML=data/rc.xml WB_MENU_XML=data/menu.xml TERMINAL=foot build/waybox/waybox
```

Default bindings (from [`data/rc.xml`](data/rc.xml)):

| Binding | Action |
|---|---|
| Right-click desktop | Root menu |
| <kbd>Alt</kbd>+<kbd>Tab</kbd> / <kbd>Alt</kbd>+<kbd>Shift</kbd>+<kbd>Tab</kbd> | Next / previous window |
| <kbd>Alt</kbd>+left-drag / right-drag | Move / resize window |
| <kbd>Alt</kbd>+<kbd>F4</kbd> | Close window |
| <kbd>Super</kbd>+<kbd>M</kbd> / <kbd>Super</kbd>+<kbd>Shift</kbd>+<kbd>M</kbd> | Iconify / toggle maximize |
| <kbd>F11</kbd> | Fullscreen |
| <kbd>Super</kbd>+<kbd>S</kbd> / <kbd>Super</kbd>+<kbd>Shift</kbd>+<kbd>S</kbd> | Shade / unshade |
| <kbd>Super</kbd>+<kbd>T</kbd> | Toggle decorations |
| <kbd>Super</kbd>+<kbd>Return</kbd> | Terminal (`$TERMINAL`) |
| <kbd>Alt</kbd>+<kbd>F2</kbd> | Launcher (`rofi -show drun`) |
| <kbd>Print</kbd> | Screenshot (grim) |
| <kbd>Super</kbd>+<kbd>C</kbd> | Reload configuration |
| <kbd>Ctrl</kbd>+<kbd>Escape</kbd> | Exit Waybox |

### Multiple GPUs

Waybox drives displays on every GPU and draws the desktop on the first one
it opens. To choose the GPUs, or their order, put this in
`~/.config/waybox/environment`:

```sh
export WLR_DRM_DEVICES=/dev/dri/card0:/dev/dri/card1
```

## Configuration

Waybox reads `rc.xml`, `menu.xml`, `environment` and `autostart` from
`$XDG_CONFIG_HOME/waybox/` (normally `~/.config/waybox/`). For any file not
found there, it uses the system copy in `<sysconfdir>/xdg/waybox/`, which is
installed from [`data/`](data). Your `environment` is read after the system's,
so it needs only what differs. To use your Openbox configuration, copy its
`rc.xml` and `menu.xml` there.

The [manual and the manual pages](https://github.com/TheCleaners/waybox/wiki)
are on the wiki too; `waybox(5)` describes the settings and actions.

The format follows Openbox. A `<waybox>` block holds settings specific to this
fork: menu behavior, switcher options, titlebar sizing, and optionally
programs to start with the session (restarted if they crash) and switching
the screens off when idle. The shipped
[`rc.xml`](data/rc.xml) is commented throughout. To edit settings in a GUI,
run `wbconf` or open it from the root menu.

### Scripting

Waybox listens on a socket (`$WAYBOX_SOCK`, reachable only by your own
programs; `<waybox><ipc enabled="no"/>` turns it off) for one JSON object per
line: list windows, desktops and outputs, run any rc.xml action, and
subscribe to events (windows opening, closing, focused or retitled; desktop
switches; outputs; reloads). A request's `"id"` comes back in its reply; picks answer when
the click comes, after any requests sent behind them. Whatever reaches the socket acts as you
(an Execute action runs any command), so don't pass it into a sandbox;
while the screen is locked, it refuses actions, anything that runs
or restarts a program, and anything shown on screen (an on-screen display,
monitor names, a menu preview, a pick); queries and subscriptions go on.
`waybox-msg` does it from the shell:

```sh
waybox-msg get_windows | jq -r '.windows[] | .app_id + "  " + .title'
waybox-msg action GoToDesktop to=2
waybox-msg action Close window=app_id:foot
waybox-msg identify                    # each monitor's name, large, on it
waybox-msg pick_color                  # the color you click next (Escape cancels)
waybox-msg pick_window                 # the window you click next: its app id, title, tag
waybox-msg restart_program mako        # a startup program stopped, then started again
waybox-msg reconfigure                 # rc.xml read again; says why if it can't be
waybox-msg subscribe window,desktop    # one event per line, as they happen
waybox-msg subscribe bell              # each ring of the bell, and what it showed
```

From Python, the `waybox` module (installed with Waybox, standard library
only):

```python
import waybox

with waybox.connect() as wb:
    for w in wb.windows():
        print(w["app_id"], w["title"])
    wb.focus("app_id:foot")
    wb.go_to_desktop(2)

for event in waybox.subscribe(["window"]):
    print(event["change"], event["window"]["app_id"])
```

Only the user running Waybox can connect. See [`waybox/ipc.h`](waybox/ipc.h)
for the requests.

## Screenshots

Shown with the Onyx-Citrus Openbox theme. The tour and these stills come
from [`tools/record-tour.py`](tools/record-tour.py), which runs a private
headless Waybox, drives it with `wlrctl` and `wtype`, and captures it with
`grim`. Run it again after UI changes; `--theme` picks another theme.

![Two tiled foot windows with server-side titlebars, Waybar with desktops and a taskbar, and wbconf with its live theme preview](screenshots/desktop.png)

| Root menu | Alt+Tab switcher |
|---|---|
| ![The root menu, opened by right-clicking the desktop](screenshots/menu.png) | ![The Alt+Tab switcher](screenshots/alttab.png) |

![wbconf searching its settings for "night": wlsunset, to start with the session](screenshots/wbconf-search.png)

More, in high resolution: the [gallery](doc/gallery.md).

## Companion programs

Like Openbox, Waybox leaves most desktop functions to separate programs.
wbconf sets them up from integration files: a program's package can ship
one, and [waybox-integrations](https://github.com/TheCleaners/waybox-integrations)
has files for programs whose packages don't yet.

| Purpose | Programs |
|---|---|
| Panel | [Waybar](https://github.com/Alexays/Waybar), [yambar](https://codeberg.org/dnkl/yambar) |
| Dock | [Cairo-Dock](https://github.com/dkondor/cairo-dock-core/) (Wayland port), [LavaLauncher](https://sr.ht/~leon_plickat/LavaLauncher/) |
| Wallpaper | [swaybg](https://github.com/swaywm/swaybg), [wpaperd](https://github.com/danyspin97/wpaperd), [hyprpaper](https://github.com/hyprwm/hyprpaper); the default `autostart` runs `waybox-wallpaper`, which shows a random image with whichever is installed |
| Displays | [wlr-randr](https://sr.ht/~emersion/wlr-randr/), [kanshi](https://sr.ht/~emersion/kanshi/) (profiles) |
| Launcher | [rofi-wayland](https://github.com/lbonn/rofi) or any dmenu-like tool |
| Notifications | [mako](https://wayland.emersion.fr/mako/) |
| Password prompts | a polkit agent, e.g. KDE's, GNOME's or [lxqt-policykit](https://github.com/lxqt/lxqt-policykit); the default `autostart` starts the first one installed |
| Clipboard | [wl-clipboard](https://github.com/bugaevc/wl-clipboard) |
| Screenshots | [grim](https://git.sr.ht/~emersion/grim) + [slurp](https://github.com/emersion/slurp), saved in your pictures folder with [xdg-user-dirs](https://www.freedesktop.org/wiki/Software/xdg-user-dirs/), else in your home folder |
| Screen recording | [wf-recorder](https://github.com/ammen99/wf-recorder) |

## Contributing

Issues and pull requests are welcome at
[TheCleaners/waybox](https://github.com/TheCleaners/waybox). Maintenance time is
limited, so a focused PR with a test is the easiest thing to merge. See
[CONTRIBUTING.md](CONTRIBUTING.md).

## Credits

[@wizbright](https://github.com/wizbright) created Waybox.
[@keithbowes](https://github.com/keithbowes) did much of the later wlroots
porting and protocol work. The original lives at
[wizbright/waybox](https://github.com/wizbright/waybox).
