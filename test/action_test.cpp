#include "wb_test.hpp"

#include "waybox/action.hpp"

#include <utility>

using namespace wb;

WB_TEST(registry_lookup_by_name) {
	const ActionSpec *exec = action_spec_from_name("Execute");
	WB_CHECK(exec != nullptr);
	WB_CHECK(exec->type == ActionType::Execute);
	WB_CHECK(exec->takes_command);

	const ActionSpec *close = action_spec_from_name("Close");
	WB_CHECK(close != nullptr);
	WB_CHECK(close->type == ActionType::Close);
	WB_CHECK(!close->takes_command);

	for (const char *name : {"Raise", "Lower"}) {
		const ActionSpec *spec = action_spec_from_name(name);
		WB_CHECK(spec != nullptr);
		if (spec != nullptr)
			WB_CHECK(!spec->takes_command);
	}

	/* window-state actions */
	WB_CHECK(action_spec_from_name("Fullscreen") != nullptr);
	WB_CHECK(action_spec_from_name("Fullscreen")->type == ActionType::Fullscreen);
	WB_CHECK(action_spec_from_name("ToggleMaximizeHorizontal") != nullptr);
	WB_CHECK(action_spec_from_name("ToggleMaximizeVertical") != nullptr);
	WB_CHECK(action_spec_from_name("ToggleDecorations") != nullptr);
	WB_CHECK(action_spec_from_name("ToggleDecorations")->type ==
			ActionType::ToggleDecorations);
}

WB_TEST(registry_rejects_unknown_and_is_case_sensitive) {
	WB_CHECK(action_spec_from_name("DoesNotExist") == nullptr);
	WB_CHECK(action_spec_from_name("") == nullptr);
	/* Openbox action names are case-sensitive. */
	WB_CHECK(action_spec_from_name("execute") == action_spec_from_name("Execute"));
	WB_CHECK(action_spec_from_name("IF") == action_spec_from_name("If"));
	WB_CHECK(action_spec_from_name("Exec") == nullptr);
}

WB_TEST(make_action_captures_command_only_when_taken) {
	auto exec = make_action("Execute", "foot --hold");
	WB_CHECK(exec.has_value());
	WB_CHECK(exec->type == ActionType::Execute);
	WB_CHECK_EQ(std::get<wb::CommandOptions>(exec->options).command, std::string("foot --hold"));

	/* A non-command action ignores any command text. */
	auto close = make_action("Close", "ignored");
	WB_CHECK(close.has_value());
	WB_CHECK(close->type == ActionType::Close);
	WB_CHECK(std::holds_alternative<std::monostate>(close->options));
}

WB_TEST(make_action_rejects_unknown_names) {
	WB_CHECK(!make_action("Bogus", "").has_value());
	WB_CHECK(!make_action("", "x").has_value());
}

WB_TEST(every_registered_action_round_trips) {
	for (const ActionSpec &spec : action_registry()) {
		const ActionSpec *got = action_spec_from_name(spec.name);
		WB_CHECK(got != nullptr);
		if (got != nullptr) {
			WB_CHECK(got->type == spec.type);
			WB_CHECK(got->takes_command == spec.takes_command);
		}
		auto action = make_action(spec.name, "cmd");
		WB_CHECK(action.has_value());
		if (action.has_value())
			WB_CHECK(action->type == spec.type);
	}
}

WB_TEST(focus_action) {
	const ActionSpec *focus = action_spec_from_name("Focus");
	WB_CHECK(focus != nullptr);
	WB_CHECK(focus->type == ActionType::Focus);
	WB_CHECK(!focus->takes_command);
}

WB_TEST(openbox_action_names) {
	/* Openbox's names, and the direction each implies. */
	struct Case { const char *name; ActionType type; const char *direction; };
	const Case cases[] = {
		{"ToggleFullscreen", ActionType::Fullscreen, ""},
		{"Fullscreen", ActionType::Fullscreen, ""},  /* Waybox's earlier name */
		{"ToggleShade", ActionType::ToggleShade, ""},
		{"Maximize", ActionType::Maximize, ""},
		{"MaximizeFull", ActionType::Maximize, "both"},
		{"MaximizeHorz", ActionType::Maximize, "horizontal"},
		{"MaximizeVert", ActionType::Maximize, "vertical"},
		{"Unmaximize", ActionType::Unmaximize, ""},
		{"UnmaximizeHorz", ActionType::Unmaximize, "horizontal"},
		{"ToggleMaximize", ActionType::ToggleMaximize, ""},
		{"ToggleMaximizeFull", ActionType::ToggleMaximize, "both"},
		{"ToggleMaximizeHorz", ActionType::ToggleMaximize, "horizontal"},
		{"ToggleMaximizeVert", ActionType::ToggleMaximize, "vertical"},
		{"ToggleMaximizeHorizontal", ActionType::ToggleMaximize, "horizontal"},
		{"ToggleMaximizeVertical", ActionType::ToggleMaximize, "vertical"},
		{"SendToTopLayer", ActionType::SendToLayer, "top"},
		{"SendToNormalLayer", ActionType::SendToLayer, "normal"},
		{"SendToBottomLayer", ActionType::SendToLayer, "bottom"},
		{"ToggleAlwaysOnTop", ActionType::ToggleAlwaysOnTop, ""},
		{"ToggleAlwaysOnBottom", ActionType::ToggleAlwaysOnBottom, ""},
		{"Restart", ActionType::Reconfigure, ""},  /* nothing to keep across one */
		{"RemoveDesktopCurrent", ActionType::RemoveDesktop, "current"},
		{"DirectionalFocusNorthEast", ActionType::DirectionalFocus, "northeast"},
	};
	for (const Case &c : cases) {
		auto a = make_action(c.name, "");
		WB_CHECK(a.has_value());
		WB_CHECK(a && a->type == c.type);
		const auto *d = a ? std::get_if<wb::DirectionOptions>(&a->options) : nullptr;
		WB_CHECK((d != nullptr ? d->direction : std::string()) == c.direction);
	}
}

/* Each kind of action takes its own options, by rc.xml's names; the rest
 * are ignored (false), as Openbox ignores them. */
WB_TEST(set_option_by_kind) {
	wb::Action go{ActionType::GoToDesktop};
	WB_CHECK(go.set_option("to", "next") && std::get<wb::DesktopOptions>(go.options).to == "next");
	WB_CHECK(go.set_option("desktop", "3") && std::get<wb::DesktopOptions>(go.options).to == "3");
	WB_CHECK(go.set_option("wrap", "No") && !std::get<wb::DesktopOptions>(go.options).wrap);
	WB_CHECK(go.set_option("wrap", "maybe") && !std::get<wb::DesktopOptions>(go.options).wrap);  /* kept */
	WB_CHECK(go.set_option("follow", "off") && !std::get<wb::DesktopOptions>(go.options).follow);
	WB_CHECK(go.set_option("follow", "True") && std::get<wb::DesktopOptions>(go.options).follow);
	WB_CHECK(go.set_option("monitor", "2") && std::get<wb::DesktopOptions>(go.options).monitor == "2");
	WB_CHECK(!go.set_option("direction", "left") && !go.set_option("x", "1"));

	wb::Action snap{ActionType::SnapToEdge};
	WB_CHECK(snap.set_option("direction", "up-left") &&
			std::get<wb::DirectionOptions>(snap.options).direction == "up-left");
	wb::Action add{ActionType::AddDesktop};
	WB_CHECK(add.set_option("where", "current") &&
			std::get<wb::DirectionOptions>(add.options).direction == "current");  /* Openbox's <where> */

	wb::Action move{ActionType::MoveResizeTo};
	for (const char *k : {"x", "y", "width", "height", "monitor"})
		WB_CHECK(move.set_option(k, "10"));
	WB_CHECK(std::get<wb::GeometryOptions>(move.options).values.size() == 5);
	WB_CHECK(!move.set_option("to", "2") && !move.set_option("prompt", "no"));
	wb::Action rel{ActionType::ResizeRelative};
	WB_CHECK(rel.set_option("left", "-5") && std::get<wb::GeometryOptions>(rel.options).values.at("left") == "-5");

	wb::Action menu{ActionType::ShowMenu};
	WB_CHECK(menu.set_option("menu", "root-menu") && menu.set_option("position.x", "center") &&
			menu.set_option("position.monitor", "all"));
	const auto &m = std::get<wb::MenuOptions>(menu.options);
	WB_CHECK(m.menu == "root-menu" && m.x == "center" && m.y.empty() && m.monitor == "all");
	WB_CHECK(!menu.set_option("x", "5"));  /* ShowMenu's are inside <position> */

	wb::Action next{ActionType::NextWindow};
	WB_CHECK(next.set_option("monitor", "all") &&
			std::get<wb::MonitorOptions>(next.options).monitor == "all");
	wb::Action exit{ActionType::Exit};
	WB_CHECK(exit.set_option("prompt", "no") && std::get<wb::ExitOptions>(exit.options).prompt == "no");
	wb::Action exec{ActionType::Execute};
	WB_CHECK(exec.set_option("command", "foot") &&
			std::get<wb::CommandOptions>(exec.options).command == "foot");
	WB_CHECK(!exec.set_option("to", "2"));

	/* Kinds with no options take none. */
	wb::Action close{ActionType::Close};
	WB_CHECK(!close.set_option("to", "2") && !close.set_option("direction", "up"));
	WB_CHECK(std::holds_alternative<std::monostate>(close.options));
	/* get_if: its own kind's, else nothing (never a throw). */
	WB_CHECK(close.get_if<wb::DesktopOptions>() == nullptr);
	WB_CHECK(go.get_if<wb::DesktopOptions>() == &std::get<wb::DesktopOptions>(go.options));
	WB_CHECK(std::as_const(go).get_if<wb::MenuOptions>() == nullptr);
	wb::Action branch{ActionType::If};
	WB_CHECK(!branch.set_option("desktop", "2"));  /* an If's <desktop> is a condition */
}

/* Every registered action is made with its type's options, and the
 * directions the name implies land in them. */
WB_TEST(registry_actions_hold_their_kind) {
	for (const wb::ActionSpec &spec : wb::action_registry()) {
		auto a = make_action(spec.name, "x");
		WB_CHECK(a.has_value());
		if (!a)
			continue;
		WB_CHECK(a->options.index() == wb::options_for(spec.type).index());
		if (!spec.direction.empty())
			WB_CHECK(std::holds_alternative<wb::DesktopOptions>(a->options)
					? std::get<wb::DesktopOptions>(a->options).to == spec.direction
					: std::get<wb::DirectionOptions>(a->options).direction == spec.direction);
		if (spec.takes_command)
			WB_CHECK(std::holds_alternative<wb::CommandOptions>(a->options)
					? std::get<wb::CommandOptions>(a->options).command == "x"
					: std::get<wb::MenuOptions>(a->options).menu == "x");
	}
}


WB_TEST(openbox_34_desktop_names) {
	auto left = make_action("SendToDesktopLeft", "");
	WB_CHECK(left && left->type == ActionType::SendToDesktop && left->get_if<DesktopOptions>()->to == "left");
	auto next = make_action("DesktopNext", "");
	WB_CHECK(next && next->type == ActionType::GoToDesktop && next->get_if<DesktopOptions>()->to == "next");
	auto to = make_action("Desktop", "");
	WB_CHECK(to && to->set_option("desktop", "3") && to->get_if<DesktopOptions>()->to == "3");
}
