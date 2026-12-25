#include "wb_test.hpp"

#include "waybox/jsonc_doc.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

using wb::jsonc::Document;
using wb::jsonc::Path;
using wb::jsonc::Value;

namespace {

/* As Waybar's own config: comments of both kinds, a trailing comma, an
 * object per module. */
const char *kWaybar =
	"// -*- mode: jsonc -*-\n"
	"{\n"
	"    \"layer\": \"top\", // waybar on top\n"
	"    \"height\": 30,\n"
	"    /* where */\n"
	"    \"modules-left\": [\"sway/workspaces\", \"sway/mode\"],\n"
	"    \"clock\": {\n"
	"        \"format\": \"{:%H:%M}\",\n"
	"        \"tooltip\": true,\n"
	"    },\n"
	"}\n";

Value str(const std::string &s) {
	Value v;
	v.type = Value::Type::String;
	v.string = s;
	return v;
}

Value integer(int64_t i) {
	Value v;
	v.type = Value::Type::Integer;
	v.integer = i;
	return v;
}

bool has(const std::string &text, const std::string &part) {
	return text.find(part) != std::string::npos;
}

}  // namespace

WB_TEST(jsonc_round_trips_untouched) {
	for (const char *t : {kWaybar, "", "  \n", "[1, 2, 3]", "{}", "// only a comment\n",
			"{\"a\": {\"b\": [true, false, null, -1.5e3, \"\\u00e9\\n\"]}}"}) {
		auto d = Document::parse(t);
		WB_CHECK(d.ok() && d.text() == t);
	}
}

WB_TEST(jsonc_reads) {
	auto d = Document::parse(kWaybar);
	WB_CHECK(d.ok());
	WB_CHECK(d.get({"layer"})->string == "top");
	WB_CHECK(d.get({"height"})->type == Value::Type::Integer && d.get({"height"})->integer == 30);
	WB_CHECK(d.get({"modules-left", size_t{1}})->string == "sway/mode");
	WB_CHECK(d.get({"clock", "format"})->string == "{:%H:%M}");
	WB_CHECK(d.get({"clock", "tooltip"})->boolean);
	auto clock = d.get({"clock"});
	WB_CHECK(clock->members.size() == 2 && clock->members[0].first == "format");
	WB_CHECK(!d.get({"nope"}) && !d.get({"height", "x"}) && !d.get({"modules-left", size_t{2}}));
	/* Escapes and surrogate pairs. */
	auto e = Document::parse("[\"\\u00e9\\ud83d\\ude00\\t\"]");
	WB_CHECK(e.get({size_t{0}})->string == "\xC3\xA9\xF0\x9F\x98\x80\t");
	/* Numbers: whole ones stay whole. */
	auto n = Document::parse("[1, 1.5, -2, 1e3, 99999999999999999999]");
	WB_CHECK(n.get({size_t{0}})->type == Value::Type::Integer);
	WB_CHECK(n.get({size_t{1}})->number == 1.5);
	WB_CHECK(n.get({size_t{2}})->integer == -2);
	WB_CHECK(n.get({size_t{3}})->type == Value::Type::Number);
	WB_CHECK(n.get({size_t{4}})->type == Value::Type::Number);
}

WB_TEST(jsonc_errors_say_where) {
	auto d = Document::parse("{\n  \"a\": 1\n  \"b\": 2\n}");
	WB_CHECK(!d.ok() && has(d.error(), "line 3") && has(d.error(), "',' or '}'"));
	WB_CHECK(!Document::parse("{\"a\": 1} x").ok());
	WB_CHECK(!Document::parse("/* open").ok());
	WB_CHECK(!Document::parse("{'a': 1}").ok());
	/* Deep nesting: refused, not a crash. */
	WB_CHECK(!Document::parse(std::string(100000, '[')).ok());
	/* Nothing changes a document that didn't parse. */
	auto bad = Document::parse("{");
	WB_CHECK(!bad.set({"a"}, integer(1)) && bad.text() == "{");
}

WB_TEST(jsonc_changes_in_place) {
	auto d = Document::parse(kWaybar);
	WB_CHECK(d.set({"height"}, integer(32)));
	WB_CHECK(d.set({"layer"}, str("bottom")));
	WB_CHECK(d.set({"clock", "format"}, str("{:%a %H:%M}")));
	const std::string &t = d.text();
	WB_CHECK(has(t, "    \"height\": 32,\n"));
	WB_CHECK(has(t, "\"layer\": \"bottom\", // waybar on top\n"));
	WB_CHECK(has(t, "        \"format\": \"{:%a %H:%M}\",\n"));
	/* The rest as it was. */
	WB_CHECK(t.find("// -*- mode: jsonc -*-\n{\n") == 0);
	WB_CHECK(has(t, "    /* where */\n    \"modules-left\": [\"sway/workspaces\", \"sway/mode\"],\n"));
	/* An array replaced: on one line. */
	Value mods;
	mods.type = Value::Type::Array;
	mods.items = {str("sway/workspaces")};
	WB_CHECK(d.set({"modules-left"}, mods));
	WB_CHECK(has(d.text(), "\"modules-left\": [\"sway/workspaces\"],\n"));
}

WB_TEST(jsonc_adds_in_the_file_style) {
	auto d = Document::parse(kWaybar);
	/* At the end of the object, its indentation, its trailing comma. */
	WB_CHECK(d.set({"clock", "interval"}, integer(1)));
	WB_CHECK(has(d.text(), "        \"tooltip\": true,\n        \"interval\": 1,\n    },\n"));
	WB_CHECK(d.set({"spacing"}, integer(4)));
	WB_CHECK(has(d.text(), "    },\n    \"spacing\": 4,\n}\n"));
	/* Objects on the way made. */
	WB_CHECK(d.set({"battery", "states", "warning"}, integer(30)));
	WB_CHECK(has(d.text(), "    \"battery\": {\n        \"states\": {\n"
			"            \"warning\": 30\n        }\n    },\n}\n"));
	WB_CHECK(d.get({"battery", "states", "warning"})->integer == 30);
	/* Appended to an array. */
	WB_CHECK(d.set({"modules-left", size_t{2}}, str("custom/media")));
	WB_CHECK(has(d.text(), "[\"sway/workspaces\", \"sway/mode\", \"custom/media\"]"));
	WB_CHECK(!d.set({"modules-left", size_t{9}}, str("x")));
	WB_CHECK(!d.set({"height", "x"}, integer(1)));
	WB_CHECK(d.ok());

	/* No trailing comma: one added after the last, past its comment. */
	auto c = Document::parse("{\n  \"a\": 1 // one\n}\n");
	WB_CHECK(c.set({"b"}, integer(2)));
	WB_CHECK(c.text() == "{\n  \"a\": 1, // one\n  \"b\": 2\n}\n");
	/* On one line: kept on one line. */
	auto one = Document::parse("{\"a\": 1}");
	WB_CHECK(one.set({"b"}, integer(2)) && one.text() == "{\"a\": 1, \"b\": 2}");
	/* Empty objects, and an empty file. */
	auto e = Document::parse("{}");
	WB_CHECK(e.set({"a"}, integer(1)) && e.text() == "{\n    \"a\": 1\n}");
	auto blank = Document::parse("");
	WB_CHECK(blank.set({"a"}, integer(1)) && blank.text() == "{\n    \"a\": 1\n}\n");
	/* A file of only a comment, no final newline: the object after it. */
	auto comment = Document::parse("// c");
	WB_CHECK(comment.set({"a"}, integer(1)) && comment.text() == "// c\n{\n    \"a\": 1\n}\n");
	/* Tabs, if the file has them. */
	auto tabs = Document::parse("{\n\t\"a\": {}\n}\n");
	WB_CHECK(tabs.set({"a", "b"}, integer(1)));
	WB_CHECK(tabs.text() == "{\n\t\"a\": {\n\t\t\"b\": 1\n\t}\n}\n");
}

WB_TEST(jsonc_removes) {
	auto d = Document::parse(kWaybar);
	WB_CHECK(d.remove({"height"}));
	WB_CHECK(!has(d.text(), "height") && d.ok());
	WB_CHECK(has(d.text(), "\"layer\": \"top\", // waybar on top\n    /* where */\n"));
	/* The last one, with no comma after it: the one before it goes. */
	auto c = Document::parse("{\n  \"a\": 1,\n  \"b\": 2\n}\n");
	WB_CHECK(c.remove({"b"}) && c.text() == "{\n  \"a\": 1\n}\n" && c.ok());
	auto one = Document::parse("{\"a\": 1, \"b\": 2}");
	WB_CHECK(one.remove({"a"}) && one.text() == "{\"b\": 2}");
	auto arr = Document::parse("[1, 2, 3]");
	WB_CHECK(arr.remove({size_t{1}}) && arr.text() == "[1, 3]");
	WB_CHECK(arr.remove({size_t{1}}) && arr.text() == "[1]");
	WB_CHECK(arr.remove({size_t{0}}) && arr.text() == "[]");
	WB_CHECK(!arr.remove({size_t{0}}));
	/* A repeated key: all of them. */
	auto r = Document::parse("{\"a\": 1, \"b\": 2, \"a\": 3}");
	WB_CHECK(r.remove({"a"}) && r.text() == "{\"b\": 2}");
	WB_CHECK(!d.remove({"nope"}));
}

WB_TEST(jsonc_serializes) {
	Value obj;
	obj.type = Value::Type::Object;
	obj.members.emplace_back("format", str("{}"));
	Value arr;
	arr.type = Value::Type::Array;
	arr.items = {integer(1), obj};
	WB_CHECK(wb::jsonc::serialize(arr, "", "  ") ==
			"[\n  1,\n  {\n    \"format\": \"{}\"\n  }\n]");
	Value n;
	n.type = Value::Type::Number;
	n.number = 0.1;
	WB_CHECK(wb::jsonc::serialize(n) == "0.1");
	n.number = 2;
	WB_CHECK(wb::jsonc::serialize(n) == "2.0");
	WB_CHECK(wb::jsonc::serialize(str("a\"b\\\n")) == "\"a\\\"b\\\\\\n\"");
}

WB_TEST(jsonc_survives_broken_files) {
	/* Every prefix and every one-byte deletion of a real config: parsed or
	 * refused, never a crash; when parsed, edits keep it parseable. */
	std::string w = kWaybar;
	auto exercise = [](const std::string &t) {
		auto d = Document::parse(t);
		if (!d.ok())
			return;
		Value v;
		v.type = Value::Type::Integer;
		v.integer = 7;
		d.set({"height"}, v);
		d.set({"clock", "interval"}, v);
		d.remove({"layer"});
		d.remove({"modules-left", size_t{0}});
		WB_CHECK(Document::parse(d.text()).ok());
	};
	for (size_t n = 0; n <= w.size(); ++n)
		exercise(w.substr(0, n));
	for (size_t i = 0; i < w.size(); ++i)
		exercise(w.substr(0, i) + w.substr(i + 1));
}

WB_TEST(jsonc_lists_keep_their_lines) {
	const char *t =
		"{\n"
		"    \"modules-right\": [\n"
		"        \"tray\",\n"
		"        // \"cpu\",\n"
		"        \"pulseaudio\", // volume\n"
		"        \"network\",\n"
		"        \"clock\"\n"
		"    ],\n"
		"}\n";
	auto list = [](std::initializer_list<const char *> names) {
		Value v;
		v.type = Value::Type::Array;
		for (const char *n : names)
			v.items.push_back(str(n));
		return v;
	};
	/* Reordered, one removed, one added: lines and comments kept. */
	auto d = Document::parse(t);
	WB_CHECK(d.set({"modules-right"}, list({"clock", "pulseaudio", "tray", "battery"})));
	WB_CHECK(d.text() ==
		"{\n"
		"    \"modules-right\": [\n"
		"        \"clock\",\n"
		"        // \"cpu\",\n"
		"        \"pulseaudio\", // volume\n"
		"        \"tray\",\n"
		"        \"battery\"\n"
		"    ],\n"
		"}\n");
	/* The item a comment line is above, gone: the comment stays. */
	auto g = Document::parse(t);
	WB_CHECK(g.set({"modules-right"}, list({"tray", "network", "clock"})));
	WB_CHECK(g.text().find("        \"tray\",\n        // \"cpu\",\n        \"network\",") !=
			std::string::npos);
	WB_CHECK(g.text().find("pulseaudio") == std::string::npos && g.ok());
	/* A trailing comma after the last: kept so. */
	auto c = Document::parse("[\n  \"a\",\n  \"b\",\n]\n");
	WB_CHECK(c.set({}, list({"b", "a", "c"})));
	WB_CHECK(c.text() == "[\n  \"b\",\n  \"a\",\n  \"c\",\n]\n");
	/* On one line: replaced as it was. */
	auto o = Document::parse("{\"m\": [\"a\", \"b\"]}");
	WB_CHECK(o.set({"m"}, list({"b"})) && o.text() == "{\"m\": [\"b\"]}");
	/* Emptied: the comments stay, inside. */
	auto e = Document::parse(t);
	WB_CHECK(e.set({"modules-right"}, list({})));
	WB_CHECK(e.text().find("\"modules-right\": [\n        // \"cpu\",\n    ],") !=
			std::string::npos && e.ok());
}


/* The last member removed: the comment after the one before it stays. */
WB_TEST(jsonc_remove_last_keeps_comment) {
	auto d = Document::parse("{\n  \"a\": 1, // keep me\n  \"b\": 2\n}\n");
	WB_CHECK(d.remove({"b"}));
	WB_CHECK(d.ok());
	WB_CHECK(d.text() == "{\n  \"a\": 1 // keep me\n}\n");
}

/* A comment between a value and its comma: seen past, not taken for the
 * end of the value's line. */
WB_TEST(jsonc_comments_before_a_comma) {
	/* A key added after a last one whose comma is a line further down. */
	auto d = Document::parse("{\n  \"a\": 1 // one\n  ,\n}\n");
	WB_CHECK(d.set({"b"}, integer(2)));
	WB_CHECK(d.text() == "{\n  \"a\": 1 // one\n  ,\n  \"b\": 2,\n}\n");
	auto s = Document::parse("{\n  \"a\": 1 /* one */,\n  \"b\": 2 /* two */\n}\n");
	WB_CHECK(s.set({"c"}, integer(3)));
	WB_CHECK(s.text() ==
			"{\n  \"a\": 1 /* one */,\n  \"b\": 2, /* two */\n  \"c\": 3\n}\n");
	/* Removed: its comma goes with it. */
	WB_CHECK(s.remove({"a"}));
	WB_CHECK(s.text() == "{\n  \"b\": 2, /* two */\n  \"c\": 3\n}\n");
	/* The last on a line with others: the comment before its comma stays. */
	auto o = Document::parse("[1 /* one */, 2]");
	WB_CHECK(o.remove({size_t{1}}) && o.text() == "[1 /* one */]");
	/* A list one item a line. */
	Value list;
	list.type = Value::Type::Array;
	list.items = {str("y"), str("x")};
	auto l = Document::parse("[\n  \"x\" /* ex */,\n  \"y\" // why\n]");
	WB_CHECK(l.set({}, list));
	WB_CHECK(l.text() == "[\n  \"y\", // why\n  \"x\" /* ex */\n]");
	auto far = Document::parse("[\n  \"x\" // ex\n  ,\n  \"y\"\n]");
	WB_CHECK(far.set({}, list) && wb::jsonc::same(*far.get({}), list));
	auto below = Document::parse("[ /* goes\n on */\n  \"x\"\n]");
	WB_CHECK(below.set({}, list) && wb::jsonc::same(*below.get({}), list));
}

/* What couldn't be done leaves the text as it was. */
WB_TEST(jsonc_a_failed_edit_changes_nothing) {
	auto d = Document::parse("// mine");
	WB_CHECK(!d.set({size_t{0}}, integer(1)));
	WB_CHECK(d.ok() && d.text() == "// mine");
	/* A number JSON has no text for isn't written as another value. */
	Value inf;
	inf.type = Value::Type::Number;
	inf.number = HUGE_VAL;
	auto n = Document::parse("{\"a\": 1}");
	WB_CHECK(!n.set({"a"}, inf) && n.text() == "{\"a\": 1}" && n.get({"a"})->integer == 1);
	WB_CHECK(!n.set({"b"}, inf) && n.text() == "{\"a\": 1}");
}

/* A list on a line or a few keeps its comments too, and one of objects. */
WB_TEST(jsonc_list_comments_stay) {
	auto list = [](std::vector<Value> items) {
		Value v;
		v.type = Value::Type::Array;
		v.items = std::move(items);
		return v;
	};
	auto d = Document::parse("{\"m\": [\"a\", /* b's */ \"b\", \"c\" /* last */]}");
	WB_CHECK(d.set({"m"}, list({str("a"), str("x"), str("c")})));
	WB_CHECK(d.text() == "{\"m\": [\"a\", /* b's */ \"x\", \"c\" /* last */]}");
	WB_CHECK(d.set({"m"}, list({str("a"), str("c"), str("d")})));
	WB_CHECK(has(d.text(), "/* b's */") && has(d.text(), "/* last */"));
	auto e = Document::parse("[1, 2, // two\n 3, 4]");
	WB_CHECK(e.set({}, list({integer(1), integer(3), integer(4)})));
	WB_CHECK(e.text() == "[1, // two\n 3, 4]");
	auto two = Document::parse("[ /* a */ /* b,\n */ 1, // one\n  2 ]");
	Value null;
	WB_CHECK(two.set({}, list({null, integer(1)})));
	WB_CHECK(has(two.text(), "/* a */ /* b,\n */") && has(two.text(), "// one\n"));
	auto o = Document::parse("[\n  { \"n\": 1 }, // one\n  { \"n\": 2 }\n]");
	Value three;
	three.type = Value::Type::Object;
	three.members.emplace_back("n", integer(3));
	Value was = *o.get({size_t{0}});
	WB_CHECK(o.set({}, list({was, three})));
	WB_CHECK(has(o.text(), "  { \"n\": 1 }, // one\n  {"));
}

WB_TEST(jsonc_line_ends) {
	auto d = Document::parse("{\r\n    \"a\": 1,\r\n    \"l\": [\r\n        1\r\n    ]\r\n}\r\n");
	Value o;
	o.type = Value::Type::Object;
	o.members.emplace_back("k", integer(1));
	Value l;
	l.type = Value::Type::Array;
	l.items = {integer(1), integer(2), o};
	WB_CHECK(d.set({"b"}, o) && d.set({"a"}, o) && d.set({"l"}, l) && d.set({"c", "d"}, integer(2)));
	for (size_t at = d.text().find('\n'); at != std::string::npos; at = d.text().find('\n', at + 1))
		WB_CHECK(at > 0 && d.text()[at - 1] == '\r');
}

namespace {

/* Random JSONC (comments and commas wherever they may be) with the value
 * it has, and the same edit made to both. A fixed seed: the same texts
 * every run. */
struct Maker {
	std::mt19937 rng{20261224};
	int comments = 0;

	size_t pick(size_t n) { return rng() % n; }
	bool chance(size_t percent) { return pick(100) < percent; }

	std::string space(const std::string &indent) {
		std::string out;
		for (size_t i = pick(3); i > 0; --i) {
			if (chance(35))
				out += " /* c" + std::to_string(++comments) + (chance(20) ? ",\n } */" : " */");
			else if (chance(35))
				out += " // c" + std::to_string(++comments) + " }, \"\n" + indent;
			else
				out += chance(50) ? "\n" + indent : " ";
		}
		return out;
	}

	Value scalar() {
		switch (pick(5)) {
		case 0: return integer(static_cast<int64_t>(pick(9)));
		case 1: return str("a // b");
		case 2: return str("/* \"q\" */,");
		case 3: return str("x");
		default: return Value{};
		}
	}

	std::string make(Value &v, int depth, const std::string &indent) {
		size_t kind = depth >= 3 ? 9 : pick(10);
		if (kind > 5) {
			v = scalar();
			return wb::jsonc::serialize(v);
		}
		bool object = depth == 0 || kind < 3;
		v.type = object ? Value::Type::Object : Value::Type::Array;
		bool lines = chance(65);
		std::string inner = indent + "  ";
		std::string out = object ? "{" : "[";
		size_t n = pick(4);
		for (size_t i = 0; i < n; ++i) {
			out += space(inner) + (lines ? "\n" + inner : "");
			Value item;
			std::string key(1, static_cast<char>('a' + i));
			if (object)
				out += "\"" + key + "\"" + (chance(20) ? space(inner) : "") + ": ";
			out += make(item, depth + 1, inner) + space(inner);
			if (i + 1 < n || chance(25))
				out += ",";
			if (object)
				v.members.emplace_back(key, std::move(item));
			else
				v.items.push_back(std::move(item));
		}
		return out + space(indent) + (lines ? "\n" + indent : "") + (object ? "}" : "]");
	}
};

/* Every place in `v`, itself first. */
void places(Value &v, const Path &at, std::vector<std::pair<Path, Value *>> &out) {
	out.emplace_back(at, &v);
	for (size_t i = 0; i < v.items.size(); ++i) {
		Path p = at;
		p.emplace_back(i);
		places(v.items[i], p, out);
	}
	for (auto &[k, m] : v.members) {
		Path p = at;
		p.emplace_back(k);
		places(m, p, out);
	}
}

/* How many of the first `n` comments are in `text`. */
int kept_comments(const std::string &text, int n) {
	int kept = 0;
	for (int i = 1; i <= n; ++i)
		kept += has(text, " c" + std::to_string(i) + " ") ||
				has(text, " c" + std::to_string(i) + ",") ? 1 : 0;
	return kept;
}

}  // namespace

WB_TEST(jsonc_random_edits) {
	Maker m;
	for (int round = 0; round < 3000; ++round) {
		m.comments = 0;
		Value model;
		std::string text = m.make(model, 0, "") + m.space("");
		auto d = Document::parse(text);
		WB_CHECK(d.ok() && wb::jsonc::same(*d.get({}), model));
		if (!d.ok())
			continue;
		std::vector<std::pair<Path, Value *>> all;
		places(model, {}, all);
		auto [path, at] = all[m.pick(all.size())];
		Value v = m.scalar();
		if (m.chance(30)) {
			v = Value{};
			v.type = Value::Type::Array;
			for (size_t i = m.pick(4); i > 0; --i)
				v.items.push_back(m.scalar());
		}
		bool container = at->type == Value::Type::Object || at->type == Value::Type::Array;
		bool done, keeps_comments = true;
		if (container && m.chance(60)) {
			/* One more in it. */
			if (at->type == Value::Type::Object) {
				path.emplace_back(std::string("new"));
				at->members.emplace_back("new", v);
			} else {
				path.emplace_back(at->items.size());
				at->items.push_back(v);
			}
			done = d.set(path, v);
		} else if (path.empty() || m.chance(50)) {
			/* (An item that's gone takes the comment on its line along.) */
			keeps_comments = !container;
			*at = v;
			done = d.set(path, v);
		} else {
			keeps_comments = false;
			Path up(path.begin(), path.end() - 1);
			Value *parent = std::ranges::find(all, up, &std::pair<Path, Value *>::first)->second;
			if (const auto *key = std::get_if<std::string>(&path.back()))
				std::erase_if(parent->members, [key](const auto &e) { return e.first == *key; });
			else
				parent->items.erase(parent->items.begin() +
						static_cast<long>(std::get<size_t>(path.back())));
			done = d.remove(path);
		}
		/* Done, says just that (read afresh), and no comment lost. */
		auto again = Document::parse(d.text());
		bool good = done && again.ok() && wb::jsonc::same(*again.get({}), model) &&
				(!keeps_comments || kept_comments(d.text(), m.comments) == m.comments);
		WB_CHECK(good);
		if (!good) {
			fprintf(stderr, "round %d:\n%s\n--- became (%d)\n%s\n", round, text.c_str(), done,
					d.text().c_str());
			break;
		}
	}
}
