/*
 * Pure half of the action framework: the registry and parsing.
 *
 * This translation unit deliberately depends on nothing but the C++ standard
 * library so it can be linked into the standalone unit test (test/action_test)
 * without pulling in wlroots. The live dispatch (run_action) lives in seat.cpp.
 */
#include "waybox/action.hpp"

#include <algorithm>
#include <array>
#include "waybox/overloaded.hpp"
#include "waybox/parse.hpp"

namespace wb {

namespace {

/* The single source of truth for known actions. Adding a row here is all that
 * is needed to register a new action name for parsing; wire its behaviour into
 * run_action() to make it do something. */
constexpr std::array<ActionSpec, 109> kRegistry = {{
	{"Execute",        ActionType::Execute,        true},
	{"NextWindow",     ActionType::NextWindow,     false},
	{"PreviousWindow", ActionType::PreviousWindow, false},
	{"Close",          ActionType::Close,          false},
	{"Focus",          ActionType::Focus,          false},
	{"If",             ActionType::If,             false},
	{"ForEach",        ActionType::ForEach,        false},
	{"Stop",           ActionType::Stop,           false},
	{"ToggleMaximize", ActionType::ToggleMaximize, false},
	/* Openbox's maximize family: each takes <direction>; the Full, Horz and
	 * Vert names fix it. ToggleMaximizeHorizontal/Vertical: Waybox's earlier
	 * names, kept. */
	{"ToggleMaximizeFull", ActionType::ToggleMaximize, false, "both"},
	{"ToggleMaximizeHorz", ActionType::ToggleMaximize, false, "horizontal"},
	{"ToggleMaximizeVert", ActionType::ToggleMaximize, false, "vertical"},
	{"ToggleMaximizeHorizontal", ActionType::ToggleMaximize, false, "horizontal"},
	{"ToggleMaximizeVertical",   ActionType::ToggleMaximize, false, "vertical"},
	{"Maximize",       ActionType::Maximize,       false},
	{"MaximizeFull",   ActionType::Maximize,       false, "both"},
	{"MaximizeHorz",   ActionType::Maximize,       false, "horizontal"},
	{"MaximizeVert",   ActionType::Maximize,       false, "vertical"},
	{"Unmaximize",     ActionType::Unmaximize,     false},
	{"UnmaximizeFull", ActionType::Unmaximize,     false, "both"},
	{"UnmaximizeHorz", ActionType::Unmaximize,     false, "horizontal"},
	{"UnmaximizeVert", ActionType::Unmaximize,     false, "vertical"},
	/* Openbox's name; Fullscreen is Waybox's earlier one, kept. */
	{"ToggleFullscreen", ActionType::Fullscreen,   false},
	{"Fullscreen",     ActionType::Fullscreen,     false},
	{"Iconify",        ActionType::Iconify,        false},
	{"Shade",          ActionType::Shade,          false},
	{"Unshade",        ActionType::Unshade,        false},
	{"ToggleShade",    ActionType::ToggleShade,    false},
	{"Raise",          ActionType::Raise,          false},
	{"Lower",          ActionType::Lower,          false},
	{"Exit",           ActionType::Exit,           false},
	{"Reconfigure",    ActionType::Reconfigure,    false},
	{"ToggleDecorations", ActionType::ToggleDecorations, false},
	{"ShowMenu",       ActionType::ShowMenu,       true},
	{"GoToDesktop",    ActionType::GoToDesktop,    false},
	{"SendToDesktop",  ActionType::SendToDesktop,  false},
	/* Openbox 3.4's names, where to in them (Desktop: a <desktop>). */
	{"Desktop", ActionType::GoToDesktop, false},
	{"DesktopLast", ActionType::GoToDesktop, false, "last"},
	{"SendToDesktopLast", ActionType::SendToDesktop, false, "last"},
	{"DesktopNext", ActionType::GoToDesktop, false, "next"},
	{"SendToDesktopNext", ActionType::SendToDesktop, false, "next"},
	{"DesktopPrevious", ActionType::GoToDesktop, false, "previous"},
	{"SendToDesktopPrevious", ActionType::SendToDesktop, false, "previous"},
	{"DesktopLeft", ActionType::GoToDesktop, false, "left"},
	{"SendToDesktopLeft", ActionType::SendToDesktop, false, "left"},
	{"DesktopRight", ActionType::GoToDesktop, false, "right"},
	{"SendToDesktopRight", ActionType::SendToDesktop, false, "right"},
	{"DesktopUp", ActionType::GoToDesktop, false, "up"},
	{"SendToDesktopUp", ActionType::SendToDesktop, false, "up"},
	{"DesktopDown", ActionType::GoToDesktop, false, "down"},
	{"SendToDesktopDown", ActionType::SendToDesktop, false, "down"},
	{"ToggleOmnipresent", ActionType::ToggleOmnipresent, false},
	{"SendToTopLayer",    ActionType::SendToLayer,   false, "top"},
	{"SendToNormalLayer", ActionType::SendToLayer,   false, "normal"},
	{"SendToBottomLayer", ActionType::SendToLayer,   false, "bottom"},
	{"ToggleAlwaysOnTop",    ActionType::ToggleAlwaysOnTop,    false},
	{"ToggleAlwaysOnBottom", ActionType::ToggleAlwaysOnBottom, false},
	{"ShowAbout",      ActionType::ShowAbout,      false},
	{"FocusFallback", ActionType::FocusFallback, false},
	/* Wayland can't keep windows across a restart: Reconfigure. */
	{"Restart", ActionType::Reconfigure, false},
	{"AddDesktop", ActionType::AddDesktop, false},
	{"RemoveDesktop", ActionType::RemoveDesktop, false},
	{"AddDesktopLast", ActionType::AddDesktop, false, "last"},
	{"AddDesktopCurrent", ActionType::AddDesktop, false, "current"},
	{"RemoveDesktopLast", ActionType::RemoveDesktop, false, "last"},
	{"RemoveDesktopCurrent", ActionType::RemoveDesktop, false, "current"},
	{"Kill", ActionType::Kill, false},
	{"ClickToKill", ActionType::ClickToKill, false},
	{"Decorate", ActionType::Decorate, false},
	{"Undecorate", ActionType::Undecorate, false},
	{"RaiseLower", ActionType::RaiseLower, false},
	{"ShadeLower", ActionType::ShadeLower, false},
	{"UnshadeRaise", ActionType::UnshadeRaise, false},
	{"FocusToBottom", ActionType::FocusToBottom, false},
	{"Unfocus", ActionType::Unfocus, false},
	{"ToggleShowDesktop", ActionType::ToggleShowDesktop, false},
	{"DirectionalTargetWindow", ActionType::DirectionalFocus, false},
	{"DirectionalCycleWindows", ActionType::DirectionalFocus, false},
	{"DirectionalFocusNorth", ActionType::DirectionalFocus, false, "north"},
	{"DirectionalFocusNorthEast", ActionType::DirectionalFocus, false, "northeast"},
	{"DirectionalFocusEast", ActionType::DirectionalFocus, false, "east"},
	{"DirectionalFocusSouthEast", ActionType::DirectionalFocus, false, "southeast"},
	{"DirectionalFocusSouth", ActionType::DirectionalFocus, false, "south"},
	{"DirectionalFocusSouthWest", ActionType::DirectionalFocus, false, "southwest"},
	{"DirectionalFocusWest", ActionType::DirectionalFocus, false, "west"},
	{"DirectionalFocusNorthWest", ActionType::DirectionalFocus, false, "northwest"},
	/* Openbox's geometry actions; MoveToEdgeNorth and the like: Openbox
	 * 3.4's names, the direction in them. */
	{"MoveResizeTo", ActionType::MoveResizeTo, false},
	{"MoveRelative", ActionType::MoveRelative, false},
	{"ResizeRelative", ActionType::ResizeRelative, false},
	{"MoveToCenter", ActionType::MoveToCenter, false},
	{"GrowToFill", ActionType::GrowToFill, false},
	{"MoveToEdge", ActionType::MoveToEdge, false},
	{"GrowToEdge", ActionType::GrowToEdge, false},
	{"ShrinkToEdge", ActionType::ShrinkToEdge, false},
	{"MoveToEdgeNorth", ActionType::MoveToEdge, false, "north"},
	{"MoveToEdgeSouth", ActionType::MoveToEdge, false, "south"},
	{"MoveToEdgeEast", ActionType::MoveToEdge, false, "east"},
	{"MoveToEdgeWest", ActionType::MoveToEdge, false, "west"},
	{"GrowToEdgeNorth", ActionType::GrowToEdge, false, "north"},
	{"GrowToEdgeSouth", ActionType::GrowToEdge, false, "south"},
	{"GrowToEdgeEast", ActionType::GrowToEdge, false, "east"},
	{"GrowToEdgeWest", ActionType::GrowToEdge, false, "west"},
	{"ShrinkToEdgeNorth", ActionType::ShrinkToEdge, false, "north"},
	{"ShrinkToEdgeSouth", ActionType::ShrinkToEdge, false, "south"},
	{"ShrinkToEdgeEast", ActionType::ShrinkToEdge, false, "east"},
	{"ShrinkToEdgeWest", ActionType::ShrinkToEdge, false, "west"},
	{"SnapToEdge",     ActionType::SnapToEdge,     false},
	{"Move",           ActionType::Move,           false},
	{"Resize",         ActionType::Resize,         false},
}};

}  // namespace

std::span<const ActionSpec> action_registry() {
	return kRegistry;
}

const ActionSpec *action_spec_from_name(std::string_view name) {
	/* (in any case, as Openbox: its own rc.xml writes "if") */
	auto it = std::ranges::find_if(kRegistry, [name](const ActionSpec &spec) {
		return std::ranges::equal(spec.name, name, {}, enum_names_detail::lower, enum_names_detail::lower);
	});
	return it != kRegistry.end() ? &*it : nullptr;
}

ActionOptions options_for(ActionType type) {
	using T = ActionType;
	switch (type) {
	case T::Execute:
		return CommandOptions{};
	case T::ShowMenu:
		return MenuOptions{};
	case T::GoToDesktop:
	case T::SendToDesktop:
		return DesktopOptions{};
	case T::NextWindow:
	case T::PreviousWindow:
	case T::ToggleShowDesktop:
		return MonitorOptions{};
	case T::ToggleMaximize:
	case T::Maximize:
	case T::Unmaximize:
	case T::SendToLayer:
	case T::MoveToEdge:
	case T::GrowToEdge:
	case T::ShrinkToEdge:
	case T::DirectionalFocus:
	case T::AddDesktop:
	case T::RemoveDesktop:
	case T::SnapToEdge:
		return DirectionOptions{};
	case T::MoveResizeTo:
	case T::MoveRelative:
	case T::ResizeRelative:
		return GeometryOptions{};
	case T::Exit:
		return ExitOptions{};
	case T::AskAbout:
		return AskOptions{};
	case T::ScriptCall:
		return ScriptOptions{};
	case T::If:
	case T::ForEach:
		return BranchOptions{};
	case T::Close:
	case T::Fullscreen:
	case T::Iconify:
	case T::Shade:
	case T::Unshade:
	case T::ToggleShade:
	case T::Raise:
	case T::Lower:
	case T::Reconfigure:
	case T::ToggleDecorations:
	case T::ToggleOmnipresent:
	case T::ToggleAlwaysOnTop:
	case T::ToggleAlwaysOnBottom:
	case T::ShowAbout:
	case T::MoveToCenter:
	case T::GrowToFill:
	case T::Kill:
	case T::ClickToKill:
	case T::Decorate:
	case T::Undecorate:
	case T::RaiseLower:
	case T::ShadeLower:
	case T::UnshadeRaise:
	case T::FocusToBottom:
	case T::Unfocus:
	case T::FocusFallback:
	case T::Move:
	case T::Resize:
	case T::Focus:
	case T::Stop:
		return std::monostate{};
	}
	return std::monostate{};
}

bool Action::set_option(std::string_view name, std::string_view value) {
	auto yes = [value](bool &b) {
		b = parse<bool>(value).value_or(b);
		return true;
	};
	auto set = [value](std::string &s) {
		s = std::string(value);
		return true;
	};
	return std::visit(overloaded{
		[&](CommandOptions &o) { return name == "command" && set(o.command); },
		[&](MenuOptions &o) {
			if (name == "menu" || name == "command")
				return set(o.menu);
			if (name == "position.x")
				return set(o.x);
			if (name == "position.y")
				return set(o.y);
			return name == "position.monitor" && set(o.monitor);
		},
		[&](DesktopOptions &o) {
			if (name == "to" || name == "desktop")  /* <desktop>: Openbox 3.4 */
				return set(o.to);
			if (name == "wrap")
				return yes(o.wrap);
			if (name == "follow")
				return yes(o.follow);
			return name == "monitor" && set(o.monitor);
		},
		[&](MonitorOptions &o) { return name == "monitor" && set(o.monitor); },
		[&](DirectionOptions &o) {
			return (name == "direction" || name == "where") && set(o.direction);
		},
		[&](GeometryOptions &o) {
			for (std::string_view k : {"x", "y", "width", "height", "monitor", "left", "right",
					"top", "bottom"})
				if (name == k) {
					o.values[std::string(k)] = std::string(value);
					return true;
				}
			return false;
		},
		[&](ExitOptions &o) { return name == "prompt" && set(o.prompt); },
		[&](AskOptions &o) { return name == "id" && set(o.id); },
		[](ScriptOptions &) { return false; },
		[](BranchOptions &) { return false; },
		[](std::monostate &) { return false; },
	}, options);
}

std::optional<Action> make_action(std::string_view name, std::string_view command) {
	const ActionSpec *spec = action_spec_from_name(name);
	if (spec == nullptr)
		return std::nullopt;

	Action action{spec->type};
	if (spec->takes_command)
		action.set_option("command", command);
	if (!spec->direction.empty())
		action.set_option(std::holds_alternative<DesktopOptions>(action.options) ? "to" : "direction",
				spec->direction);
	return action;
}

}  // namespace wb
