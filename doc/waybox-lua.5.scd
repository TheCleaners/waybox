waybox-lua(5)

# NAME

waybox-lua - scripting Waybox with Lua

# DESCRIPTION

Waybox runs Lua scripts, when built with Lua (LuaJIT, Lua 5.5 or 5.4):
_$XDG_CONFIG_HOME/waybox/init.lua_ if it exists, then each file listed in
rc.xml:

```
<waybox>
  <scripts budget="10">
    <script>tiling.lua</script>
    <script>~/code/waybox/rules.lua</script>
  </scripts>
</waybox>
```

Relative paths are taken from _$XDG_CONFIG_HOME/waybox_. Without any script,
none of this costs anything. Reconfigure loads the scripts afresh.

Everything is in the global table *wb*. Output of *print* and *wb.log* goes
to Waybox's log, prefixed _wb-script:_.

# WHAT A SCRIPT CAN DO

Scripts run as you, inside Waybox. Like your autostart script, they can do
whatever your account can (*wb.action("Execute", ...)* runs any command).
Only run scripts you would run as shell scripts.

Scripts have the whole standard library (*io*, *os*, *require*, *debug*).

Every call into a script has a time budget (*budget*, in milliseconds,
default 10): a call that runs longer is stopped and logged, and a callback
stopped three times in a row is turned off until the next Reconfigure.
The stop ends the whole call: *pcall* and *xpcall* catch a script's own
errors, not the stop.
Errors are logged with their file and line, and skipped. The budget stops
Lua code, not a call that waits: *os.execute*, *io.popen* reads, or reading
a slow file hold Waybox up for as long as they take. To run a program, use
*wb.spawn* (or *wb.action("Execute", {command = ...})*), which don't wait.

# EVENTS

*wb.on(*_event_*,* _function_*)*

[[ *Event*
:[ *Arguments*
|  _window.new_, _window.close_, _window.focus_, _window.title_
:[ the window, and a table with its *id*, *app_id* and *title* (as they
   were: after _window.close_ the window itself reads *nil*)
|  _desktop.switch_
:[ the new desktop's number
|  _output.added_, _output.removed_
:[ the output's name
|  _bell_
:[ the window that rang (or *nil*), and a table with its *id*, *app_id* and
   *title* ("" when no window rang), and *skipped*: rings before it that
   came too soon to count; after Waybox has shown it (or not)

Events are delivered just after the change that caused them is over, never in
the middle of it.

# POLICIES

*wb.policy(*_name_*,* _function_*)* lets a script decide, where Waybox would.
It returns a decision, or *nil* to leave it to Waybox; on an error, or past
the time budget, Waybox decides. A policy only decides: actions asked for
during one are refused (*wb.action* returns *false*). Calling *wb.policy*
again replaces the function; *nil* removes it.

*rules*: _function(w)_
	For each new window, before it is shown. _w_ is a table: *app_id*,
	*title*, *tag*, *width*, *height*, *dialog*, *xwayland*. Return a
	table of rules, over rc.xml's *<applications>* key by key: *desktop*
	(a number, or "all"), *maximized*, *fullscreen*, *minimized*,
	*focus*, *decor*, *x*, *y* (relative to the usable area), *width*,
	*height*.

*place*: _function(w, area, proposed)_
	Where a new window goes, before its first frame, after rules and
	Waybox's placement (_proposed_). _area_ is the usable area. Return
	*{x=, y=, width=, height=}* (any of them; absolute coordinates).

*layout*: _function(windows, area, output, desktop)_
	Lays out the windows on each output, for the desktop shown: those
	that float (not maximized, fullscreen, tiled to an edge, minimized,
	or dialogs), as window handles, top of the stack first. Return
	*{[w.id] = {x=, y=, width=, height=}}*; windows left out stay where
	they are. Called after windows open, close, are minimized or sent
	to a desktop, after a desktop switch and when the usable area
	changes, once for several changes in a row; *wb.relayout()* asks
	for it too.

*bell*: _function(w)_
	For each ring of the bell, before Waybox shows it. _w_ is the window
	that rang (a window handle), or *nil*. Return *false* for nothing
	(no flash, no command); a table of settings over rc.xml's *<bell>*,
	key by key: *flash* ("window", "border", "screen", "osd", "no"),
	*color*, *duration*, *count*, *width*, *command* (*false* or "" for
	none); or *nil* to leave it to rc.xml. The same limits apply as in
	rc.xml: flashes never come more than 3 times a second. A ring too
	soon after the last that counted (or while it still shows) doesn't
	reach the policy at all, so a program ringing in a loop can't keep a
	script busy.

*mcp*: _function(call)_
	For each call an assistant makes to the compositor's own tools or to
	a script's (*wb.mcp_tool*), after the agent hub allowed it, before it
	runs. _call_ is a table: *provider* (its Id: *org.waybox.Waybox* for
	the compositor's own), *tool*, *arguments* (a table). Return *false*,
	or a string saying why, to refuse it (the assistant gets an error
	result: "a script's policy refused it: ..."); anything else lets it
	run. It can refuse what the hub allowed, never allow what it refused.

```
wb.policy("bell", function(w)
  if w and w.app_id == "foot" then
    return {flash = "border", color = "#ff8800cc"}
  end
  if w and w.app_id == "firefox" then return false end
end)
```

# WINDOWS

A window is a handle: it reads the window's state when asked, and once the
window has closed its fields are *nil* and its methods do nothing (they
return *false*).

Fields: *id* (the same as over IPC), *app_id*, *title*, *tag*, *x*, *y*,
*width*, *height*, *desktop*, *omnipresent*, *minimized*, *maximized*,
*fullscreen*, *focused*, *xwayland*.

Methods: *w:focus()* (which also brings back a minimized window),
*w:close()*, *w:raise()*, *w:lower()*, *w:minimize()*,
*w:toggle_maximize()*, *w:toggle_fullscreen()*, *w:toggle_decorations()*,
*w:toggle_omnipresent()*, *w:shade()*, *w:unshade()*,
*w:move_to_desktop(*_n_*)*, *w:set_geometry{*_x_*,* _y_*,* _width_*,*
_height_*}* (any of them; sizes are of the window's contents, and the window
leaves maximized or tiled first), and *w:action(*_name_*,* _params_*)* for
any action.

# FUNCTIONS

*wb.windows()*
	The shown windows, most recently used first.

*wb.focused()*
	The focused window, or *nil*.

*wb.desktop()*
	A table: *current* (the desktop of the focused window's monitor, else
	the pointer's: with shared desktops, the one shown), *count*, and
	*monitors*, each monitor's name and the desktop it shows.

*wb.outputs()*
	A list of tables: *name*, *x*, *y*, *width*, *height*, *scale*.

*wb.action(*_name_*,* _params_*,* _window_*)*
	Runs an action by its rc.xml name (see *waybox*(5)) on _window_, or the
	focused window. _params_ is an optional table: *command*, *to*,
	*direction*, *wrap*, *follow*. Returns whether it ran. Nothing runs
	while the screen is locked.

*wb.bind(*_key_*,* _function_*)*
	Binds a key, in rc.xml's syntax (_W-Return_, _C-A-t_). The function
	gets the focused window (or *nil*). Script bindings come before
	rc.xml's.

*wb.relayout()*
	Asks for the *layout* policy to run (see POLICIES).

*wb.go_to_desktop(*_n_*)*
	Shows desktop _n_.

*wb.spawn(*_command_*,* _function_*)*
	Runs a program without waiting for it: _command_ is a string (run by
	_sh_) or a list (the program and its arguments). When it ends, the
	function (optional) gets its output (up to 1 MiB), its exit code
	(negative: the signal that ended it) and whether the output was cut.
	At most 16 run at once (then it returns *nil* and a reason); otherwise
	it returns the program's process id. A reload (a Reconfigure, a wbconf
	save) doesn't stop them; they still count until they exit, and its
	function isn't called (what they print is read and dropped, so they
	can go on printing). They end when Waybox does.

*wb.show_menu(*_items_*,* _options_*)*
	Opens a menu, in the theme's menu style, at the pointer (or at
	_options_' *x* and *y*). With _options_' *window*, rc.xml actions in it
	act on that window, as in the window menu. Returns whether it opened
	(an empty menu doesn't, and none opens while the screen is locked).
	See MENUS.

*wb.menu_provider(*_id_*,* _function_*,* _label_*)*
	Makes _id_ a menu the function builds each time it opens (it returns
	its items, see MENUS): menu.xml can include it (*<menu id="*_id_*"/>*,
	shown as _label_),
	*ShowMenu* can open it and a script menu's *submenu* can name it. *nil*
	removes it. The function runs as a policy (no actions); if it fails,
	the menu shows a note instead.

*wb.mcp_tool(*_tool_*)*
	Offers assistants a tool: see AGENT TOOLS.

*wb.osd(*_text_*,* _ms_*)*
	Shows _text_ on the monitor under the pointer for _ms_ milliseconds
	(default 1500), as the desktop name shows (where rc.xml's *<osd>* puts
	it, in its look); showing again replaces it, and *""* hides it.

*wb.osd{* _fields_ *}*
	Shows a level, as for the volume or the brightness: *text* above a bar
	filled to *level* (0 to 1), its percentage beside it, and *icon* (an
	icon name or a file; a _-symbolic_ icon is drawn in the text's color)
	before them. *max* (1 to 4) allows a boost past 100%: the bar then
	holds _max_, with a mark at 100% and the part past it in a warning
	color. *ms* as above. Showing again with the same *id* updates it in
	place, never narrower than it was. *text* or *level* may be left out;
	without either, it hides. See the _volume-osd.lua_ sample.

*wb.card{* _fields_ *}*
	Opens a card on the monitor under the pointer: *title*, *body* (plain
	text; up to 10 lines are shown), *icon*, *buttons* (up to 4 labels;
	default *{"OK"}*) and *default* (the button drawn as the default,
	which Return presses at first; default 1; 0: none drawn so). *field*
	adds a text field: *true*, a
	placeholder, or a table with *text* and *placeholder*. When answered,
	*on_answer* gets the button's number (0: dismissed with Escape, its
	close button or its timeout) and, with a field, its text. *ms* closes
	it after that long, answering 0.

	It takes the keyboard only with *focus = true*, or when clicked: then
	Return presses the focused button, Tab and the arrows move between
	them, Escape dismisses, and typing goes to the field; other keys run
	shortcuts (one that runs gives the keyboard back) and reach no window.
	Clicks elsewhere reach the windows. A card says which script opened
	it, in its own colors: it can't pass for one of Waybox's own (those
	that ask for permission stay above it).

	Returns its id, or *nil* and why: at most 3 cards a script are open (8
	in all), and none opens in a policy or while the screen is locked. A
	reload closes cards unanswered.

*wb.close_card(*_id_*)*
	Closes a card without answering. Returns whether it was open.

*wb.notify{* _fields_ *}*
	Sends a desktop notification, through the notification daemon:
	*summary* (needed), *body*, *icon*, *urgency* (*"low"*, *"normal"* or
	*"critical"*) and *ms* (when it expires; -1, the default: the daemon's
	choice; 0: never). *actions* is a list of up to 8 labels:
	*on_action* gets the number of the one chosen. *on_closed* gets why it
	closed: *"expired"*, *"dismissed"* or *"closed"*. *replaces*, an id
	from before, updates that notification in place (its functions
	replace the first's). The daemon's name for it is _Waybox: _ and the
	script's file name.

	Returns its id, or *nil* and why: about one a second may be sent,
	after a first 10 at once; none in a policy. Without a daemon (or a
	session bus) it's logged once, and *on_closed* isn't called; for a
	while after, it returns *nil*. A reload leaves notifications up, but
	their functions aren't called.

*wb.notify_caps()*, *wb.notify_caps(*_function_*)*
	The daemon's capabilities (a list: *"actions"* if it shows actions,
	*"body"*, and so on), as last known: *nil* until a notification was
	sent or the function form asked. With a function, asks the daemon
	afresh and calls it with the list (*nil* without a daemon).

*wb.timer(*_ms_*,* _function_*)*, *wb.every(*_ms_*,* _function_*)*
	Runs the function once after _ms_ milliseconds, or every _ms_ (at least
	10). Returns an id for *wb.cancel(*_id_*)*.

*wb.log(...)*
	Writes to Waybox's log.

*wb.api_version*
	1. Additions keep it; changes or removals raise it, with the old
	behavior kept for one release.

# MENUS

A menu is a list of items, each a table:

*{ label = "...", action = ... }*
	An entry. _action_ is a function (it gets the focused window, or
	*nil*), an rc.xml action name (*"Close"*), or a table with the name
	first and its options: *{ "Execute", command = "foot" }*. *icon* is an
	icon name or path.

*{ label = "...", submenu = { ... } }*
	A submenu, its items in the table; or *submenu = "*_id_*"* for a menu
	by id (menu.xml's or a provider's).

*{ separator = true, label = "..." }*
	A separator, labeled if there's a label.

Entry functions run once the menu has closed.

# AGENT TOOLS

With agent tools on (*waybox-agent-hub*), a script can offer assistants
tools of its own: *wb.mcp_tool{...}*, while the script loads (not from a
callback: what it offers is fixed then). Its fields:

*name*
	The tool's name: lowercase letters, digits, *\_* and *-*, at most 40
	(no *\_\_*). Assistants see it as _script_\_\__name_.

*description*
	What it does, as assistants and the user read it (one line).

*title*
	A short title for the user's questions (optional).

*sensitivity*
	What it does, which decides which assistants may call it and when
	the user is asked: *read* (reads the desktop's state), *content*
	(reads what's in windows or files), *act* (changes something),
	*destroy* (loses something), *exec* (runs programs).

*reach*
	*local* (the default) or *outside* (it reaches the network or other
	machines).

*untrusted*
	Whether its result holds text others control (window titles, web
	pages): *true* (the default) or *false*.

*args*
	Its arguments, as a JSON Schema table (*{type = "object", properties
	= {...}, required = {...}}*); none if left out. Calls whose arguments
	don't fit are refused before *run*.

*run*
	_function(args)_: runs the call, under the scripts' time budget (as
	any callback: past it, the call fails; three in a row, the tool is
	turned off until the scripts reload). Return a table (the result,
	as JSON: a table with keys 1..n is a list), a string (text), or
	*nil, "why"* for a call that failed. Actions may run in it.

Each script's tools are a provider of their own,
*org.waybox.Waybox.script.*_name_ (_name_: the file's, without *.lua*:
letters, digits, *\_* and *-* only, at most 32). The user approves it as
any other provider, seeing each tool's description and arguments; the
approval is for the script's file as it was then, and for the code it
loaded (*require*, *dofile*, *loadfile*, a C module). Once one of those
files or its tools change, it waits for the user's approval again. In a
tool's *run*, loading code it didn't load then (or a file changed since)
fails, and it waits for the user's approval with that file; load what a
tool needs as the script loads. (A file a tool loaded that way is
remembered, in _$XDG_STATE_HOME/waybox/script-loads.json_, and listed
whenever the script loads again, so it isn't asked about twice.) (Code made with *load* from text, files
read as data, and other scripts aren't tracked: an approval follows your
changes, it doesn't sandbox a script.)

```
wb.mcp_tool{
  name = "scratchpad", title = "Start a scratchpad", sensitivity = "act",
  description = "Starts a scratchpad terminal",
  run = function()
    wb.action("Execute", {command = "foot --app-id scratchpad"})
    return "started"
  end,
}
```

# SAMPLE SCRIPTS

Waybox ships some in _/usr/share/waybox/scripts_ (under its install
prefix); each is used only when listed in *<scripts>*:

*scratchpad.lua*
	Super+grave shows or hides a drop-down terminal.

*tiling.lua*
	Super+Alt+T tiles the desktop shown (one main window, the others
	stacked), or lets it float again.

*pip.lua*
	Picture-in-picture windows on every desktop: those their program tags
	*pip* or *picture-in-picture* (xdg-toplevel-tag), and any whose titles
	you list in a copy of it.

*windows-menu.lua*
	Super+W shows a menu of the open windows, by desktop; menu.xml can
	include it as *<menu id="lua-windows"/>*.

*app-desktops.lua*
	Programs open on the desktop of your choice (copy it and edit its
	table).

*volume-osd.lua*
	The volume keys raise, lower or mute the volume with _wpctl_
	(PipeWire), and show the level (*wb.osd*).

# EXAMPLE

```
-- Picture-in-picture windows on every desktop.
wb.on("window.new", function(w)
  if w.title:match("Picture%-in%-Picture") and not w.omnipresent then
    w:toggle_omnipresent()
  end
end)

-- Super+M: maximize the focused window, or restore it.
wb.bind("W-m", function(w)
  if w then w:toggle_maximize() end
end)
```

# SEE ALSO

*waybox*(1), *waybox*(5)
