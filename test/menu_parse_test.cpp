#include "wb_test.hpp"

#include "waybox/conditions.hpp"
#include "waybox/action_xml.hpp"
#include "waybox/menu.hpp"

using wb::Menu;
using wb::MenuFile;
using wb::MenuItem;

static const char *kSample = R"(<?xml version="1.0" encoding="UTF-8"?>
<openbox_menu xmlns="http://openbox.org/3.4/menu">
  <menu id="root-menu" label="Waybox">
    <item label="Terminal" icon="utilities-terminal">
      <action name="Execute"><command>foot</command></action>
    </item>
    <separator/>
    <separator label="Apps"/>
    <menu id="apps" label="Applications">
      <item label="Browser">
        <action name="Execute"><command>firefox</command></action>
      </item>
    </menu>
    <item label="Reconfigure">
      <action name="Reconfigure"/>
    </item>
  </menu>
</openbox_menu>
)";

WB_TEST(parse_builds_root_and_submenu) {
	MenuFile f = wb::parse_menu_xml(kSample);
	const Menu *root = f.find("root-menu");
	WB_CHECK(root != nullptr);
	WB_CHECK(root->label == "Waybox");
	/* item, separator, separator, submenu, item */
	WB_CHECK(root->items.size() == 5);

	/* the submenu "apps" is registered as its own menu */
	const Menu *apps = f.find("apps");
	WB_CHECK(apps != nullptr);
	WB_CHECK(apps->items.size() == 1);
	WB_CHECK(apps->items[0].label == "Browser");
}

WB_TEST(parse_item_kinds_and_actions) {
	MenuFile f = wb::parse_menu_xml(kSample);
	const Menu *root = f.find("root-menu");
	WB_CHECK(root != nullptr);

	WB_CHECK(root->items[0].kind == MenuItem::Kind::Entry);
	WB_CHECK(root->items[0].label == "Terminal");
	WB_CHECK(root->items[0].actions.size() == 1);
	WB_CHECK(root->items[0].actions[0].type == wb::ActionType::Execute);
	WB_CHECK(std::get<wb::CommandOptions>(root->items[0].actions[0].options).command == "foot");
	WB_CHECK(root->items[0].icon == "utilities-terminal");

	WB_CHECK(root->items[1].kind == MenuItem::Kind::Separator);
	WB_CHECK(root->items[2].kind == MenuItem::Kind::Separator);
	WB_CHECK(root->items[2].label == "Apps");  /* labelled separator */

	WB_CHECK(root->items[3].kind == MenuItem::Kind::Submenu);
	WB_CHECK(root->items[3].submenu_id == "apps");

	WB_CHECK(root->items[4].kind == MenuItem::Kind::Entry);
	WB_CHECK(root->items[4].actions.size() == 1);
	WB_CHECK(root->items[4].actions[0].type == wb::ActionType::Reconfigure);
}

WB_TEST(parse_empty_and_garbage_is_safe) {
	WB_CHECK(wb::parse_menu_xml("").menus.empty());
	WB_CHECK(wb::parse_menu_xml("not xml at all").find("root-menu") == nullptr);
}

WB_TEST(parse_records_pipe_menu_command) {
	MenuFile f = wb::parse_menu_xml(R"(<openbox_menu>
  <menu id="root-menu" label="Root">
    <menu id="apps" label="Applications" execute="openbox-menu"/>
    <menu id="bare" execute="gen --bare"/>
  </menu>
</openbox_menu>)");
	const wb::Menu *apps = f.find("apps");
	WB_CHECK(apps != nullptr);
	WB_CHECK(apps->execute == "openbox-menu");
	WB_CHECK(apps->items.empty());
	/* A pipe menu without a label is still a definition, not a reference. */
	const wb::Menu *bare = f.find("bare");
	WB_CHECK(bare != nullptr && bare->execute == "gen --bare");
	const wb::Menu *root = f.find("root-menu");
	WB_CHECK(root != nullptr && root->items.size() == 2);
	WB_CHECK(root->items[0].kind == wb::MenuItem::Kind::Submenu);
	WB_CHECK(root->items[0].submenu_id == "apps");
}

WB_TEST(parse_pipe_menu_output) {
	MenuFile f = wb::parse_pipe_menu(R"(<openbox_pipe_menu>
  <item label="Terminal"><action name="Execute"><execute>foot</execute></action></item>
  <separator/>
  <menu id="games" label="Games">
    <item label="Chess"><action name="Execute"><execute>gnome-chess</execute></action></item>
  </menu>
  <menu id="more" label="More" execute="gen more"/>
</openbox_pipe_menu>)", "apps", "Applications");
	const wb::Menu *apps = f.find("apps");
	WB_CHECK(apps != nullptr);
	WB_CHECK(apps->label == "Applications");
	WB_CHECK(apps->items.size() == 4);
	WB_CHECK(apps->items[0].label == "Terminal");
	WB_CHECK(apps->items[0].actions.size() == 1);
	WB_CHECK(apps->items[1].kind == wb::MenuItem::Kind::Separator);
	WB_CHECK(apps->items[2].submenu_id == "games");
	const wb::Menu *games = f.find("games");
	WB_CHECK(games != nullptr && games->items.size() == 1);
	/* Pipe menus can nest further pipe menus. */
	const wb::Menu *more = f.find("more");
	WB_CHECK(more != nullptr && more->execute == "gen more");
}

WB_TEST(parse_pipe_menu_rejects_garbage) {
	WB_CHECK(wb::parse_pipe_menu("not xml at all", "x", "X").menus.empty());
	WB_CHECK(wb::parse_pipe_menu("", "x", "X").menus.empty());
	/* Truncated output (e.g. a script killed mid-write) is not accepted. */
	WB_CHECK(wb::parse_pipe_menu("<openbox_pipe_menu><item label=\"a\">", "x", "X")
			.menus.empty());
}

WB_TEST(parse_pipe_menu_cdata_command) {
	/* obamenu (and others) wrap commands in CDATA. */
	MenuFile f = wb::parse_pipe_menu(R"(<?xml version="1.0" encoding="UTF-8" ?>
<openbox_pipe_menu xmlns="http://openbox.org/">
<menu id="openbox-Office" label="Office">
<item label="Viewer"><action name="Execute"><command><![CDATA[papers --flag]]></command></action></item>
</menu>
</openbox_pipe_menu>)", "apps", "Applications");
	const wb::Menu *office = f.find("openbox-Office");
	WB_CHECK(office != nullptr && office->items.size() == 1);
	WB_CHECK(office->items[0].actions.size() == 1);
	WB_CHECK(std::get<wb::CommandOptions>(office->items[0].actions[0].options).command == "papers --flag");
}

WB_TEST(parse_desktop_action_options) {
	MenuFile f = wb::parse_menu_xml(R"(<?xml version="1.0" encoding="UTF-8"?>
<openbox_menu xmlns="http://openbox.org/3.4/menu">
  <menu id="root-menu" label="Root">
    <item label="Two"><action name="GoToDesktop"><to>2</to></action></item>
    <item label="Right"><action name="GoToDesktop"><to> right </to><wrap>no</wrap></action></item>
    <item label="Send"><action name="SendToDesktop"><to>3</to><follow>no</follow></action></item>
    <item label="Old"><action name="SendToDesktop"><desktop>last</desktop></action></item>
    <item label="Sticky"><action name="ToggleOmnipresent"/></item>
  </menu>
</openbox_menu>
)");
	const Menu *root = f.find("root-menu");
	WB_CHECK(root != nullptr && root->items.size() == 5);
	if (root == nullptr || root->items.size() != 5)
		return;
	const wb::Action &two = root->items[0].actions.at(0);
	WB_CHECK(two.type == wb::ActionType::GoToDesktop);
	const auto &two_to = std::get<wb::DesktopOptions>(two.options);
	WB_CHECK(two_to.to == "2" && two_to.wrap && two_to.follow);
	const wb::Action &right = root->items[1].actions.at(0);
	const auto &right_to = std::get<wb::DesktopOptions>(right.options);
	WB_CHECK(right_to.to == "right" && !right_to.wrap);
	const wb::Action &send = root->items[2].actions.at(0);
	WB_CHECK(send.type == wb::ActionType::SendToDesktop);
	const auto &send_to = std::get<wb::DesktopOptions>(send.options);
	WB_CHECK(send_to.to == "3" && !send_to.follow);
	WB_CHECK(std::get<wb::DesktopOptions>(root->items[3].actions.at(0).options).to == "last");
	WB_CHECK(root->items[4].actions.at(0).type ==
			wb::ActionType::ToggleOmnipresent);
}

WB_TEST(parse_command_text_is_joined_and_trimmed) {
	/* Indenting around a CDATA section, and a comment splitting the text,
	 * don't change the command (Openbox joins and trims it). */
	MenuFile f = wb::parse_menu_xml(R"(<openbox_menu><menu id="root-menu">
  <item label="A"><action name="Execute"><command>
    <![CDATA[foo && bar]]>
  </command></action></item>
  <item label="B"><action name="Execute"><execute>foo<!-- x --> bar</execute></action></item>
</menu></openbox_menu>)");
	const Menu *root = f.find("root-menu");
	WB_CHECK(root != nullptr && root->items.size() == 2);
	WB_CHECK(std::get<wb::CommandOptions>(root->items[0].actions[0].options).command == "foo && bar");
	WB_CHECK(std::get<wb::CommandOptions>(root->items[1].actions[0].options).command == "foo bar");
}

WB_TEST(parse_bare_reference_takes_the_menu_label) {
	/* <menu id="..."/> shows as the menu it refers to (Openbox); one with
	 * a label of its own, or one that refers to nothing, keeps its own. */
	MenuFile f = wb::parse_menu_xml(R"(<openbox_menu>
<menu id="apps" label="Applications"><item label="A"/></menu>
<menu id="root-menu">
  <menu id="apps"/>
  <menu id="lua-windows"/>
</menu></openbox_menu>)");
	const Menu *root = f.find("root-menu");
	WB_CHECK(root != nullptr && root->items.size() == 2);
	WB_CHECK(root->items[0].kind == MenuItem::Kind::Submenu);
	WB_CHECK(root->items[0].label == "Applications");
	WB_CHECK(root->items[1].submenu_id == "lua-windows");
	WB_CHECK(root->items[1].label.empty());
}

WB_TEST(parse_applications_menu_type) {
	/* <menu type="applications"/> defines a menu (built when it opens),
	 * even with no label or children of its own. */
	MenuFile f = wb::parse_menu_xml(R"(<openbox_menu><menu id="root-menu">
  <menu id="applications" label="Applications" type="applications"/>
</menu></openbox_menu>)");
	const Menu *apps = f.find("applications");
	WB_CHECK(apps != nullptr && apps->type == "applications");
	WB_CHECK(apps->items.empty());
	const Menu *root = f.find("root-menu");
	WB_CHECK(root != nullptr && root->items.size() == 1);
	WB_CHECK(root->items[0].kind == MenuItem::Kind::Submenu);
	WB_CHECK(root->items[0].submenu_id == "applications");
}

WB_TEST(parse_if_and_foreach) {
	/* Openbox's conditional actions, as a menu item or binding has them. */
	MenuFile f = wb::parse_menu_xml(R"(<openbox_menu><menu id="root-menu">
  <item label="Max"><action name="If">
    <title type="regex">Firefox$</title><maximized>no</maximized>
    <then><action name="Maximize"/><action name="Raise"/></then>
    <else><action name="Unmaximize"/></else>
  </action></item>
  <item label="Each"><action name="ForEach">
    <query target="focus"><class>foot</class></query>
    <query><desktop>current</desktop><shaded>yes</shaded></query>
    <query><desktop>2</desktop><activedesktop>3</activedesktop></query>
    <then><action name="If"><fullscreen>yes</fullscreen><then><action name="Stop"/></then></action></then>
    <none><action name="Execute"><command>notify-send none</command></action></none>
  </action></item>
</menu></openbox_menu>)");
	const Menu *root = f.find("root-menu");
	WB_CHECK(root != nullptr && root->items.size() == 2);
	const wb::Action &a = root->items[0].actions.at(0);
	WB_CHECK(a.type == wb::ActionType::If && std::get<wb::BranchOptions>(a.options).conditional != nullptr);
	const wb::Conditional &c = *std::get<wb::BranchOptions>(a.options).conditional;
	WB_CHECK(c.queries.size() == 1);  /* the conditions in the action itself */
	WB_CHECK(c.queries[0].title.set && c.queries[0].title.kind == wb::TextMatch::Kind::Regex);
	WB_CHECK(c.queries[0].maximized == false);
	WB_CHECK(c.then_actions.size() == 2 && c.then_actions[0].type == wb::ActionType::Maximize);
	WB_CHECK(c.else_actions.size() == 1 && c.else_actions[0].type == wb::ActionType::Unmaximize);

	const wb::Action &e = root->items[1].actions.at(0);
	WB_CHECK(e.type == wb::ActionType::ForEach && std::get<wb::BranchOptions>(e.options).conditional != nullptr);
	const wb::Conditional &ec = *std::get<wb::BranchOptions>(e.options).conditional;
	WB_CHECK(ec.queries.size() == 3);
	WB_CHECK(ec.queries[0].focus_target && ec.queries[0].cls.pattern == "foot");
	WB_CHECK(!ec.queries[1].focus_target);
	WB_CHECK(ec.queries[1].desktop == wb::Query::Desktop::Current && ec.queries[1].shaded == true);
	WB_CHECK(!ec.queries[1].active_desktop);  /* not asked */
	/* rc.xml's numbers are 1-based. */
	WB_CHECK(ec.queries[2].desktop == wb::Query::Desktop::Number &&
			ec.queries[2].numbered_desktop == wb::DesktopIndex::from_number(2));
	WB_CHECK(ec.queries[2].active_desktop == wb::DesktopIndex::from_number(3));
	/* Nested: an If in a ForEach branch, with a Stop in it. */
	WB_CHECK(ec.then_actions.size() == 1 && std::get<wb::BranchOptions>(ec.then_actions[0].options).conditional != nullptr);
	WB_CHECK(std::get<wb::BranchOptions>(ec.then_actions[0].options).conditional->then_actions.at(0).type == wb::ActionType::Stop);
	WB_CHECK(ec.none_actions.size() == 1 && std::get<wb::CommandOptions>(ec.none_actions[0].options).command == "notify-send none");
}

WB_TEST(parse_if_nesting_is_bounded) {
	/* Twenty nested Ifs: past the limit they're dropped, nothing breaks. */
	std::string xml = "<openbox_menu><menu id=\"root-menu\"><item label=\"Deep\">";
	for (int i = 0; i < 20; ++i)
		xml += "<action name=\"If\"><then>";
	xml += "<action name=\"Raise\"/>";
	for (int i = 0; i < 20; ++i)
		xml += "</then></action>";
	xml += "</item></menu></openbox_menu>";
	MenuFile f = wb::parse_menu_xml(xml);
	const Menu *root = f.find("root-menu");
	WB_CHECK(root != nullptr && root->items.size() == 1);
	int depth = 0;
	const wb::Action *a = root->items[0].actions.empty() ? nullptr : &root->items[0].actions[0];
	while (a != nullptr && std::get<wb::BranchOptions>(a->options).conditional != nullptr) {
		const wb::Conditional &c = *std::get<wb::BranchOptions>(a->options).conditional;
		++depth;
		a = c.then_actions.empty() ? nullptr : &c.then_actions[0];
	}
	WB_CHECK(depth == 16);
}

WB_TEST(menu_with_an_xml_error_is_refused) {
	std::string why;
	MenuFile f = wb::parse_menu_xml("<openbox_menu>\n<menu id=\"root-menu\"><item label=\"Rock & Roll\"/></menu>"
			"</openbox_menu>", &why, "/x/menu.xml");
	WB_CHECK(f.menus.empty() && why.starts_with("/x/menu.xml, line 2: "));
	why.clear();
	f = wb::parse_menu_xml(kSample, &why);
	WB_CHECK(why.empty() && f.find("root-menu") != nullptr);
}

WB_TEST(menu_label_shortcut_marks) {
	auto label = [](const char *text) {
		MenuFile f = wb::parse_menu_xml(std::string("<openbox_menu><menu id=\"m\"><item label=\"") + text +
				"\"/></menu></openbox_menu>");
		return f.find("m")->items[0].label;
	};
	WB_CHECK(label("_Terminal") == "Terminal" && label("Log _out") == "Log out");
	WB_CHECK(label("my__file") == "my_file" && label("a _ b") == "a _ b");
	WB_CHECK(label("_a_b") == "a_b" && label("Exit_") == "Exit");
	WB_CHECK(label("__") == "_" && label("___x") == "_x" && label("plain").size() == 5);
}

WB_TEST(unknown_action_is_said_and_left_out) {
	static std::string said;
	wb::set_xml_warning([](const std::string &t) { said += t + "\n"; });
	MenuFile f = wb::parse_menu_xml("<openbox_menu><menu id=\"root-menu\"><item label=\"x\">\n"
			"<action name=\"Bogus\"/><action name=\"exit\"/></item></menu></openbox_menu>");
	wb::set_xml_warning(nullptr);
	WB_CHECK(f.menus.size() == 1 && f.menus[0].items.size() == 1 && f.menus[0].items[0].actions.size() == 1);
	WB_CHECK(said == "menu.xml, line 2: no action \"Bogus\": ignored\n");
}
