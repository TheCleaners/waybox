#include "wb_test.hpp"

#include "waybox/menu_doc.hpp"
#include <sstream>
#include <cstdlib>
#include <unistd.h>
#include <sys/stat.h>
#include <fstream>
#include <filesystem>

using wb::MenuDocument;
using wb::MenuEntry;
using K = MenuEntry::Kind;

namespace {

const char *kMenu = R"(<?xml version="1.0" encoding="UTF-8"?>
<openbox_menu xmlns="http://openbox.org/3.4/menu">
<!-- my menu -->
<menu id="root-menu" label="Waybox">
  <menu id="applications" label="Applications" icon="applications-other" type="applications"/>
  <separator/>
  <item label="Terminal" icon="utilities-terminal">
    <action name="Execute"><execute>foot</execute></action>
  </item>
  <!-- tools -->
  <menu id="tools" label="Tools">
    <item label="Calculator"><action name="Execute"><command>gnome-calculator</command></action></item>
    <separator label="More"/>
  </menu>
  <menu id="places"/>
  <menu id="recent" label="Recent" execute="recent-files-menu"/>
  <item label="Exit" weird="1"><action name="Exit"/></item>
</menu>
<menu id="places" label="Places">
  <item label="Home"><action name="Execute"><command>xdg-open ~</command></action></item>
</menu>
</openbox_menu>
)";

}  // namespace

WB_TEST(menu_read) {
	auto d = MenuDocument::from_string(kMenu);
	WB_CHECK(d.has_value());
	if (!d)
		return;
	WB_CHECK((d->menu_ids() == std::vector<std::string>{"root-menu", "places"}));
	auto root = d->menu("root-menu");
	WB_CHECK(root.has_value() && root->kind == K::Submenu && root->label == "Waybox");
	if (!root || root->children.size() != 7)
		return;
	const auto &c = root->children;
	WB_CHECK(c[0].kind == K::Applications && c[0].icon == "applications-other");
	WB_CHECK(c[1].kind == K::Separator && c[1].label.empty());
	WB_CHECK(c[2].kind == K::Item && c[2].label == "Terminal" && c[2].actions.size() == 1 &&
			c[2].actions[0].name == "Execute");
	WB_CHECK(c[3].kind == K::Submenu && c[3].id == "tools" && c[3].children.size() == 2);
	WB_CHECK(c[3].children[1].kind == K::Separator && c[3].children[1].label == "More");
	WB_CHECK(c[4].kind == K::Reference && c[4].id == "places");
	WB_CHECK(c[5].kind == K::Pipe && c[5].execute == "recent-files-menu");
	WB_CHECK(c[6].label == "Exit" && (c[6].kept == std::vector<std::string>{"weird"}));
	/* A menu defined inline is found by id too. */
	auto tools = d->menu("tools");
	WB_CHECK(tools.has_value() && tools->children.size() == 2);
	WB_CHECK(!d->menu("nope").has_value());
	WB_CHECK(!MenuDocument::from_string("<openbox_menu><menu").has_value());
	/* Unchanged, written back as it was read (the blank line after the
	 * declaration too). */
	std::string spaced = std::string(kMenu).replace(std::string(kMenu).find("\n"), 1, "\n\n");
	auto s = MenuDocument::from_string(spaced);
	WB_CHECK(s.has_value() && s->to_string() == spaced);
}

WB_TEST(menu_edit_in_place) {
	auto d = MenuDocument::from_string(kMenu);
	WB_CHECK(d.has_value());
	if (!d)
		return;
	/* An item's label, icon and command. */
	MenuEntry term = d->menu("root-menu")->children[2];
	term.label = "Console";
	term.icon = "";
	term.actions[0].options = {{"command", "alacritty"}};
	WB_CHECK(d->set("root-menu", {2}, term));
	/* Inside a submenu. */
	MenuEntry calc = d->menu("root-menu")->children[3].children[0];
	calc.label = "Calc";
	WB_CHECK(d->set("root-menu", {3, 0}, calc));
	std::string out = d->to_string();
	WB_CHECK(out.find("<!-- my menu -->") != std::string::npos);
	WB_CHECK(out.find("<!-- tools -->") != std::string::npos);
	WB_CHECK(out.find("label=\"Console\"") != std::string::npos);
	WB_CHECK(out.find("icon=\"utilities-terminal\"") == std::string::npos);
	WB_CHECK(out.find("<command>alacritty</command>") != std::string::npos);
	WB_CHECK(out.find("label=\"Calc\"") != std::string::npos);
	WB_CHECK(out.find("weird=\"1\"") != std::string::npos);
	auto again = MenuDocument::from_string(out);
	WB_CHECK(again.has_value() && again->menu("root-menu")->children[2] == term);

	/* Another kind: the pipe menu becomes an item. */
	MenuEntry lock;
	lock.kind = K::Item;
	lock.label = "Lock";
	lock.actions = {{"Execute", {{"command", "swaylock"}}, false}};
	WB_CHECK(d->set("root-menu", {5}, lock));
	auto root = d->menu("root-menu");
	WB_CHECK(root->children.size() == 7 && root->children[5] == lock);
	WB_CHECK(d->to_string().find("recent-files-menu") == std::string::npos);
	WB_CHECK(!d->set("root-menu", {9}, lock));
	WB_CHECK(!d->set("root-menu", {}, lock));
}

WB_TEST(menu_insert_move_remove) {
	auto d = MenuDocument::from_string(kMenu);
	WB_CHECK(d.has_value());
	if (!d)
		return;
	/* A new submenu with its entries, on lines of their own. */
	MenuEntry games;
	games.kind = K::Submenu;
	games.id = "games";
	games.label = "Games";
	MenuEntry chess;
	chess.kind = K::Item;
	chess.label = "Chess";
	chess.actions = {{"Execute", {{"command", "gnome-chess"}}, false}};
	games.children = {chess};
	WB_CHECK(d->insert("root-menu", {}, 2, games));
	auto root = d->menu("root-menu");
	WB_CHECK(root->children.size() == 8 && root->children[2] == games);
	WB_CHECK(d->to_string().find("\n  <menu id=\"games\" label=\"Games\">\n    <item "
			"label=\"Chess\">") != std::string::npos);
	/* Into a submenu, at its end. */
	MenuEntry sep;
	sep.kind = K::Separator;
	WB_CHECK(d->insert("root-menu", {4}, 2, sep));
	WB_CHECK(d->menu("tools")->children.size() == 3);
	WB_CHECK(!d->insert("root-menu", {4}, 9, sep));
	WB_CHECK(!d->insert("root-menu", {3}, 0, sep));  /* an item holds no entries */

	/* Moved: Terminal (now 3) into Tools, first. */
	WB_CHECK(d->move("root-menu", {3}, {3}, 0));  /* after it's out, Tools is 3 */
	root = d->menu("root-menu");
	WB_CHECK(root->children[3].id == "tools" && root->children[3].children[0].label == "Terminal");
	/* Out again, to the end of the menu. */
	WB_CHECK(d->move("root-menu", {3, 0}, {}, root->children.size()));
	root = d->menu("root-menu");
	WB_CHECK(root->children.back().label == "Terminal");
	/* Not into itself; and a bad target leaves it where it was. */
	WB_CHECK(!d->move("root-menu", {3}, {3}, 0));
	WB_CHECK(!d->move("root-menu", {0}, {42}, 0));
	root = d->menu("root-menu");
	WB_CHECK(root->children[0].kind == K::Applications && root->children[3].id == "tools");

	/* Removed. */
	size_t n = root->children.size();
	WB_CHECK(d->remove("root-menu", {1}));
	WB_CHECK(d->menu("root-menu")->children.size() == n - 1);
	WB_CHECK(!d->remove("root-menu", {99}));
	WB_CHECK(d->to_string().find("<!-- my menu -->") != std::string::npos);
	/* Still a menu Waybox reads. */
	WB_CHECK(MenuDocument::from_string(d->to_string()).has_value());
}

/* A link and a FIFO planted at the old temporary name (menu.xml.new):
 * the save writes a file of its own, the link's target untouched, the
 * FIFO not opened. */
WB_TEST(menu_save_ignores_planted_temporary_names) {
	namespace fs = std::filesystem;
	char tmpl[] = "/tmp/wb-menudoc-XXXXXX";
	WB_CHECK(mkdtemp(tmpl) != nullptr);
	fs::path dir = tmpl;
	auto read = [](const fs::path &p) {
		std::ifstream f(p);
		std::stringstream ss;
		ss << f.rdbuf();
		return ss.str();
	};
	for (bool fifo : {false, true}) {
		fs::path menu = dir / (fifo ? "f" : "l") / "menu.xml";
		fs::create_directories(menu.parent_path());
		fs::path victim = dir / "victim";
		{
			std::ofstream(victim) << "keep";
		}
		if (fifo)
			WB_CHECK(::mkfifo((menu.string() + ".new").c_str(), 0600) == 0);
		else
			fs::create_symlink(victim, menu.string() + ".new");
		auto d = MenuDocument::from_string(kMenu);
		WB_CHECK(d.has_value());
		if (!d)
			continue;
		std::string err;
		WB_CHECK(d->save_file(menu.string(), &err));
		WB_CHECK(read(menu) == d->to_string());
		WB_CHECK(read(victim) == "keep");
	}
	fs::remove_all(dir);
}

/* What the editor has no words for stays as it's written: an entry's label
 * or icon changed, or another of its actions, leaves If's branches, the
 * nested startup notification and the comments between them. */
WB_TEST(menu_keeps_actions_it_does_not_understand) {
	const std::string advanced =
		"<action name=\"If\"><maximized>yes</maximized>\n"
		"      <then><action name=\"Unmaximize\"/></then>\n"
		"      <else><action name=\"Maximize\"/></else></action>";
	const std::string notify =
		"<action name=\"Execute\"><command>foot</command><startupnotify>"
		"<enabled>yes</enabled><name>Foot</name></startupnotify></action>";
	auto d = MenuDocument::from_string("<openbox_menu>\n<menu id=\"root-menu\" label=\"W\">\n"
			"  <item label=\"One\">\n    " + advanced + "\n  </item>\n"
			"  <item label=\"Two\">\n    <!-- first -->\n    <action name=\"Raise\" mine=\"1\"/>\n"
			"    <!-- then -->\n    " + notify + "\n    <action name=\"Execute\">"
			"<!-- why --><command>true</command></action>\n  </item>\n</menu>\n</openbox_menu>\n");
	WB_CHECK(d.has_value());
	if (!d)
		return;
	std::string text = d->to_string();
	auto expect = [&](const std::string &from, const std::string &to) {
		size_t at = text.find(from);
		WB_CHECK(at != std::string::npos);
		if (at != std::string::npos)
			text.replace(at, from.size(), to);
		WB_CHECK_EQ(d->to_string(), text);
	};
	MenuEntry one = d->menu("root-menu")->children[0];
	WB_CHECK(one.actions.size() == 1 && one.actions[0].advanced);
	one.label = "Uno";
	WB_CHECK(d->set("root-menu", {0}, one));
	expect("label=\"One\"", "label=\"Uno\"");
	/* Another action of the same entry changed: only its own text. */
	MenuEntry two = d->menu("root-menu")->children[1];
	WB_CHECK(two.actions.size() == 3 && two.actions[1].advanced);
	two.actions[2].options[0].second = "a & b";
	WB_CHECK(d->set("root-menu", {1}, two));
	expect("<command>true</command>", "<command>a &amp; b</command>");
	two.actions[0].name = "Lower";
	WB_CHECK(d->set("root-menu", {1}, two));
	expect("name=\"Raise\"", "name=\"Lower\"");
	/* One taken away, and one put between: the rest where they are. */
	two.actions.erase(two.actions.begin());
	two.actions.insert(two.actions.begin() + 1, {"Focus", {}, false});
	WB_CHECK(d->set("root-menu", {1}, two));
	WB_CHECK(d->menu("root-menu")->children[1] == two);
	std::string out = d->to_string();
	WB_CHECK(out.find(notify) != std::string::npos && out.find("<!-- why -->") != std::string::npos);
	/* An advanced one replaced by a simple one: nothing of it left. */
	one.actions = {{"Execute", {{"maximized", "no"}, {"then", ""}, {"else", ""}}, false}};
	WB_CHECK(d->set("root-menu", {0}, one));
	WB_CHECK(d->to_string().find("Unmaximize") == std::string::npos);
	WB_CHECK(d->menu("root-menu")->children[0] == one);
}

/* Lines, declaration and characters as the file has them. */
WB_TEST(menu_text_keeps_its_style) {
	const std::string text = "<?xml version=\"1.0\"?>\r\n\r\n<openbox_menu>\r\n"
			"<menu id=\"root-menu\" label=\"M\">\r\n"
			"  <item label=\"Gr\xC3\xBCn\"><action name=\"Exit\"/></item>\r\n</menu>\r\n</openbox_menu>\r\n";
	auto d = MenuDocument::from_string(text);
	WB_CHECK(d.has_value());
	WB_CHECK_EQ(d->to_string(), text);
	auto latin = MenuDocument::from_string("<?xml version=\"1.0\" encoding=\"ISO-8859-1\"?>\n"
			"<openbox_menu><menu id=\"root-menu\" label=\"Gr\xFCn\"/></openbox_menu>\n");
	WB_CHECK(latin && latin->to_string().find("Gr\xFCn") != std::string::npos);
}

/* An encoding libxml2 reads but can't write (glibc's): not saved. */
WB_TEST(menu_never_written_empty) {
	char tmpl[] = "/tmp/menu-doc-test-XXXXXX";
	WB_CHECK(mkdtemp(tmpl) != nullptr);
	std::string path = std::string(tmpl) + "/menu.xml";
	const std::string text = "<?xml version=\"1.0\" encoding=\"LATIN-GREEK\"?>\n"
			"<openbox_menu><menu id=\"root-menu\" label=\"M\"/></openbox_menu>\n";
	std::ofstream(path) << text;
	if (auto d = MenuDocument::load_file(path)) {
		std::string err;
		WB_CHECK(!d->save_file(path, &err));
		WB_CHECK(err == "its text can't be written in its encoding (LATIN-GREEK)");
		std::stringstream now;
		now << std::ifstream(path).rdbuf();
		WB_CHECK_EQ(now.str(), text);
	} else {
		printf("  (LATIN-GREEK isn't read here)\n");
	}
	std::filesystem::remove_all(tmpl);
}
