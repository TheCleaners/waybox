waybox(5)

# NAME

waybox - Waybox configuration: rc.xml, menu.xml and themes

# DESCRIPTION

Waybox reads Openbox's configuration formats. *rc.xml* holds settings,
bindings and per-application rules; *menu.xml* defines the root menu; a
theme (*themerc*) styles window frames, menus and the window switcher. See
*waybox*(1) for where these files are looked up.

Waybox supports the subset of Openbox's settings described here and ignores
the rest, so an Openbox *rc.xml* can be used as it is. Settings specific to
Waybox live in a *<waybox>* block, which Openbox ignores.

Run the *Reconfigure* action, or send *SIGUSR2* to Waybox, to apply changes
without restarting.

A file with an XML error (a missing quote, an unescaped *&*) is not read at
all. Waybox reports the file, line and error in its log and, when
*notify-send* is installed, as a notification. On *Reconfigure* it keeps the
current settings; at startup it uses the default configuration until the
file is fixed. An empty *rc.xml* simply has no settings.

Boolean values are written *yes* or *no* (*true*/*false* and *1*/*0* work
too).

# RC.XML

The root element is *<openbox_config xmlns="http://openbox.org/3.4/rc">*.

## Theme

```
<theme>
  <name>Onyx-Citrus</name>
  <titleLayout>NLIMC</titleLayout>
  <icons>Papirus</icons>
  <font place="ActiveWindow">
    <name>Sans</name><size>10</size><weight>bold</weight>
  </font>
</theme>
```

*<name>* is an Openbox theme (see *THEMES*). *<font>* sets the font for a
_place_: *ActiveWindow*, *InactiveWindow*, *MenuHeader*, *MenuItem* or
*ActiveOnScreenDisplay* (the window switcher). *<weight>* is *bold* or
*normal*, as in Openbox, or another weight: *thin*, *extralight*, *light*,
*medium*, *semibold*, *extrabold*, *black* (or a number, 100 to 1000).
*<slant>* is *italic* (or *oblique*) or *normal*, as in Openbox. *<width>*
is Waybox's own (Openbox ignores it): *condensed*, *semicondensed*,
*expanded* and the like, drawn where the font has them.

*<titleLayout>* lays out the titlebar, as in Openbox: *N* the window's icon,
*L* the title, *I* iconify, *M* maximize, *C* close, *S* shade (roll up or
down), *D* on all desktops (or only this one); letters before *L* go to its
left, the rest to its right (default *NLIMC*). The icon is the one
the program sets, else its desktop file's, else its app ID as an icon name.

*<icons>* is Waybox's own: the icon theme for menus, titlebars and the
window switcher, a folder's name under _icons_ in the XDG data folders.
Without it, only _hicolor_'s icons show (the theme every other falls back
to); Waybox doesn't read other programs' settings for it. wbconf's
Appearance page sets it with the theme GTK programs use.

## Desktops

```
<desktops>
  <number>4</number>
  <names><name>web</name><name>code</name></names>
  <popupTime>875</popupTime>
</desktops>
```

The number of virtual desktops (default 4) and, optionally, their names.
Unnamed desktops are called "Desktop _N_". Panels can show and switch
desktops through the ext-workspace protocol.

*popupTime* is how long, in milliseconds, the desktop's name shows in the
middle of the monitor after switching (default 875, as in Openbox); *0*
turns it off.

*perMonitor* (a Waybox extension) set to *yes* gives each monitor its own
current desktop: switching desktops changes only the monitor of the
focused window (or, with none, the pointer's); a new window opens on the
desktop its monitor shows, and a window moved to another monitor takes
the desktop that one shows. Off (the default, as in Openbox), every
monitor shows the same desktop.

## Placement and margins

```
<placement><policy>Smart</policy></placement>
<margins><top>0</top><bottom>0</bottom><left>0</left><right>0</right></margins>
```

*<policy>* is where new windows go: *Smart* (avoid other windows, the
default), *Center* or *UnderMouse*. New windows open on the monitor with the
pointer (X11 windows start from the position they ask for); a dialog opens
centered over its parent window. *<margins>* keeps
space free at the screen edges, in pixels, in addition to the space panels
reserve.

## Keyboard

```
<keyboard>
  <xkb>
    <layout>us,de</layout>
    <options>grp:alt_shift_toggle</options>
  </xkb>
  <keybind key="W-Return">
    <action name="Execute"><execute>foot</execute></action>
  </keybind>
</keyboard>
```

*<xkb>* sets the keyboard with *<layout>*, *<variant>*, *<model>*,
*<options>* and *<rules>* (see *xkeyboard-config*(7)); the *XKB_DEFAULT_\**
environment variables work too. *Reconfigure* applies a changed layout to
the connected keyboards.

*<keybind>* binds a key to one or more actions, run in order. The *key*
attribute is a key name (an XKB keysym such as *Return*, *F4* or *a*)
preceded by modifiers joined with *-*: *A* (Alt), *C* (Ctrl), *S* (Shift),
*W* (Super), *Caps*, *Mod2*, *Mod3* and *Mod5*. For example *C-A-Left*.
Openbox's other names for them work too (*Alt*, *Mod1*, *M* and *Meta*;
*Control*; *Shift*; *Super*, *Mod4*, *H* and *Hyper*), in any case. A key with
a word Waybox doesn't know isn't bound, and the log says so.

A *<keybind>* containing other *<keybind>* elements is a key chain: press
the outer key, then one of the inner ones. Any other key cancels the chain.

*repeat="yes"* (Waybox's own) on a *<keybind>* runs its actions again and
again while the key is held, at the keyboard's repeat rate.

## Mouse

```
<mouse>
  <context name="Root">
    <mousebind button="Right" action="Press">
      <action name="ShowMenu"><menu>root-menu</menu></action>
    </mousebind>
  </context>
  <context name="Titlebar">
    <mousebind button="Left" action="DoubleClick">
      <action name="ToggleMaximize"/>
    </mousebind>
  </context>
</mouse>
```

*<mousebind>* runs actions on a mouse event, in a *<context>*: where the
pointer is.

*button* is *Left*, *Middle*, *Right*, or *Up* and *Down* for the scroll
wheel (or X11's *Button1* to *Button5*, *Button8* and *Button9*),
optionally with modifiers as for keys (e.g. *A-Left*). Caps Lock and
Num Lock don't matter.

*action* is the event:

[[ *Event*
:[ *When*
|  *Press*
:[ the button is pressed
|  *Release*
:[ the button is released
|  *Click*
:[ released without dragging
|  *DoubleClick*
:[ a second click within half a second, on the same window
|  *Drag*
:[ moved 8 pixels with the button held

A scroll-wheel notch is a *Press* and a *Click* of *Up* or *Down*. Touchpad
scrolling is not.

The contexts are:
- *Root*: the empty desktop.
- *Desktop*: the empty desktop, and also desktop surfaces, which are the
  background and bottom layers. A desktop-icon program (pcmanfm-qt's desktop,
  xfdesktop) draws there, as do wallpaper programs that take input.
- *Client*: inside a window.
- *Titlebar*.
- *Icon*: the window icon in the titlebar.
- *Top*, *Bottom*, *Left* and *Right*: the borders of a window with a
  server-side frame.
- *Frame*: anywhere on a window.

*Desktop* bindings on a desktop program behave as in Openbox:
- **They run, and the program still gets the click**, as a window does for
  *Client* bindings. A configuration from Openbox, with *Focus*, *Raise* or
  desktop switching on the wheel in *Desktop*, leaves desktop icons working.
- **A binding that opens a menu (*ShowMenu*) is the exception:** that click
  goes to the menu only, so the program doesn't open its own under it. To
  keep the root menu on right-click with a desktop-icon program running,
  bind *ShowMenu* in *Desktop*.

A *Root* binding leaves desktop programs alone.

For a window context, the window is focused before the actions run. Clicks on
panels go to the panel, and the titlebar buttons work on their own; without an
*Icon* binding, clicking the icon opens the window menu.

Without any binding, dragging a titlebar or border moves or resizes the
window, and so do Alt+left-drag and Alt+right-drag anywhere on a window. A
*Press* binding takes the press over from these; other events add to them.

*<libinput>* inside *<mouse>* configures pointing devices (also on
*Reconfigure*; a setting left out goes back to the device's default):

[[ *Element*
:[ *Values*
|  *<accelProfile>*
:[ *adaptive*, *flat* or *none*
|  *<accelSpeed>*
:[ -1.0 to 1.0
|  *<clickMethod>*
:[ *buttonAreas*, *clickfinger* or *none*
|  *<scrollMethod>*
:[ *twofinger*, *edge*, *button* or *none*
|  *<scrollButton>*
:[ an evdev button name, e.g. *BTN_MIDDLE*
|  *<tapButtonMap>*
:[ *lrm* or *lmr*
|  *<calibrationMatrix>*
:[ six numbers
|  *<tap>*, *<tapDrag>*, *<tapDragLock>*, *<naturalScroll>*, *<leftHanded>*,
   *<middleEmulation>*, *<disableWhileTyping>*, *<disableWhileTrackpointing>*,
   *<scrollButtonLock>*
:[ *enabled* or *disabled*

## Applications

```
<applications>
  <application class="firefox">
    <desktop>2</desktop>
    <maximized>yes</maximized>
  </application>
</applications>
```

Rules for windows, applied when a window opens. The first matching rule
applies. *class* and *name* match the Wayland app ID (for X11 programs, the
WM_CLASS class); *title* matches the window title; *tag* matches the stable
name a program gives a window (xdg-toplevel-tag, such as "preferences" or
"player"), and never matches a window without one. Patterns may contain
*\** and *?*; omitted attributes match anything.

*match="regex"* (Waybox's own) reads the rule's patterns as POSIX extended
regular expressions, as *egrep* does: found anywhere in the text, unless
anchored with *^* and *$*. *match="iregex"* ignores case too.

[[ *Element*
:[ *Effect*
|  *<x>* and *<y>* in *<position>*
:[ position, relative to the usable area: pixels from its left or top;
   negative, from its right or bottom; _N_*%* of its width or height; or
   *center*
|  *<monitor>* in *<position>*
:[ the monitor to open on: a number (1 is the leftmost), a name (*DP-1*),
   *mouse* (the pointer's), *active* (the focused window's) or *primary*
   (the first)
|  *<width>* and *<height>* in *<size>*
:[ size of the window contents
|  *<maximized>*, *<fullscreen>*
:[ open maximized or fullscreen
|  *<iconic>*
:[ open minimized
|  *<focus>*
:[ whether the window gets focus when it opens
|  *<decor>*
:[ server-side decorations on or off
|  *<desktop>*
:[ the desktop to open on (1, 2, ...), or *all*
|  *<layer>*
:[ *above* (always on top), *normal* or *below* (always on bottom)
|  *<private>*
:[ Waybox's own: *yes* keeps the window out of what assistants capture and
   its title from them; *no* shows it even if its program asks to be kept
   private. The first matching rule that has it decides, even after
   another rule applied

## Waybox extensions

```
<waybox>
  <menu source="builtin" submenuOpen="hover" hoverDelay="100" wrap="yes" icons="yes"/>
  <switcher order="mru" osd="yes" wrap="yes" icons="yes" close="yes"
            closeKey="Delete" killKey="S-Delete"/>
  <startup>
    <program name="panel">waybar</program>
  </startup>
  <idle screenOff="600"/>
  <edgeTiling enabled="yes" range="10"/>
  <sessionRestore enabled="yes"/>
  <activation focus="smart"/>
  <titlebar paddingY="2" buttonSize="0" resizeGrab="8"/>
  <virtualInput allow="unlocked"/>
  <xwayland enabled="yes"/>
  <bell flash="yes" command="paplay /usr/share/sounds/freedesktop/stereo/bell.oga"/>
  <osd position="bottom" opacity="90" cornerRadius="8"/>
  <hdr outputs="HDMI-A-1"/>
  <cursor theme="Adwaita" size="32"/>
  <outputs>
    <output name="HDMI-A-1" mode="3840x2160@60" scale="1.5" position="0,0"/>
    <output make="Dell Inc." serial="ABC123" position="2560,0"/>
  </outputs>
</waybox>
```

*<menu>*
	*source* is *builtin* (the native menu, default) or a command to run
	instead, such as *rofi -show drun*. *submenuOpen* is *hover* or
	*click*. *hoverDelay*: with *hover*, how long the pointer rests on a
	submenu's entry before it opens, in milliseconds (default 100; *0*
	opens it at once). *wrap*: keyboard navigation wraps at the ends.
	*icons*: show item icons from the icon theme.

*<switcher>*
	The Alt+Tab switcher lists windows on the current desktop. *order*:
	*mru* (most recently used first, the default), *stacking* (top to
	bottom), or *spatial* (monitor by monitor, then by position, left to
	right and top to bottom); Alt+Tab goes to the next window in that order.
	*osd*: show the list while the modifier is held (otherwise, switch at
	once). *wrap*: cycling wraps at the ends. *icons*: each window's icon
	beside its title (default *yes*). *close*: windows closed from it
	(default *yes*). While the list is shown, the window it would pick is
	outlined (white, black, white, 6 px around its frame, as Openbox's).
	It's shown for a single window too. A click on a row picks that
	window. With *close*: *closeKey* (default *Delete*) asks the selected
	window to close, and *killKey* (default *S-Delete*) ends its program
	(*Kill*): keys as *<keybind>* writes them, the switcher's own modifier
	left out (held anyway), *none* for no key. The list stays, without a
	window that went. A window asked to close is pinged too: one that
	doesn't answer in 2.5 s is marked "not responding", and *closeKey*
	pressed again on it ends its program (at once); one that answers
	(asking to save, say) is only asked again. A row says how it goes:
	"closing…", then, still there after 3 s, "didn't close"; "ending…"
	after *killKey*, then, still there after 2 s, "didn't end", when
	either key forces it (SIGKILL). A click on a row's × (on the selected
	row and the one under the pointer) does as *closeKey*; Shift-click, as
	*killKey*.

*<startup>*
	Programs to start with the session, one *<program>* each, its text the
	command (run with *sh -c*). *name* is what it's known by (default: the
	command's program; each name once). *enabled="no"* leaves it out.
	*restart*: start it again if it crashes (default *yes*), waiting longer
	each time, and giving up after 5 crashes in a minute. *Reconfigure*
	starts, stops or restarts only what changed.

*<idle>*
	*screenOff*: switch the screens off after this many seconds without
	input, up to 86400 (a day); the next key press or pointer movement
	switches them back on. A program that asks to keep them on (a video
	player) does. *0*, or unset: never.

*<inputMethod>*
	*command* is an input method (IBus, Fcitx 5) to start and keep running.
	Each *<env name="*_NAME_*" value="*_VALUE_*"/>* in it is an environment
	variable for the programs Waybox starts, such as *XMODIFIERS*.

*<scripts>*
	Lua scripts to load, one *<script>* each, and *budget*, the
	milliseconds a call into one may take (default 10, at most 1000). See
	*waybox-lua*(5).

*<edgeTiling>*
	Dragging a window to a monitor edge tiles it: the left or right half,
	a quarter near a corner, or maximized at the top edge. A preview shows
	where it will go. Dragging a tiled window away restores its size.
	*enabled="no"* turns it off.
	*range* is how close to the edge the pointer must be, in pixels. Only
	outer edges count, not the edges between two monitors.

*<activation focus="smart|always|never"/>*
	A window asking to be shown (xdg-activation; X11's \_NET\_ACTIVE\_WINDOW),
	as a browser does for a link opened in another program. *smart* (the
	default): shown if it's on the current desktop and the request came
	from your input (a click, a key; X11 requests count as yours);
	otherwise marked urgent. *always*: shown, switching desktops (still
	only for requests from your input). *never*: only marked. An urgent
	window's desktop is urgent to panels (ext-workspace: Waybar colors
	it) until the window is focused; *<If><urgent>* matches it, and
	*get_windows* says so. An X11 window's urgency hint marks it too.

*<sessionRestore>*
	Programs that ask (xdg-session-management) get their windows back at
	the size and place they had, on the same monitor if it's there, and
	maximized or fullscreen if they were. Recovering from a crash or
	restoring a session also brings back each window's desktop; a program
	simply started again opens on the desktop shown. A rule in
	*<applications>* still wins. The state is kept in
	_$XDG_STATE_HOME/waybox/sessions.json_ (normally
	_~/.local/state/waybox_); sessions unused for 90 days are forgotten.
	*enabled="no"*: nothing is kept or restored.

*<titlebar>*
	Server-side decoration sizes in pixels: *paddingY* (above and below the
	title), *buttonSize* (0 picks one from the title height) and
	*resizeGrab* (an invisible border for resizing).

*<virtualInput>*
	Input from virtual keyboards and pointers (*wtype*, *wlrctl*, on-screen
	keyboards, remote-desktop tools). *allow* is *unlocked* (default:
	ignored while the screen is locked), *always* or *never*.

*<ipc>*
	*enabled="no"* turns the scripting socket off (*$WAYBOX_SOCK*, which
	*waybox-msg* and wbconf's previews use). On by default; only your own
	programs can reach it.

*<shortcutsInhibit>*
	*allow*: a focused program that asks (a virtual machine viewer, a remote
	desktop) gets the keys Waybox's bindings would take, until
	Super+Escape (default *yes*).

*<tearing>*
	*allow*: a fullscreen game that asks shows its frames without waiting
	for the display's refresh, for less latency, with tearing (default
	*no*). It needs the GPU's and the driver's support.

*<xwayland>*
	*enabled*: run X11 programs through Xwayland, started when the first
	one connects (default *yes*).

*<osd>*
	The on-screen displays: the window switcher, the desktop name, the
	bell's note and *wb.osd*'s messages. Each attribute is optional; unset,
	the theme decides (see *THEMES*).
	- *position*: *center* (default), *top* or *bottom* of the monitor (a
	  tenth of its height in from the edge). Identify always shows in the
	  middle.
	- *opacity*: percent, 10 to 100.
	- *cornerRadius*: pixels, 0 to 64.
	- *bg*, *text*, *border*: *#rrggbb* or *#rrggbbaa*, over the theme's.
	The font is *<theme><font place="ActiveOnScreenDisplay">*.

*<bell>*
	What a program ringing the bell (a terminal's \\a, a toolkit's error
	beep) does; nothing unless set.
	- *flash*: *yes* (or *window*) flashes the window that rang; *border*
	  only its edges, *width* pixels thick (1 to 64, default 4); *screen*
	  the whole monitor; *osd* shows a note naming the window instead of
	  flashing; *no*. A ring from no window flashes the monitor under the
	  pointer.
	- *color*: *#rrggbb* or *#rrggbbaa* (default *#ffffff80*).
	- *duration*: milliseconds each flash lasts, 50 to 2000 (default 150);
	  for *osd*, how long the note shows, up to 10000 (default 1500).
	- *count*: flashes per ring, 1 to 5 (default 1).
	- *command*: run it (through *sh*), at most once per quick burst of
	  rings.

	Flashes never start more than 3 times a second, whatever the settings:
	a ring while the bell is still showing, or too soon after the last
	that counted, does nothing at all (no flash, command, script or
	event); the next that counts says how many there were. A Lua *bell*
	policy can decide ring by ring (see *waybox-lua*(5)).

*<cursor>*
	The pointer: *theme* (a cursor theme's folder name, such as Adwaita)
	and *size* (8 to 512). Waybox draws it for itself, for programs that
	ask it to (most do: GTK 4, Qt 6, Firefox, Chromium) and for X11
	programs; programs started afterwards get *XCURSOR_THEME* and
	*XCURSOR_SIZE* to match. Applied at once on Reconfigure. Unset, the
	*XCURSOR_THEME* and *XCURSOR_SIZE* Waybox was started with apply, else
	the default theme at 24. A theme with no cursors of its own or through
	what it inherits (a "default" whose *index.theme* inherits nothing,
	say) is logged as an error, and Adwaita (or another installed cursor
	theme) is used instead. wbconf's pointer settings write the theme and
	size together, and GTK's own setting with them.

*<hdr>*
	*outputs* lists outputs (by name, separated by spaces) to drive in
	HDR10: BT.2020 primaries and the PQ transfer function, 10 bits per
	channel. It needs the Vulkan renderer (the default on real displays;
	see *WLR_RENDERER* in *waybox*(1)) and an output that supports HDR10; otherwise, or if the output refuses it,
	the output stays in SDR and the log says why. Color-managed programs
	(see *waybox*(1)) then show HDR content on it.

*<outputs>*
	Monitor settings, one *<output>* per monitor. An *<output>* matches
	by *name* (the connector, as *wlr-randr* shows it), or by *make*,
	*model* and *serial*: every one given must match. The first matching
	*<output>* applies. Its settings, all optional:

	*mode* _WIDTHxHEIGHT_[*@*_HZ_], e.g. *3840x2160@60*. Without a rate,
	the highest at that size; otherwise the closest.

	*scale* (e.g. *1.5*), *position* _X_*,*_Y_ (in the layout, after
	scaling), *transform* (*normal*, *90*, *180*, *270*, *flipped*,
	*flipped-90*, *flipped-180*, *flipped-270*), *adaptiveSync*
	(*yes*|*no*), *enabled* (*yes*|*no*).

	Without an *<output>*, a monitor gets its preferred resolution at the
	highest refresh rate it offers there, a scale for its pixel density,
	and a place to the right of the others. A mode the monitor refuses
	falls back to its preferred mode.

	The settings apply when a monitor is connected and on *Reconfigure*,
	except that a monitor an output-management program (kanshi,
	wlr-randr) has changed keeps those changes for the session.

# ACTIONS

Actions appear in key bindings, mouse bindings and menu items as
*<action name="*_Name_*">*, with options as child elements. Actions that
act on a window use the focused one. Names work in any case; the log names
an action Waybox doesn't have, which is ignored.

*Execute*
	Run *<execute>* (or *<command>*) with *sh -c*.

	When a key, a mouse button or a menu item starts the command and it
	fails within 2 seconds, a notification names the key or item, the
	program (never its arguments) and why; without a notification daemon,
	the on-screen display shows it. Failing means that it couldn't be
	started, that it ended with status 127 (command not found) or 126 (it
	can't be run), or that it crashed (SIGSEGV, SIGABRT and the like, or the
	status a shell gives for them, 128 and the signal's number).

	Any other status is not reported, since it isn't always an error: a
	launcher that is cancelled ends with 1, as *pkill* does when nothing
	matches. In a list of commands it's the last one's status that counts,
	as *sh* gives it; if the last ends in *&*, that job's own.

*ShowMenu*
	Open the menu with the id in *<menu>*, at the pointer. *client-menu* is
	the window menu, built in: send to desktop, iconify, maximize, move,
	resize, roll up, decorate and close, for the window it was opened on.

*NextWindow*, *PreviousWindow*
	Switch windows (Alt+Tab). *<monitor>* (a Waybox extension): *all*,
	*this* (the focused window's monitor), or a monitor's number or name:
	only that monitor's windows. The default is *this* with desktops per
	monitor, *all* otherwise.

*Close*, *Iconify*, *Raise*, *Lower*
	Close, minimize, raise or lower the window. A window asked to close
	(by *Close*, its titlebar's close button or a taskbar's) is pinged
	too, as it is when it's focused: one that doesn't answer in 2.5 s is
	marked not responding, and its titlebar says so until it answers
	again (it's pinged every 2 s meanwhile). Closing a window marked so
	asks first: *End Program* ends its program at once (SIGKILL, as it
	can't act on being asked), *Wait* (the one chosen first, as Escape)
	leaves it be; the question goes by itself if the window answers
	again or goes.

*Focus*
	Give the window keyboard focus: it's raised, brought back if minimized,
	and its desktop is shown if it's on another.

*Maximize*, *Unmaximize*, *ToggleMaximize*
	Maximize, restore, or toggle. *<direction>* is *both* (the default),
	*horizontal* (*horz*) or *vertical* (*vert*). In one direction, the
	toggle looks only at that direction. As in Openbox, the direction can
	be in the name instead: *MaximizeFull*, *MaximizeHorz*, *MaximizeVert*,
	and likewise for *Unmaximize* and *ToggleMaximize*. Waybox's earlier
	names *ToggleMaximizeHorizontal* and *ToggleMaximizeVertical* still work.

*ToggleFullscreen*
	Toggle fullscreen. (*Fullscreen*, Waybox's earlier name, still works.)

*Shade*, *Unshade*, *ToggleShade*
	Roll the window up to its titlebar, hiding its contents, and back down.
	Only windows with a server-side titlebar can be rolled up.

*Move*, *Resize*
	Start moving or resizing the window with the pointer (resizing from
	the nearest corner), as dragging its titlebar or border does. For
	*Drag* mouse bindings.

*ToggleDecorations*
	Turn server-side decorations on or off.

*If*
	Run *<then>*'s actions if the conditions hold, else *<else>*'s.
	The conditions sit in the action itself, or in *<query>* elements,
	all of which must hold; *<query target="focus">* asks about the focused
	window instead of the one the action is for. The conditions:
	- *<shaded>*, *<maximized>*, *<maximizedhorizontal>*,
	  *<maximizedvertical>*, *<iconified>*, *<fullscreen>*, *<focused>*,
	  *<focusable>*, *<undecorated>*, *<omnipresent>*, *<urgent>*:
	  *yes* or *no*. A window is urgent when it asked to be shown and
	  wasn't (see *<activation>*), until it's focused.
	- *<desktop>*: a number, *current*, *other* or *last*.
	- *<activedesktop>*: the number of the desktop shown. It holds even
	  with no window.
	- *<monitor>*: a number, counting the monitors from the left (1 is the
	  leftmost), as window rules and *MoveResizeTo* do.
	- *<title>*, *<class>*, *<name>*, *<role>*, *<type>*: text to match,
	  with *type="pattern"* (a pattern with *\** and *?*, the default),
	  *"regex"* (found anywhere) or *"exact"*. Wayland programs have one
	  name, their app id, so *<class>* and *<name>* both match it. *<role>*
	  matches the window's tag, and *<type>* is *dialog* for a window with
	  a parent, *normal* otherwise.

	An *If* never ends its own list: the actions after it still run.

*ForEach*
	The same test on every window, oldest first. For each window, *<then>*
	or *<else>* runs with that window as the one they act on. If no window
	matched, *<none>* runs.

*Stop*
	The actions after it in its list don't run. In a *ForEach*, it also
	ends the loop over windows.

*GoToDesktop*
	Go to the desktop in *<to>*: a number, *left*/*previous*,
	*right*/*next* or *last*. *<wrap>no</wrap>* stops at the first and last
	desktop. With desktops per monitor, *<monitor>* (a Waybox extension)
	says where: *this* (the default: the focused window's monitor, else the
	pointer's), *all*, or a monitor's number or name.

*SendToDesktop*
	Move the window to a desktop (*<to>* and *<wrap>* as above).
	*<follow>no</follow>* stays on the current desktop. Openbox 3.4's names
	(*DesktopLeft*, *SendToDesktopNext*, ...) work too.

*ToggleOmnipresent*
	Show the window on all desktops, or only the current one.

*MoveResizeTo*
	Move and size the window, within the monitor's usable area (panels
	left out): *<x>*, *<y>* (pixels from the area's left or top; negative:
	from its right or bottom; *center*; _N_*%*; *current*), *<width>*,
	*<height>* (pixels, _N_*%* of the area, *current*), *<monitor>* (a
	number, or *current*). Sizes are measured with the window's frame.

*MoveRelative*, *ResizeRelative*
	Move the window by *<x>* and *<y>* pixels; move its edges out by
	*<left>*, *<right>*, *<top>* and *<bottom>* pixels (negative: in;
	Openbox's older *<x>* and *<y>* are the right and bottom).

*MoveToCenter*
	Center the window on its monitor.

*MoveToEdge*, *GrowToEdge*, *ShrinkToEdge*
	With *<direction>north|south|east|west</direction>*: move the window
	that way until one of its edges meets the next edge (another window's
	alongside it, or the area's); move that side out to the next edge; or
	in to the nearest edge of a window it overlaps. Openbox 3.4's names
	(*MoveToEdgeNorth*, *GrowToEdgeEast*, ...) work too.

*GrowToFill*
	Grow every side out to the next edge, without overlapping.

*Kill*
	End the window's program: SIGTERM, then SIGKILL if asked again within
	3 seconds. Only for a Wayland window (its process known from its
	connection) of a program of yours. An X11 window's program is cut off
	from the X server instead (as *xkill*(1)), as its own process ID could
	name another program.

*ClickToKill*
	The pointer changes and a hint says what's next: the next window
	clicked (its contents or its titlebar) has its program ended, as
	*Kill* (at once, with SIGKILL, for one marked not responding). Escape,
	a right click or 30 seconds cancel. Bound to *C-A-Escape* in the
	shipped *rc.xml*: a key that ends nothing by itself, unlike *Kill* on
	the focused window.

*Decorate*, *Undecorate*
	Give the window Waybox's frame, or take it away (*ToggleDecorations*
	switches). A program that draws its own decorations keeps them.

*RaiseLower*
	Lower the window if it's on top of its layer, else raise it.

*ShadeLower*, *UnshadeRaise*
	Roll the window up (or lower it, if it is); roll it down (or raise it,
	if it isn't).

*FocusToBottom*, *Unfocus*
	Move the window to the end of the focus order (last in Alt+Tab's
	list); take the keyboard focus from it.

*FocusFallback*
	Focus the last focused window that's shown on this desktop.

*Restart*
	Reconfigure (a Wayland compositor can't keep its windows across a
	restart).

*AddDesktop*, *RemoveDesktop*
	One more desktop, after the last or (*<where>current</where>*) after
	the current one; or the last (or current) desktop taken away, its
	windows moved to the one before it. rc.xml isn't changed; the count
	stays across a Reconfigure (and wbconf's Save & Apply) until rc.xml's
	*<number>* is changed, which then wins. Openbox 3.4's *AddDesktopLast*,
	*RemoveDesktopCurrent* and the like work too.

*ToggleShowDesktop*
	Minimize the current desktop's windows to show the desktop; again,
	bring them back. Focusing a window (a click in a taskbar, Alt+Tab)
	ends it: that window is shown, the others stay minimized. *<monitor>*
	(a Waybox extension): *all*, *this* or a monitor's number or name, its
	windows alone; the default is *this* with desktops per monitor, *all*
	otherwise.

*DirectionalTargetWindow*, *DirectionalCycleWindows*
	Focus (and raise) the nearest window that way from the focused one (or
	the pointer), among those shown on this desktop: *<direction>* is
	*north*, *northeast*, *east*, *southeast*, *south*, *southwest*,
	*west* or *northwest*. A window straight ahead wins over a nearer one
	off to the side. *DirectionalCycleWindows* focuses at once (Openbox's
	popup isn't shown). Openbox 3.4's *DirectionalFocusNorth* and the like
	work too.

*ShowAbout*
	Waybox's own: a card in the middle of the monitor with Waybox's
	version and what's running (wlroots, the renderer, Xwayland, the
	monitors). A click or a key closes it, and goes no further; a click
	on the project's address opens it. The default menu's Waybox submenu
	has it as *About Waybox*.

*SendToTopLayer*, *SendToNormalLayer*, *SendToBottomLayer*
	Put the window in a layer: always on top, with the others, or always on
	bottom. Raising and lowering stay within a window's layer; panels stay
	above all three, and the active fullscreen window above them.

*ToggleAlwaysOnTop*, *ToggleAlwaysOnBottom*
	Between that layer and the normal one. The window menu's *Layer*
	submenu does the same.

*SnapToEdge*
	Tile the window: *<direction>* is *left*, *right*, *up* (maximize),
	*up-left*, *up-right*, *down-left* or *down-right*; *down* restores it.

*Reconfigure*
	Reload the configuration, menu and theme.

*Exit*
	Exit Waybox, asking first (as Openbox): a card with Cancel (chosen
	first) and Exit; Left, Right or Tab choose, Return or Space answer,
	Escape or a click outside cancels. *<prompt>no</prompt>* exits at once;
	so does *waybox-msg action Exit prompt=no*, for a logout script or a
	power menu that has asked already.

# MENU.XML

```
<openbox_menu xmlns="http://openbox.org/3.4/menu">
  <menu id="root-menu" label="Waybox">
    <item label="Terminal" icon="utilities-terminal">
      <action name="Execute"><execute>foot</execute></action>
    </item>
    <separator/>
    <menu id="applications" label="Applications" type="applications"/>
    <menu id="places" label="Places" execute="~/.config/waybox/places.sh"/>
  </menu>
</openbox_menu>
```

A *<menu>* has an *id* and a *label*. It contains *<item>* elements (each
with a *label*, an optional *icon* and actions), *<separator>* elements (with
an optional *label*, which makes it a title, as in Openbox), and nested *<menu>* elements, which are submenus. A
*<menu>* with only an *id* refers to a menu defined elsewhere in the file.

A reference to a menu that neither the file nor a script has isn't shown.
In a label, *\_* marks a letter as in Openbox and isn't shown; write *\_\_*
for an underscore.

A *<menu>* with *type="applications"* lists the installed programs, by
category, from their _.desktop_ files in _$XDG_DATA_HOME/applications_ and
the _applications_ directory of each entry in *XDG_DATA_DIRS*. Programs
marked *NoDisplay* or *Hidden*, meant only for other desktops (*OnlyShowIn*,
*NotShowIn*, against *XDG_CURRENT_DESKTOP*) or whose *TryExec* isn't
installed are left out. Programs that run in a terminal start in
*$TERMINAL* (or *xdg-terminal-exec*). The menu is read again when a
program is installed or removed.

A *<menu>* with an *execute* attribute is a pipe menu: when it opens, the
command runs, and its output, an *<openbox_pipe_menu>* document, becomes
the submenu. Commands that take longer than five seconds are stopped.
Commands run through _/bin/sh_.

Icons are icon names from the icon theme, or file paths.

# LAUNCH OPTIONS

wbconf's *Launch Options* page gives an installed application extra
arguments and environment variables, wherever it's started from: Waybox's
menu, other launchers, *gio launch*, and the files and links it opens.
Starting it from a terminal doesn't use them. Any installed application
can be given options; wbconf has no list of applications and suggests
none.

The options are stored in _$XDG_CONFIG_HOME/waybox/launch-options_, a group
per desktop file name:

```
[org.example.App.desktop]
Arguments=--ozone-platform=wayland
Environment.GDK_SCALE=2
Mode=generated
```

They're applied through _$XDG_DATA_HOME/applications_, whose entries take
the place of the system's of the same name:

- Without an entry of your own there, wbconf writes one: a copy of the
  system's entry (the first in *XDG_DATA_DIRS*) with the options added,
  marked with *X-Waybox-Launch-Options-Source* (the entry it was made from)
  and *X-Waybox-Launch-Options-Source-Hash* (that entry's SHA-256). When the
  system's entry changes, a package update say, the copy is made again
  from it. To make the copy your own, remove those two keys: wbconf then
  edits it in place, as below.
- An entry of your own, written by hand or by the application, is changed
  where it is. Rewritten without the options, it gets them back.

In each _Exec_ line, the entry's and each action's, the variables come
first, as *env* _VARIABLE=value_, and the arguments right after the
program; the rest of the line, field codes such as _%U_ included, stays as
it was. Removing an application's options deletes the copy, or takes out of
your own entry just what was added.

wbconf checks this when it starts, and at session start the session script
runs *wbconf --apply-launch-options*.

Launchers start an application marked *DBusActivatable=true* over D-Bus,
without its _Exec_ line, where they can: the options may have no effect
there. For a Flatpak app (*X-Flatpak=*_app-id_), the arguments go right
after the word of _Exec_ that is its app id, as *flatpak run* passes what
follows it to the app; if no word is, they go after the program as for any
other. Variables may not reach inside a Flatpak's sandbox: *flatpak
override --user --env=*_VARIABLE=value app-id_ sets them for it.

Common uses:

- *--password-store=gnome-libsecret*: an Electron or Chromium-based
  application that finds no keyring on desktops it doesn't recognize,
  Waybox included, uses the Secret Service (GNOME Keyring and others).
- *--ozone-platform=wayland*: an Electron or Chromium-based application
  runs as a Wayland client rather than through Xwayland.
- *GDK_SCALE=2*: GTK's scale, for an application drawn too small.
- *MESA_\** and *VK_\** variables: Mesa's and the Vulkan loader's settings
  for one application, such as *MESA_VK_DEVICE_SELECT* or *VK_DRIVER_FILES*
  to choose a GPU or a driver.

# THEMES

A theme is a directory containing *openbox-3/themerc*. Waybox looks for
_name_ in _$XDG_DATA_HOME/themes_ (normally _~/.local/share/themes_),
_~/.themes_, and the _themes_ directory of each entry in *XDG_DATA_DIRS*.
Openbox themes work as they are.

The on-screen displays use Openbox's *osd.\** keys where a theme has them:
*osd.bg* (and its *.color*, *.colorTo*), *osd.border.width*,
*osd.border.color*, *osd.label.text.color* (or
*osd.inactive.label.text.color*), for the switcher's selected row
*osd.hilight.bg* and *osd.active.label.text.color*, and for the desktop
popup's squares *osd.hilight.bg* (the desktop shown) and
*osd.unhilight.bg* (the others; else the panel's background). What a theme leaves
out comes from its menu: *menu.items.bg*, *menu.items.text.color*,
*menu.items.active.bg*, the border, *waybox.menu.corner.radius* and
*waybox.menu.opacity*. *<osd>* in rc.xml goes over both.

A *themerc* can also have keys of Waybox's own, which Openbox ignores:
*waybox.window.corner.radius* and *waybox.menu.corner.radius* (rounded
corners, in pixels), *waybox.menu.item.spacing* (pixels between a menu's
items) and *waybox.menu.opacity* (0.0 to 1.0).

# THE LOCKED SCREEN

While a screen locker (*ext-session-lock-v1*) holds the session, only the
lock screen gets keys and the pointer; bindings, menus and the switcher
don't run. Also:

- Programs capturing a single window stop: each window's capture ends
  when the screen locks, and none starts until it's unlocked (capturing
  a whole monitor shows the lock screen).
- The clipboard and the primary selection stay as they were: copying,
  from any program (clipboard managers and the locker included), is
  refused, so nothing copied at the lock screen outlives it. The locker
  can paste what was copied before (a password, say).
- No program changes what's behind the lock screen: a taskbar can't
  focus, close, minimize, maximize or make windows fullscreen, a panel
  can't switch desktops (nor one it asked for before the lock), and
  drags don't start. A window asking to be activated (xdg-activation,
  or an X11 program) is marked urgent instead, and the focus after
  unlocking is what it was before. A window may still change its own
  state.
- The scripting socket refuses actions and anything that runs or
  restarts a program.
- The lock screen gets no input method.
- Virtual keyboards and pointers follow *<virtualInput>*.

# SEE ALSO

*waybox*(1), *waybox-integration*(5), *openbox*(1), *xkeyboard-config*(7), *libinput*(4)
