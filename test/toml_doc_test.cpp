#include "wb_test.hpp"

#include "waybox/toml_doc.hpp"

#include <algorithm>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

using wb::toml::Document;
using wb::toml::Path;
using wb::toml::Value;

namespace {

/* As Alacritty's: comments, tables, a dotted key, an inline table, an
 * array of tables, a float. */
const char *kAlacritty =
	"# Alacritty\n"
	"live_config_reload = true\n"
	"\n"
	"[window]\n"
	"opacity = 0.9   # a bit see-through\n"
	"padding = { x = 4, y = 4 }\n"
	"\n"
	"[font]\n"
	"size = 11.0\n"
	"normal.family = \"Iosevka\"\n"
	"\n"
	"[[keyboard.bindings]]\n"
	"key = \"N\"\n"
	"mods = \"Control|Shift\"\n"
	"action = \"CreateNewWindow\"\n"
	"\n"
	"[[keyboard.bindings]]\n"
	"key = \"Q\"\n"
	"action = \"Quit\"\n";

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

bool ends_with(const std::string &text, const std::string &end) {
	return text.size() >= end.size() && text.compare(text.size() - end.size(), end.size(), end) == 0;
}

bool has(const std::string &text, const std::string &part) {
	return text.find(part) != std::string::npos;
}

}  // namespace

WB_TEST(toml_round_trips_untouched) {
	for (const char *t : {kAlacritty, "", "\n", "# only\n", "a = 1", "[t]\n",
			"s = '''\nraw \\n\n'''\nm = \"\"\"\nx \\\n  y\"\"\"\n",
			"d = 1979-05-27 07:32:00Z\nn = [1, [2, 3], { a = 'x' }]\n"}) {
		auto d = Document::parse(t);
		WB_CHECK(d.ok() && d.text() == t);
	}
}

WB_TEST(toml_reads_however_spelled) {
	auto d = Document::parse(kAlacritty);
	WB_CHECK(d.ok());
	WB_CHECK(d.get({"live_config_reload"})->boolean);
	WB_CHECK(d.get({"window", "opacity"})->number == 0.9);
	WB_CHECK(d.get({"window", "padding", "x"})->integer == 4);
	WB_CHECK(d.get({"font", "size"})->type == Value::Type::Number);
	WB_CHECK(d.get({"font", "normal", "family"})->string == "Iosevka");
	WB_CHECK(d.get({"keyboard", "bindings", size_t{1}, "key"})->string == "Q");
	WB_CHECK(d.get({"keyboard", "bindings"})->items.size() == 2);
	WB_CHECK(!d.get({"keyboard", "bindings", size_t{2}}) && !d.get({"nope"}));
	/* Strings of every kind, numbers of every base, a date as its text. */
	auto s = Document::parse(
			"a = \"\\u00e9\\t\"\nb = 'C:\\path'\nc = \"\"\"\nx \\\n   y\"\"\"\nd = '''\nl1\nl2'''\n"
			"h = 0xff\no = 0o17\nbin = 0b101\nu = 1_000\nf = -1.5e3\ni = -inf\n"
			"when = 1979-05-27T07:32:00-08:00\nday = 1979-05-27\nat = 07:32:00\n");
	WB_CHECK(s.ok());
	WB_CHECK(s.get({"a"})->string == "\xC3\xA9\t");
	WB_CHECK(s.get({"b"})->string == "C:\\path");
	WB_CHECK(s.get({"c"})->string == "x y");
	WB_CHECK(s.get({"d"})->string == "l1\nl2");
	WB_CHECK(s.get({"h"})->integer == 255 && s.get({"o"})->integer == 15 &&
			s.get({"bin"})->integer == 5 && s.get({"u"})->integer == 1000);
	WB_CHECK(s.get({"f"})->number == -1500 && s.get({"i"})->number < -1e308);
	WB_CHECK(s.get({"when"})->string == "1979-05-27T07:32:00-08:00");
	WB_CHECK(s.get({"day"})->string == "1979-05-27" && s.get({"at"})->string == "07:32:00");
}

WB_TEST(toml_errors_say_where) {
	auto d = Document::parse("a = 1\nb = \n");
	WB_CHECK(!d.ok() && has(d.error(), "line 2"));
	WB_CHECK(!Document::parse("a = 1 b = 2\n").ok());
	WB_CHECK(!Document::parse("[t\n").ok());
	WB_CHECK(!Document::parse("s = \"open\n").ok());
	WB_CHECK(!Document::parse("x = [1, 2\n").ok());
	WB_CHECK(!Document::parse(std::string(10000, '[')).ok());
	auto bad = Document::parse("a = ");
	WB_CHECK(!bad.set({"a"}, integer(1)) && bad.text() == "a = ");
}

WB_TEST(toml_changes_in_place) {
	auto d = Document::parse(kAlacritty);
	WB_CHECK(d.set({"font", "size"}, integer(12)));
	WB_CHECK(has(d.text(), "[font]\nsize = 12.0\n"));  /* a float stays one */
	Value o;
	o.type = Value::Type::Number;
	o.number = 0.85;
	WB_CHECK(d.set({"window", "opacity"}, o));
	WB_CHECK(has(d.text(), "opacity = 0.85   # a bit see-through\n"));
	WB_CHECK(d.set({"window", "padding", "y"}, integer(8)));
	WB_CHECK(has(d.text(), "padding = { x = 4, y = 8 }\n"));
	WB_CHECK(d.set({"font", "normal", "family"}, str("Fira Code")));
	WB_CHECK(has(d.text(), "normal.family = \"Fira Code\"\n"));
	WB_CHECK(d.set({"keyboard", "bindings", size_t{1}, "key"}, str("W")));
	WB_CHECK(has(d.text(), "key = \"W\"\naction = \"Quit\"\n"));
	/* The rest as it was. */
	WB_CHECK(d.text().find("# Alacritty\nlive_config_reload = true\n\n[window]\n") == 0);
	WB_CHECK(d.ok());
}

WB_TEST(toml_adds_where_it_belongs) {
	auto d = Document::parse(kAlacritty);
	/* After the table's last key. */
	WB_CHECK(d.set({"font", "offset", "x"}, integer(1)));
	WB_CHECK(has(d.text(), "action = \"Quit\"\n\n[font.offset]\nx = 1\n"));
	WB_CHECK(d.set({"window", "decorations"}, str("None")));
	WB_CHECK(has(d.text(), "padding = { x = 4, y = 4 }\ndecorations = \"None\"\n\n[font]"));
	/* Into the dotted table that's there, not a [header] for it. */
	WB_CHECK(d.set({"font", "normal", "style"}, str("Medium")));
	WB_CHECK(has(d.text(), "normal.family = \"Iosevka\"\nnormal.style = \"Medium\"\n"));
	/* Into an inline table. */
	WB_CHECK(d.set({"window", "padding", "z"}, integer(0)));
	WB_CHECK(has(d.text(), "padding = { x = 4, y = 4, z = 0 }\n"));
	/* A new table: its own header, at the end. */
	WB_CHECK(d.set({"cursor", "style", "shape"}, str("Beam")));
	WB_CHECK(ends_with(d.text(), "\n\n[cursor.style]\nshape = \"Beam\"\n"));
	/* At the top: after its keys, before the first table. */
	WB_CHECK(d.set({"ipc_socket"}, str("x")));
	WB_CHECK(has(d.text(), "live_config_reload = true\nipc_socket = \"x\"\n\n[window]"));
	/* Into an existing array-of-tables element; not a new element. */
	WB_CHECK(d.set({"keyboard", "bindings", size_t{1}, "mods"}, str("Control")));
	WB_CHECK(has(d.text(), "key = \"Q\"\naction = \"Quit\"\nmods = \"Control\"\n"));
	WB_CHECK(!d.set({"keyboard", "bindings", size_t{2}, "key"}, str("Z")));
	/* Not through a value. */
	WB_CHECK(!d.set({"font", "size", "x"}, integer(1)));
	WB_CHECK(d.ok() && Document::parse(d.text()).ok());

	/* A file with only tables: a top key above the first one's comment. */
	auto t = Document::parse("# the window\n[window]\nopacity = 1.0\n");
	WB_CHECK(t.set({"a"}, integer(1)) && t.text() == "a = 1\n# the window\n[window]\nopacity = 1.0\n");
	/* Empty, and a key under an empty table. */
	auto e = Document::parse("");
	WB_CHECK(e.set({"a"}, integer(1)) && e.text() == "a = 1\n");
	WB_CHECK(e.set({"t", "b"}, integer(2)) && e.text() == "a = 1\n\n[t]\nb = 2\n");
	auto h = Document::parse("[t]\n\n[u]\n");
	WB_CHECK(h.set({"t", "k"}, integer(1)) && h.text() == "[t]\nk = 1\n\n[u]\n");
	/* Indented keys: the same indentation. */
	auto in = Document::parse("[t]\n  a = 1\n");
	WB_CHECK(in.set({"t", "b"}, integer(2)) && in.text() == "[t]\n  a = 1\n  b = 2\n");
	/* An empty inline table. */
	auto it = Document::parse("p = {}\n");
	WB_CHECK(it.set({"p", "x"}, integer(1)) && it.text() == "p = { x = 1 }\n");
	/* Null: no such thing in TOML. */
	WB_CHECK(!e.set({"n"}, Value{}));
}

WB_TEST(toml_removes) {
	auto d = Document::parse(kAlacritty);
	WB_CHECK(d.remove({"window", "opacity"}));
	WB_CHECK(has(d.text(), "[window]\npadding = { x = 4, y = 4 }\n") && d.ok());
	WB_CHECK(d.remove({"window", "padding", "x"}));
	WB_CHECK(has(d.text(), "padding = { y = 4 }\n"));
	WB_CHECK(d.remove({"window", "padding", "y"}));
	WB_CHECK(has(d.text(), "padding = {}\n"));
	WB_CHECK(d.remove({"keyboard", "bindings", size_t{0}, "mods"}));
	WB_CHECK(has(d.text(), "key = \"N\"\naction = \"CreateNewWindow\"\n"));
	WB_CHECK(!d.remove({"nope"}) && !d.remove({"font"}));
	WB_CHECK(Document::parse(d.text()).ok());
}

WB_TEST(toml_serializes) {
	Value arr;
	arr.type = Value::Type::Array;
	arr.items = {integer(1), str("a\"b")};
	WB_CHECK(wb::toml::serialize(arr) == "[1, \"a\\\"b\"]");
	Value obj;
	obj.type = Value::Type::Object;
	obj.members.emplace_back("x", integer(1));
	obj.members.emplace_back("a b", integer(2));
	WB_CHECK(wb::toml::serialize(obj) == "{ x = 1, \"a b\" = 2 }");
	WB_CHECK(wb::toml::key_text("ok_-9") == "ok_-9" && wb::toml::key_text("") == "\"\"");
}

WB_TEST(toml_survives_broken_files) {
	std::string a = kAlacritty;
	auto exercise = [](const std::string &t) {
		auto d = Document::parse(t);
		if (!d.ok())
			return;
		Value v;
		v.type = Value::Type::Integer;
		v.integer = 7;
		d.set({"font", "size"}, v);
		d.set({"window", "padding", "z"}, v);
		d.set({"cursor", "blink"}, v);
		d.remove({"window", "opacity"});
		WB_CHECK(Document::parse(d.text()).ok());
	};
	for (size_t n = 0; n <= a.size(); ++n)
		exercise(a.substr(0, n));
	for (size_t i = 0; i < a.size(); ++i)
		exercise(a.substr(0, i) + a.substr(i + 1));
}

/* A new nested key inside an element of an array of tables: a dotted key
 * in that element (a [header] couldn't name it, and building one threw). */
WB_TEST(toml_nested_key_in_array_element) {
	auto d = Document::parse("[[bind]]\nkey = \"a\"\n\n[[bind]]\nkey = \"b\"\n");
	WB_CHECK(d.ok());
	WB_CHECK(d.set(Path{std::string("bind"), size_t{0}, std::string("mods"),
			std::string("shift")}, integer(1)));
	WB_CHECK(d.ok());
	WB_CHECK(d.text().find("[[bind]]\nkey = \"a\"\nmods.shift = 1\n") != std::string::npos);
	WB_CHECK(d.text().find("[bind.mods]") == std::string::npos);
}

/* What TOML has no way to say here, or a table's place, is left alone. */
WB_TEST(toml_a_failed_edit_changes_nothing) {
	const std::string t = "a = 1\n\n[b]\nx = 1\n\n[[c]]\ny = 2\n\n[d.e]\nz = 3\n\n[f]\ng.h = 1\n";
	auto d = Document::parse(t);
	for (const Path &p : {Path{"b"}, Path{"c"}, Path{"d"}, Path{"d", "e"}, Path{"f", "g"},
			Path{"c", "new"}, Path{"a", "b"}, Path{"c", size_t{1}, "y"}}) {
		WB_CHECK(!d.set(p, integer(7)));
		WB_CHECK(d.ok() && d.text() == t);
	}
	WB_CHECK(!d.remove({"b"}) && !d.remove({"f", "g"}) && d.text() == t);
	WB_CHECK(d.set({"b", "x"}, integer(7)) && d.get({"b", "x"})->integer == 7);
}

/* As TOML has it: each thing once. */
WB_TEST(toml_defined_twice) {
	for (const char *t : {"a = 1\na = 2\n", "b = 1\n[b]\n", "[b]\n[b]\n", "[[b]]\n[b]\n",
			"[b]\n[[b]]\n", "a.b = 1\n[a]\n", "a = {}\n[a.b]\n", "a = { b = 1, b = 2 }\n",
			"[a.b]\n[a]\nb.c = 1\n", "a.b = 1\na.b.c = 2\n"})
		WB_CHECK(!Document::parse(t).ok());
	for (const char *t : {"[a.b]\n[a]\nc = 1\n", "a.b = 1\na.c = 2\n", "[a]\nb.c = 1\n[a.b.d]\n",
			"[[a]]\nk = 1\n[[a]]\nk = 2\n", "[[a]]\n[a.b]\n[[a]]\n[a.b]\n"})
		WB_CHECK(Document::parse(t).ok());
	/* An array in an array's element counts its own. */
	auto d = Document::parse("[[a]]\n[[a.b]]\nk = 1\n[a.b.c]\nm = 5\n[[a]]\n[[a.b]]\nk = 2\n");
	WB_CHECK(d.ok() && d.get({"a", size_t{0}, "b", size_t{0}, "c", "m"})->integer == 5);
	WB_CHECK(d.get({"a", size_t{1}, "b"})->items.size() == 1);
	WB_CHECK(d.get({"a", size_t{1}, "b", size_t{0}, "k"})->integer == 2);
}

/* An inline table over several lines (TOML 1.1), with comments. */
WB_TEST(toml_inline_table_comments) {
	auto d = Document::parse("p = {\n  x = 4, # c\n}\n");
	WB_CHECK(d.set({"p", "y"}, integer(5)));
	WB_CHECK(d.text() == "p = {\n  x = 4, # c\n  y = 5,\n}\n");
	WB_CHECK(d.remove({"p", "x"}) && d.text() == "p = {\n  y = 5,\n}\n");
	auto e = Document::parse("p = { x = 4 # c\n}\n");
	WB_CHECK(e.set({"p", "y"}, integer(5)) && e.get({"p", "y"})->integer == 5);
	WB_CHECK(has(e.text(), "# c\n") && Document::parse(e.text()).ok());
}

WB_TEST(toml_list_comments_stay) {
	auto list = [](std::initializer_list<const char *> names) {
		Value v;
		v.type = Value::Type::Array;
		for (const char *n : names)
			v.items.push_back(str(n));
		return v;
	};
	const char *t = "m = [ # mine\n  \"a\", # first\n  # about b\n  \"b\",\n]\n";
	auto d = Document::parse(t);
	WB_CHECK(d.set({"m"}, list({"a", "c"})));
	WB_CHECK(d.text() == "m = [ # mine\n  \"a\", # first\n  # about b\n  \"c\",\n]\n");
	WB_CHECK(d.set({"m"}, list({"a", "c", "d"})));
	WB_CHECK(has(d.text(), "  \"c\",\n  \"d\",\n]\n"));
	WB_CHECK(d.set({"m"}, list({"c", "d"})));
	WB_CHECK(d.text() == "m = [ # mine\n  # about b\n  \"c\",\n  \"d\",\n]\n");
	/* A float stays one, here too. */
	auto f = Document::parse("v = [1.0, 2.5]\n");
	Value v;
	v.type = Value::Type::Array;
	v.items = {integer(1), integer(3)};
	WB_CHECK(f.set({"v"}, v) && f.text() == "v = [1.0, 3.0]\n");
}

/* A file with Windows' line ends gets no others. */
WB_TEST(toml_line_ends) {
	auto d = Document::parse("a = [\r\n  1, # one\r\n]\r\n\r\n[t]\r\nb = 1\r\n");
	Value v;
	v.type = Value::Type::Array;
	v.items = {integer(1), integer(2)};
	WB_CHECK(d.set({"a"}, v) && d.set({"t", "c"}, integer(2)) && d.set({"u", "k"}, integer(3)));
	WB_CHECK(d.text() == "a = [\r\n  1, # one\r\n  2,\r\n]\r\n\r\n[t]\r\nb = 1\r\nc = 2\r\n"
			"\r\n[u]\r\nk = 3\r\n");
}

namespace {

/* Random TOML with the value it holds. */
struct Maker {
	std::mt19937 rng{20261224};
	int comments = 0, names = 0;

	size_t pick(size_t n) { return rng() % n; }
	bool chance(int percent) { return pick(100) < static_cast<size_t>(percent); }
	std::string comment() { return "# c" + std::to_string(++comments) + " ], }"; }
	std::string line_end() { return (chance(25) ? " " + comment() : "") + "\n"; }
	std::string name() {
		static const char *const odd[] = {"", " x", ".y", "#z"};
		return "k" + std::to_string(++names) + odd[chance(20) ? 1 + pick(3) : 0];
	}
	/* Inside brackets. */
	std::string gap() {
		if (chance(60))
			return chance(50) ? " " : "";
		return (chance(50) ? " " + comment() : "") + "\n  ";
	}
	Value scalar() {
		Value v;
		switch (pick(4)) {
		case 0:
			v.type = Value::Type::Number;
			v.number = static_cast<double>(pick(100)) + 0.5;
			return v;
		case 1:
			v.type = Value::Type::Bool;
			v.boolean = chance(50);
			return v;
		case 2: return str(chance(50) ? "a # \"b\", ]" : "plain");
		default: return integer(static_cast<int>(pick(9)));
		}
	}
	std::string value(Value &v, int depth) {
		size_t kind = depth > 2 ? 9 : pick(10);
		if (kind > 1) {
			v = scalar();
			return wb::toml::serialize(v);
		}
		v = Value{};
		v.type = kind == 0 ? Value::Type::Array : Value::Type::Object;
		std::string out = kind == 0 ? "[" : "{";
		size_t n = pick(4);
		for (size_t i = 0; i < n; ++i) {
			Value item;
			out += gap();
			if (kind == 0) {
				out += value(item, depth + 1);
				v.items.push_back(item);
			} else {
				std::string k = name();
				out += wb::toml::key_text(k) + " = " + value(item, depth + 1);
				v.members.emplace_back(k, item);
			}
			out += gap();
			if (i + 1 < n || chance(30))
				out += ",";
		}
		return out + gap() + (kind == 0 ? "]" : "}");
	}
	std::string keys(Value &table) {
		std::string out;
		for (size_t n = pick(4); n > 0; --n) {
			if (chance(20))
				out += comment() + "\n";
			std::string k = name();
			out += wb::toml::key_text(k);
			Value *at = &table;
			if (chance(20)) {
				Value sub;
				sub.type = Value::Type::Object;
				table.members.emplace_back(k, sub);
				at = &table.members.back().second;
				k = name();
				out += "." + wb::toml::key_text(k);
			}
			Value v;
			out += " = " + value(v, 0) + line_end();
			at->members.emplace_back(k, v);
		}
		return out;
	}
	std::string make(Value &root) {
		root = Value{};
		root.type = Value::Type::Object;
		std::string out = keys(root);
		for (size_t n = pick(4); n > 0; --n) {
			std::string k = name();
			bool array = chance(30);
			Value v;
			v.type = array ? Value::Type::Array : Value::Type::Object;
			for (size_t i = array ? 1 + pick(2) : 1; i > 0; --i) {
				Value table;
				table.type = Value::Type::Object;
				out += (array ? "[[" : "[") + wb::toml::key_text(k) + (array ? "]]" : "]") + line_end() +
						keys(table);
				if (array)
					v.items.push_back(table);
				else
					v = table;
			}
			root.members.emplace_back(k, v);
		}
		return out;
	}
};

void places(const Value &v, const Path &at, std::vector<Path> &out) {
	for (const auto &[k, m] : v.members) {
		Path p = at;
		p.emplace_back(k);
		out.push_back(p);
		places(m, p, out);
	}
	for (size_t i = 0; i < v.items.size(); ++i) {
		Path p = at;
		p.emplace_back(i);
		places(v.items[i], p, out);
	}
}

}  // namespace

/* What's after an item that's gone doesn't end up in its comment. */
WB_TEST(toml_comment_of_an_item_gone) {
	auto t = Document::parse("t = { a = 1 # one\n  , b = 2 }\n");
	WB_CHECK(t.remove({"t", "a"}));
	WB_CHECK(has(t.text(), "# one\n") && t.get({"t", "b"})->integer == 2);
	auto l = Document::parse("l = [\n  6 # six\n  , 2 ]\n");
	Value v = *l.get({"l"});
	v.items.erase(v.items.begin());
	WB_CHECK(l.set({"l"}, v) && has(l.text(), "# six\n"));
	v.items.clear();
	auto e = Document::parse("l = [ 6 # six\n  , ]\n");
	WB_CHECK(e.set({"l"}, v) && has(e.text(), "# six\n") && e.get({"l"})->items.empty());
}

/* Any edit either does just what was asked, losing no comment, or changes
 * nothing and says so. */
WB_TEST(toml_random_edits) {
	Maker m;
	int done = 0, refused = 0;
	for (int round = 0; round < 1500; ++round) {
		m.comments = m.names = 0;
		Value model;
		std::string text = m.make(model);
		auto d = Document::parse(text);
		bool good = d.ok() && wb::jsonc::same(*d.get({}), model);
		std::vector<Path> all;
		places(model, {}, all);
		Path path = all.empty() || m.chance(20) ? Path{} : all[m.pick(all.size())];
		if (path.empty() || m.chance(30))
			path.emplace_back(std::string("new"));
		auto was = d.get(path);
		bool made, table = was && was->type == Value::Type::Object;
		bool array = was && was->type == Value::Type::Array;
		/* A key can always be changed or taken away (not an array's item,
		 * nor [[header]]s, which are no key's value). */
		const auto *name = std::get_if<std::string>(&path.back());
		bool headers = array && name && has(text, "[[" + wb::toml::key_text(*name) + "]]");
		bool in_array = std::ranges::any_of(path, [](const auto &part) {
			return std::holds_alternative<size_t>(part);
		});
		if (was && m.chance(30)) {
			made = d.remove(path);
			good = good && (!made || !d.get(path));
			good = good && (made || table || in_array || headers);
		} else {
			Value v = m.scalar();
			if (array) {
				v = *was;
				if (!v.items.empty() && m.chance(50))
					v.items.erase(v.items.begin() + static_cast<long>(m.pick(v.items.size())));
				if (m.chance(50))
					v.items.push_back(m.scalar());
			}
			made = d.set(path, v);
			auto want = wb::jsonc::with_change(model, path, &v);
			good = good && (!made || (want && wb::jsonc::same(*d.get({}), *want)));
			/* (All that's gone may have been in a table replaced, or an
			 * item's own line.) */
			if (made && !table && !array)
				for (int i = 1; i <= m.comments; ++i)
					good = good && has(d.text(), "# c" + std::to_string(i) + " ");
			good = good && (made || !was || table || in_array || headers);
		}
		auto again = Document::parse(d.text());
		good = good && again.ok() && wb::jsonc::same(*again.get({}), *d.get({})) &&
				(made || d.text() == text);
		++(made ? done : refused);
		WB_CHECK(good);
		if (!good) {
			fprintf(stderr, "round %d (%s):\n%s\n--- became (%d)\n%s\n", round, d.error().c_str(),
					text.c_str(), made, d.text().c_str());
			break;
		}
	}
	WB_CHECK(done > 750 && refused > 50);
}
