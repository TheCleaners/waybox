#ifndef WB_ACTION_HPP
#define WB_ACTION_HPP

#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

struct wb_server;

namespace wb {

struct Conditional;

/*
 * Action framework.
 *
 * rc.xml binds keys (and, later, mouse buttons and menu items) to an ordered
 * list of named actions. This header models that as a small registry of known
 * actions plus a parsed, ready-to-run Action value.
 *
 * The registry and parsing (action_registry/action_spec_from_name/make_action)
 * are pure and unit-tested in test/action_test.cpp; run_action() drives live
 * wlroots/Wayland state and is defined alongside the seat code.
 */

enum class ActionType {
	Execute,
	NextWindow,
	PreviousWindow,
	Close,
	ToggleMaximize,
	Maximize,       /* <direction>: both (default), horizontal, vertical */
	Unmaximize,
	Fullscreen,
	Iconify,
	Shade,
	Unshade,
	ToggleShade,
	Raise,
	Lower,
	Exit,
	Reconfigure,
	ToggleDecorations,
	ShowMenu,
	GoToDesktop,
	SendToDesktop,
	ToggleOmnipresent,
	/* Openbox's layers: <direction> (or the name) top, normal or bottom;
	 * the toggles between that layer and normal. */
	SendToLayer,
	ToggleAlwaysOnTop,
	ToggleAlwaysOnBottom,
	ShowAbout,  /* Waybox's: the About card */
	/* Openbox's geometry actions (geometry_actions.hpp): their options in
	 * `args` (<x>, <y>, <width>, <height>, <left>, ...), the edge ones'
	 * <direction> (or the name's). */
	MoveResizeTo,
	MoveRelative,
	ResizeRelative,
	MoveToCenter,
	MoveToEdge,
	GrowToEdge,
	ShrinkToEdge,
	GrowToFill,
	/* Openbox's directional focus: DirectionalTargetWindow and
	 * DirectionalCycleWindows (focused at once: no popup yet), with
	 * <direction> or 3.4's names (DirectionalFocusNorth, ...). */
	DirectionalFocus,
	ToggleShowDesktop,
	/* <where>last</where> (the default) or current. */
	AddDesktop,
	RemoveDesktop,
	/* Openbox's: SIGTERM to the window's process, SIGKILL if asked again
	 * within 3 s; frame on or off; raise-or-lower; shade-or-lower,
	 * unshade-or-raise; to the end of the focus order; no focus. */
	Kill,
	/* The pointer changes; the next window clicked has its program ended
	 * (as Kill); Escape, a right click or 30 s cancel. */
	ClickToKill,
	Decorate,
	Undecorate,
	RaiseLower,
	ShadeLower,
	UnshadeRaise,
	FocusToBottom,
	Unfocus,
	FocusFallback,  /* the last focused window shown on this desktop */
	SnapToEdge,
	Move,
	Resize,
	Focus,
	If,       /* Openbox's conditional actions (conditions.hpp) */
	ForEach,
	Stop,
	/* Not an rc.xml action: calls a function a script gave a menu entry
	 * (script_callback; see wb.show_menu in waybox-lua(5)). */
	ScriptCall,
	/* Not an rc.xml action either (nothing names it): the window menu's
	 * "Ask AI about this window", `to` the ask's id. Done only for
	 * physical input (server->input_virtual false). */
	AskAbout,
};

/* What an action takes besides its type: the options of its kind, by
 * their rc.xml names (see Action::set_option). */
struct CommandOptions {    /* Execute */
	std::string command;
};
struct MenuOptions {       /* ShowMenu: <menu>, <position><x/><y/><monitor/> */
	std::string menu;
	std::string x, y, monitor;  /* "" = not given */
};
struct DesktopOptions {    /* GoToDesktop, SendToDesktop */
	std::string to;             /* <to>: a number, current, last, next... */
	bool wrap = true;
	bool follow = true;         /* SendToDesktop's */
	std::string monitor;        /* GoToDesktop's (#367) */
};
struct MonitorOptions {    /* NextWindow, PreviousWindow, ToggleShowDesktop */
	std::string monitor;
};
struct DirectionOptions {  /* maximizing, layers, edges, directional focus, ... */
	std::string direction;      /* <direction> (<where>: Add/RemoveDesktop's) */
};
struct GeometryOptions {   /* MoveResizeTo, MoveRelative, ResizeRelative */
	std::map<std::string, std::string> values;  /* x, y, width, ..., monitor */
};
struct ExitOptions {
	std::string prompt;
};
struct AskOptions {        /* AskAbout (the client menu's): an assistant's id */
	std::string id;
};
struct ScriptOptions {     /* ScriptCall: a Lua menu callback */
	int callback = 0;
};
struct BranchOptions {     /* If, ForEach: the conditions and each branch */
	std::shared_ptr<const Conditional> conditional;
};
using ActionOptions = std::variant<std::monostate, CommandOptions, MenuOptions,
		DesktopOptions, MonitorOptions, DirectionOptions, GeometryOptions, ExitOptions,
		AskOptions, ScriptOptions, BranchOptions>;

/* The options a type of action takes, as they are when not given. */
ActionOptions options_for(ActionType type);

/* A parsed action ready to run: its type, and the options of its kind
 * (always the kind options_for gives it). */
struct Action {
	ActionType type;
	ActionOptions options;

	explicit Action(ActionType t) : type(t), options(options_for(t)) {}

	/* Its options, if they're of kind O: nothing if not (a bug, as its
	 * type's are always options_for's: the caller skips it). Never
	 * throws, as no exception may cross wlroots' event loop. */
	template <class O>
	const O *get_if() const { return std::get_if<O>(&options); }
	template <class O>
	O *get_if() { return std::get_if<O>(&options); }

	/* An option by its rc.xml name (to, wrap, direction, monitor, x, ...;
	 * Openbox's <desktop> and <where> too), if its kind takes it: false
	 * if not, and it's ignored, as Openbox does. Yes/no options read
	 * parse<bool>'s words and keep their value when it's neither. */
	bool set_option(std::string_view name, std::string_view value);
};

/* Registry entry describing one action by its rc.xml name. */
struct ActionSpec {
	std::string_view name;
	ActionType type;
	bool takes_command;
	/* A direction the name itself implies (Openbox's MaximizeHorz is
	 * Maximize with <direction>horizontal</direction>); empty: none. */
	std::string_view direction = {};
};

/* The full table of known actions, in declaration order. */
std::span<const ActionSpec> action_registry();

/* Look up an action by its rc.xml name (case-sensitive, matching Openbox).
 * Returns nullptr when the name is not registered. */
const ActionSpec *action_spec_from_name(std::string_view name);

/* Build an Action from a name and an (optional) command string. Returns
 * std::nullopt when the name is not a registered action. The command is
 * ignored for actions that do not take one. */
std::optional<Action> make_action(std::string_view name, std::string_view command);

/* Run a single parsed action against the server. Defined in seat.cpp; not
 * unit-tested because it drives live compositor state. */
void run_action(const Action &action, struct wb_server *server);
/* Run a list of actions in order: the actions after a Stop don't run (nor
 * after a Reconfigure: they belong to the old configuration). True if it
 * ended early that way. */
bool run_actions(const std::vector<Action> &actions, struct wb_server *server);

}  // namespace wb

#endif /* WB_ACTION_HPP */
