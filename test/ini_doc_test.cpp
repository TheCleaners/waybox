#include "wb_test.hpp"

#include "waybox/ini_doc.hpp"

#include <cstdio>
#include <map>
#include <random>
#include <string>
#include <utility>
#include <vector>

using wb::ini::Document;

namespace {

/* mako's own example, abridged: global keys, comments, colors with '#',
 * criteria sections, one of them twice. */
const char *kMako =
	"# Global\n"
	"font=monospace 10\n"
	"background-color = #285577\n"
	"default-timeout=5000\n"
	"\n"
	"; comment, another style\n"
	"[urgency=high]\n"
	"border-color=#bf616a\n"
	"\n"
	"[app-name=firefox]\n"
	"default-timeout=2000\n"
	"\n"
	"[urgency=high]\n"
	"ignore-timeout=1\n";

}  // namespace

WB_TEST(ini_round_trips_untouched) {
	for (const char *t : {kMako, "", "\n\n", "no newline=at end", "  # only a comment\n",
			"odd line without equals\n[s]\n=no key\n"})
		WB_CHECK(Document::parse(t).text() == t);
}

WB_TEST(ini_reads) {
	auto d = Document::parse(kMako);
	WB_CHECK(d.get("", "font") == "monospace 10");
	WB_CHECK(d.get("", "background-color") == "#285577");  /* '#' is the value's */
	WB_CHECK(d.get("app-name=firefox", "default-timeout") == "2000");
	WB_CHECK(d.get("urgency=high", "ignore-timeout") == "1");
	WB_CHECK(d.get("urgency=high", "border-color") == "#bf616a");  /* both [urgency=high] */
	WB_CHECK(!d.get("", "nope") && !d.get("missing", "font"));
	auto secs = d.sections();
	WB_CHECK((secs == std::vector<std::string>{"", "urgency=high", "app-name=firefox"}));
	auto g = d.entries("");
	WB_CHECK(g.size() == 3 && g[0].first == "font" && g[2].second == "5000");
}

WB_TEST(ini_changes_only_what_it_must) {
	auto d = Document::parse(kMako);
	d.set("", "default-timeout", "8000");
	d.set("", "background-color", "#000000");
	std::string t = d.text();
	/* The line kept, its spacing too ("key = value"). */
	WB_CHECK(t.find("background-color = #000000\n") != std::string::npos);
	WB_CHECK(t.find("default-timeout=8000\n# ") == std::string::npos);
	WB_CHECK(t.find("default-timeout=8000\n\n; comment") != std::string::npos);
	/* Everything else as it was. */
	WB_CHECK(t.find("# Global\nfont=monospace 10\n") == 0);
	WB_CHECK(t.find("[app-name=firefox]\ndefault-timeout=2000\n") != std::string::npos);
	/* A repeated section: the key changed where it last appears. */
	d.set("urgency=high", "ignore-timeout", "0");
	WB_CHECK(d.text().find("[urgency=high]\nignore-timeout=0\n") != std::string::npos);
}

WB_TEST(ini_adds_where_it_belongs) {
	auto d = Document::parse(kMako);
	d.set("", "width", "400");
	std::string t = d.text();
	/* After the last global key, before the comment and first section. */
	WB_CHECK(t.find("default-timeout=5000\nwidth=400\n\n; comment") != std::string::npos);
	d.set("app-name=firefox", "invisible", "1");
	WB_CHECK(d.text().find("default-timeout=2000\ninvisible=1\n") != std::string::npos);
	d.set("mode=do-not-disturb", "invisible", "1");
	WB_CHECK(d.text().size() > t.size());
	WB_CHECK(d.text().rfind("\n\n[mode=do-not-disturb]\ninvisible=1\n") ==
			d.text().size() - std::string("\n\n[mode=do-not-disturb]\ninvisible=1\n").size());
	/* A file with sections only: a global key goes above the first one's
	 * comments. */
	auto s = Document::parse("# foot\n[main]\nfont=x\n");
	s.set("", "top", "1");
	WB_CHECK(s.text() == "top=1\n# foot\n[main]\nfont=x\n");
	/* An empty file. */
	auto e = Document::parse("");
	e.set("", "a", "1");
	e.set("s", "b", "2");
	WB_CHECK(e.text() == "a=1\n\n[s]\nb=2\n");
	/* No final newline: kept, unless something's added at the end. */
	auto n = Document::parse("a=1");
	n.set("", "a", "2");
	WB_CHECK(n.text() == "a=2");
}

WB_TEST(ini_removes) {
	auto d = Document::parse(kMako);
	WB_CHECK(d.remove("", "font"));
	WB_CHECK(!d.get("", "font") && d.text().find("font=") == std::string::npos);
	WB_CHECK(!d.remove("", "font"));
	/* From every [urgency=high]. */
	auto m = Document::parse("[a]\nk=1\n[b]\nk=2\n[a]\nk=3\n");
	WB_CHECK(m.remove("a", "k") && m.text() == "[a]\n[b]\nk=2\n[a]\n");
}

WB_TEST(ini_sections_removed_and_moved) {
	const char *t =
		"font=x\n"
		"\n"
		"# urgent ones\n"
		"[urgency=high]\n"
		"border-color=#f00\n"
		"\n"
		"[app-name=firefox]\n"
		"default-timeout=2000\n"
		"\n"
		"[urgency=high]\n"
		"ignore-timeout=1\n";
	/* Removed: each time it appears, with its comment. */
	auto d = Document::parse(t);
	WB_CHECK(d.remove_section("urgency=high"));
	WB_CHECK(d.text() == "font=x\n\n[app-name=firefox]\ndefault-timeout=2000\n");
	WB_CHECK(!d.remove_section("urgency=high") && !d.remove_section(""));
	/* Moved to the end, as it is (its comment too), once together. */
	auto m = Document::parse(t);
	WB_CHECK(m.move_section_to_end("urgency=high"));
	WB_CHECK(m.text() == "font=x\n\n[app-name=firefox]\ndefault-timeout=2000\n"
			"\n# urgent ones\n[urgency=high]\nborder-color=#f00\n"
			"\n[urgency=high]\nignore-timeout=1\n");
	WB_CHECK(m.get("urgency=high", "ignore-timeout") == "1");
	/* An order, by moving each in it. */
	m.move_section_to_end("app-name=firefox");
	WB_CHECK(m.sections() == (std::vector<std::string>{"", "urgency=high", "app-name=firefox"}));
	WB_CHECK(m.text().find("font=x\n\n# urgent ones\n[urgency=high]") == 0);
	/* A file of sections only: no blank line on top. */
	auto s = Document::parse("[a]\nk=1\n\n[b]\nk=2\n");
	WB_CHECK(s.move_section_to_end("a") && s.text() == "[b]\nk=2\n\n[a]\nk=1\n");
	WB_CHECK(!s.move_section_to_end("nope"));
}


/* A value is one line: a newline in it can't add keys or [sections]. */
WB_TEST(ini_value_one_line) {
	auto d = Document::parse("font=Sans 10\n");
	d.set("", "font", "Sans 10\n[app-name=x]\ninvisible=1");
	WB_CHECK(d.text().find("\n[app-name=x]") == std::string::npos);
	WB_CHECK(d.text().find("\ninvisible=1") == std::string::npos);
	auto again = Document::parse(d.text());
	WB_CHECK(again.text() == d.text());
}

/* A comment after a value isn't lost when it changes, nor made part of the
 * new one for a program that has no such comments. */
WB_TEST(ini_comment_after_a_value) {
	auto d = Document::parse("[main]\n  color = #303030 # dark\nfont=Mono\n");
	WB_CHECK(d.get("main", "color") == "#303030 # dark");
	d.set("main", "color", "#ffffff");
	WB_CHECK(d.text() == "[main]\n  # dark\n  color = #ffffff\nfont=Mono\n");
	d.set("main", "color", "#000000");
	WB_CHECK(d.text() == "[main]\n  # dark\n  color = #000000\nfont=Mono\n");
	/* The new value has one too: it's the value's. The same: untouched. */
	auto e = Document::parse("run=a # b\n");
	e.set("", "run", "a # b");
	WB_CHECK(e.text() == "run=a # b\n");
	e.set("", "run", "c # b");
	WB_CHECK(e.text() == "run=c # b\n");
}

WB_TEST(ini_headers) {
	auto d = Document::parse("[main] # mine\na=1\n[other]\t; x\nb=2\n");
	WB_CHECK((d.sections() == std::vector<std::string>{"main", "other"}));
	d.set("main", "a", "2");
	d.set("main", "c", "3");
	WB_CHECK(d.text() == "[main] # mine\na=2\nc=3\n[other]\t; x\nb=2\n");
	/* A byte order mark is no part of the first line. */
	auto b = Document::parse("\xEF\xBB\xBF[main]\na=1\n");
	WB_CHECK(b.get("main", "a") == "1");
	b.set("main", "a", "2");
	WB_CHECK(b.text() == "\xEF\xBB\xBF[main]\na=2\n");
}

WB_TEST(ini_line_ends) {
	auto d = Document::parse("[main]\r\na=1\r\nb=2");
	d.set("main", "a", "3");
	d.set("main", "c", "4");
	d.set("new", "k", "5");
	WB_CHECK(d.text() == "[main]\r\na=3\r\nb=2\r\nc=4\r\n\r\n[new]\r\nk=5\r\n");
}

namespace {

/* What each section and key reads as. */
std::map<std::pair<std::string, std::string>, std::string> all_of(const Document &d) {
	std::map<std::pair<std::string, std::string>, std::string> out;
	for (const std::string &s : d.sections())
		for (const auto &[k, v] : d.entries(s))
			out[{s, k}] = v;
	return out;
}

}  // namespace

/* Any edit says just what was asked, read afresh, and no comment is lost. */
WB_TEST(ini_random_edits) {
	std::mt19937 rng(20261224);
	auto pick = [&rng](size_t n) { return rng() % n; };
	for (int round = 0; round < 3000; ++round) {
		const std::string eol = pick(4) == 0 ? "\r\n" : "\n";
		std::string text = pick(8) == 0 ? "\xEF\xBB\xBF" : "";
		int comments = 0;
		auto comment = [&] { return "# c" + std::to_string(++comments) + " [x] = "; };
		for (size_t n = pick(12); n > 0; --n) {
			switch (pick(6)) {
			case 0: text += "[s" + std::to_string(pick(3)) + "]" + (pick(3) == 0 ? " " + comment() : ""); break;
			case 1: text += pick(2) == 0 ? comment() : ""; break;
			default:
				text += "k" + std::to_string(pick(4)) + (pick(2) == 0 ? " = " : "=") +
						(pick(2) == 0 ? "#fff" : "v") + (pick(4) == 0 ? " " + comment() : "");
			}
			text += n > 1 || pick(4) != 0 ? eol : "";
		}
		auto d = Document::parse(text);
		WB_CHECK(d.text() == text);
		auto want = all_of(d);
		std::string section = pick(3) == 0 ? "" : "s" + std::to_string(pick(4));
		std::string key = "k" + std::to_string(pick(5));
		std::string value = pick(2) == 0 ? "#123456" : "new value";
		d.set(section, key, value);
		want[{section, key}] = value;
		std::string now = d.text();
		bool good = all_of(d) == want && all_of(Document::parse(now)) == want;
		for (int i = 1; i <= comments; ++i)
			good = good && now.find("# c" + std::to_string(i) + " ") != std::string::npos;
		for (size_t at = now.find('\n'); eol == "\r\n" && text.find('\n') != std::string::npos &&
				at != std::string::npos; at = now.find('\n', at + 1))
			good = good && at > 0 && now[at - 1] == '\r';
		WB_CHECK(good);
		if (!good) {
			fprintf(stderr, "round %d: [%s] %s\n%s\n--- became\n%s\n", round, section.c_str(),
					key.c_str(), text.c_str(), now.c_str());
			break;
		}
	}
}
