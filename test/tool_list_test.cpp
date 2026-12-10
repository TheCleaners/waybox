#include "wb_test.hpp"

#include "../agent/tool_list.hpp"

using namespace wb::agent;

namespace {

using Names = std::vector<std::string>;

OfferedTool tool(const std::string &provider, const std::string &name, const std::string &description = "x",
		bool compositor = false) {
	OfferedTool t;
	t.provider = provider;
	t.tool = name;
	t.name = name;
	t.manifest.description = description;
	t.compositor = compositor;
	t.definition = wb::json::Object{{"name", name}};
	return t;
}

std::vector<const OfferedTool *> pointers(const std::vector<OfferedTool> &tools) {
	std::vector<const OfferedTool *> out;
	for (const OfferedTool &t : tools)
		out.push_back(&t);
	return out;
}

Names names(const std::vector<OfferedTool> &tools, const std::vector<size_t> &at) {
	Names out;
	for (size_t i : at)
		out.push_back(tools[i].name);
	return out;
}

/* A desktop: a program's tools first in the catalog, then the
 * compositor's, the hub's own, another program's. */
std::vector<OfferedTool> desktop() {
	return {
		tool("org.example.Notes", "notes__add", "Adds a note\nwith more said"),
		tool("org.example.Notes", "notes__find", "Finds notes by words"),
		tool("org.waybox.Waybox", "waybox__list_windows", "Lists the windows", true),
		tool("org.waybox.Waybox", "waybox__close_window", "Closes a window", true),
		tool("desktop", "desktop__capture_window", "Captures a window as an image"),
		tool("ui", "ui__ask", "Asks the user a question"),
		tool("org.example.Mail", "mail__send", "Sends a mail"),
	};
}

}  // namespace

/* The first layer only: the compositor's, the desktop's, Agent UI's, in
 * that order; the gateway for the rest. */
WB_TEST(tool_list_first_layer) {
	auto tools = desktop();
	Listing l = list_for(pointers(tools), ListChoice{}, 40);
	WB_CHECK(names(tools, l.listed) == (Names{"waybox__list_windows", "waybox__close_window",
			"desktop__capture_window", "ui__ask"}));
	WB_CHECK(l.gateway);
	WB_CHECK(l.left == 3);
}

/* Providers named: after the first layer, in the order named; one not
 * there skipped. All: every tool, the rest by provider Id; nothing left,
 * no gateway. */
WB_TEST(tool_list_named_and_all) {
	auto tools = desktop();
	ListChoice c{false, {"org.example.Mail", "org.gone.Gone"}};
	Listing l = list_for(pointers(tools), c, 40);
	WB_CHECK(names(tools, l.listed) == (Names{"waybox__list_windows", "waybox__close_window",
			"desktop__capture_window", "ui__ask", "mail__send"}));
	WB_CHECK(l.gateway && l.left == 2);
	c.ids = {"org.example.Notes", "org.example.Mail"};
	l = list_for(pointers(tools), c, 40);
	WB_CHECK(!l.gateway && l.left == 0 && l.listed.size() == tools.size());
	l = list_for(pointers(tools), ListChoice{true, {}}, 40);
	WB_CHECK(names(tools, l.listed) == (Names{"waybox__list_windows", "waybox__close_window",
			"desktop__capture_window", "ui__ask", "mail__send", "notes__add", "notes__find"}));
	WB_CHECK(!l.gateway);
}

/* The cap counts the gateway's tools: past it, the rest are left to the
 * gateway, in the order listed (the first layer itself, if it must). */
WB_TEST(tool_list_cap) {
	auto tools = desktop();
	Listing l = list_for(pointers(tools), ListChoice{true, {}}, 7);
	WB_CHECK(!l.gateway && l.listed.size() == 7);
	l = list_for(pointers(tools), ListChoice{true, {}}, 6);
	WB_CHECK(l.gateway && l.left == 4);
	WB_CHECK(names(tools, l.listed) == (Names{"waybox__list_windows", "waybox__close_window",
			"desktop__capture_window"}));
	l = list_for(pointers(tools), ListChoice{}, 3);
	WB_CHECK(l.gateway && l.listed.empty() && l.left == 7);
	/* (nothing at all: an empty list, no gateway) */
	l = list_for({}, ListChoice{}, 40);
	WB_CHECK(!l.gateway && l.listed.empty());
}

/* [Profile NAME] List=: first, all, Ids (deduplicated); the user's file
 * over a distribution's, profile by profile; an empty value: the first
 * layer; what isn't an Id said. */
WB_TEST(tool_list_settings) {
	ListSettings s;
	std::vector<std::string> notes;
	s.apply("[Profile safe]\nList=all\n[Profile trusted]\nList = org.a.A ; first;org.b.B;org.a.A\n"
			"[Profile full]\nList=all\n[Other]\nList=all\n", notes);
	WB_CHECK(notes.empty());
	WB_CHECK(s.for_profile("safe") == (ListChoice{true, {}}));
	WB_CHECK(s.for_profile("trusted") == (ListChoice{false, {"org.a.A", "org.b.B"}}));
	WB_CHECK(s.for_profile("local") == ListChoice{});
	s.apply("[Profile safe]\nList=\n[Profile full]\nList=org.c/C\n", notes);
	WB_CHECK(s.for_profile("safe") == ListChoice{});
	WB_CHECK(s.for_profile("full") == ListChoice{});
	WB_CHECK(notes.size() == 1);
	WB_CHECK(s.for_profile("trusted").ids.size() == 2);
}

/* Search: every word counts, any case, in the name, title or description;
 * the most words first, then those in the name; at most `limit`, how many
 * matched told; an empty query: all. */
WB_TEST(tool_list_search) {
	auto tools = desktop();
	tools[6].manifest.titles[""] = "Send a NOTE by mail";
	auto all = pointers(tools);
	size_t matched = 0;
	WB_CHECK(names(tools, search_tools(all, "NOTES", 10, &matched)) == (Names{"notes__add", "notes__find"}));
	WB_CHECK(matched == 2);
	/* (two words beat one; in the name beats the title) */
	WB_CHECK(names(tools, search_tools(all, "find note", 10)) == (Names{"notes__find", "notes__add", "mail__send"}));
	WB_CHECK(names(tools, search_tools(all, "window", 1, &matched)) == (Names{"waybox__list_windows"}));
	WB_CHECK(matched == 3);
	WB_CHECK(search_tools(all, "  ", 50).size() == tools.size());
	WB_CHECK(search_tools(all, "zebra", 10).empty());
}

WB_TEST(tool_list_short_description) {
	WB_CHECK(short_description("One line\nand another") == "One line");
	std::string long_one = std::string(199, 'a') + "é and on";
	std::string s = short_description(long_one);
	WB_CHECK(s == std::string(199, 'a') + "…");
	WB_CHECK(gateway_tool("tools__call") && !gateway_tool("tools__other"));
	WB_CHECK(gateway_definitions().size() == 3);
}
