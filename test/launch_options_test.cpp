#include "wb_test.hpp"

#include <string>

#include "waybox/launch_options.hpp"

using namespace wb::launch;

namespace {

Options opts(std::string args, std::map<std::string, std::string> env = {}) {
	Options o;
	o.args = std::move(args);
	o.env = std::move(env);
	return o;
}

const char *kSource = R"(# A comment, kept
[Desktop Entry]
Type=Application
Name=Browser
Name[de]=Browser (de)
TryExec=browser
Exec=browser %u
Icon=browser
Actions=new-window;private;

[Desktop Action new-window]
Name=New Window
Exec=browser --new-window

[Desktop Action private]
Name=Private
Exec = "/opt/My Browser/browser" --private %u

[X-Other Group]
Exec=not-a-launch
)";

}  // namespace

WB_TEST(split_args_like_a_shell) {
	auto w = split_args("  --a  'b c' \"d \\\"e\\\"\" f\\ g --x=\"1 2\"");
	WB_CHECK(w.has_value());
	if (w)
		WB_CHECK((*w == std::vector<std::string>{"--a", "b c", "d \"e\"", "f g", "--x=1 2"}));
	WB_CHECK(split_args("").value().empty());
	WB_CHECK(split_args("   ").value().empty());
	WB_CHECK(!split_args("'open").has_value());
	WB_CHECK(!split_args("\"open").has_value());
	/* In "...", only \" \\ \$ \` escape; other backslashes stay. */
	WB_CHECK((split_args("\"a\\nb\"").value() == std::vector<std::string>{"a\\nb"}));
	WB_CHECK((split_args("''").value() == std::vector<std::string>{""}));
}

WB_TEST(env_names) {
	WB_CHECK(env_name_ok("GDK_SCALE"));
	WB_CHECK(env_name_ok("_x1"));
	WB_CHECK(!env_name_ok(""));
	WB_CHECK(!env_name_ok("1X"));
	WB_CHECK(!env_name_ok("A-B"));
	WB_CHECK(!env_name_ok("A B"));
	WB_CHECK(options_problem(opts("--a")).kind == Problem::Kind::None);
	WB_CHECK(options_problem(opts("'x")).kind == Problem::Kind::Quote);
	Problem p = options_problem(opts("", {{"A-B", "1"}}));
	WB_CHECK(p.kind == Problem::Kind::EnvName && p.detail == "A-B");
}

WB_TEST(exec_word_quotes_per_spec) {
	WB_CHECK(exec_word("--password-store=gnome-libsecret") == "--password-store=gnome-libsecret");
	WB_CHECK(exec_word("a b") == "\"a b\"");
	WB_CHECK(exec_word("") == "\"\"");
	/* Inside quotes: " ` $ \ escaped; then the string escape doubles each
	 * backslash (the spec's four for a literal one). */
	WB_CHECK(exec_word("say \"hi\"") == "\"say \\\\\"hi\\\\\"\"");
	WB_CHECK(exec_word("$HOME") == "\"\\\\$HOME\"");
	WB_CHECK(exec_word("a\\b") == "\"a\\\\\\\\b\"");
	WB_CHECK(exec_word("x;y") == "\"x;y\"");
	WB_CHECK(exec_word("~") == "\"~\"");
	/* A percent is never a field code of ours. */
	WB_CHECK(exec_word("50%") == "50%%");
	WB_CHECK(exec_word("%U") == "%%U");
	WB_CHECK(exec_word("a %U") == "\"a %%U\"");
}

WB_TEST(exec_with_after_the_program_field_codes_kept) {
	WB_CHECK(exec_with("browser %u", opts("--a")).value() == "browser --a %u");
	WB_CHECK(exec_with("browser", opts("--a 'b c'")).value() == "browser --a \"b c\"");
	WB_CHECK(exec_with("browser %u", opts("", {{"GDK_SCALE", "2"}})).value() ==
			"env GDK_SCALE=2 browser %u");
	WB_CHECK(exec_with("browser %U", opts("--a", {{"B", "x y"}, {"A", "1"}})).value() ==
			"env A=1 \"B=x y\" browser --a %U");
	/* A quoted program, escapes and all. */
	WB_CHECK(exec_with("\"/opt/My Browser/browser\" --private %u", opts("--a")).value() ==
			"\"/opt/My Browser/browser\" --a --private %u");
	WB_CHECK(exec_with("\"/opt/a\\\\\"b/x\" %f", opts("--a")).value() ==
			"\"/opt/a\\\\\"b/x\" --a %f");
	/* The source's own env: the program it runs gets the arguments. */
	WB_CHECK(exec_with("env FOO=1 /usr/bin/app %U", opts("--a")).value() ==
			"env FOO=1 /usr/bin/app --a %U");
	WB_CHECK(exec_with("/usr/bin/env -u X app", opts("--a")).value() ==
			"/usr/bin/env --a -u X app");
	/* Nothing to run, or an open quote: left alone. */
	WB_CHECK(!exec_with("", opts("--a")).has_value());
	WB_CHECK(!exec_with("\"open %u", opts("--a")).has_value());
}

WB_TEST(exec_with_is_idempotent_and_exec_without_its_inverse) {
	const char *execs[] = {"browser %u", "browser", "\"/opt/My Browser/browser\" --private %u",
			"env FOO=1 app %U", "a\\sb --x"};
	Options all[] = {opts("--a"), opts("", {{"A", "1"}}), opts("--a 'b c'", {{"A", "1"},
			{"Z", "x\\y"}}), opts("--x=50%")};
	for (const char *e : execs) {
		for (const Options &o : all) {
			std::string with = exec_with(e, o).value();
			WB_CHECK(with != e);
			WB_CHECK(exec_with(with, o).value() == with);
			WB_CHECK(exec_without(with, o) == e);
		}
	}
	/* Each part on its own: the env there already, the arguments not. */
	WB_CHECK(exec_with("env A=1 browser %u", opts("--a", {{"A", "1"}})).value() ==
			"env A=1 browser --a %u");
	/* Without, where they aren't: unchanged. */
	WB_CHECK(exec_without("browser %u", opts("--a", {{"A", "1"}})) == "browser %u");
	/* A longer argument that starts the same isn't ours. */
	WB_CHECK(exec_without("browser --ab %u", opts("--a")) == "browser --ab %u");
	WB_CHECK(exec_shown("\"a\\\\\"b\" \\s%u") == "\"a\\\"b\"  %u");
}

WB_TEST(flatpak_arguments_after_the_app_id) {
	const char *id = "org.example.Chat";
	const char *exec = "/usr/bin/flatpak run --branch=stable --arch=x86_64 --command=chat "
			"org.example.Chat @@u %U @@";
	Options o = opts("--ozone-platform=wayland 'a b'", {{"A", "1"}});
	std::string with = exec_with(exec, o, id).value();
	WB_CHECK_EQ(with, std::string("env A=1 /usr/bin/flatpak run --branch=stable --arch=x86_64 "
			"--command=chat org.example.Chat --ozone-platform=wayland \"a b\" @@u %U @@"));
	WB_CHECK(exec_with(with, o, id).value() == with);
	WB_CHECK(exec_without(with, o, id) == exec);
	WB_CHECK(flatpak_runs_id(exec, id));
	/* The id as part of another word (--command=org.example.Chat) isn't it. */
	WB_CHECK(!flatpak_runs_id("flatpak run --command=org.example.Chat other", id));
	WB_CHECK(!flatpak_runs_id(exec, ""));
	/* Nor the program itself. */
	WB_CHECK(!flatpak_runs_id("org.example.Chat --x", id));
	/* No word is the id: after the program, as for any entry. */
	WB_CHECK(exec_with("/opt/chat/run.sh %U", opts("--a"), id).value() ==
			"/opt/chat/run.sh --a %U");
	WB_CHECK(!flatpak_runs_id("/opt/chat/run.sh %U", id));
	/* Without the id: after the program (flatpak itself). */
	WB_CHECK(exec_with("flatpak run org.example.Chat", opts("--a")).value() ==
			"flatpak --a run org.example.Chat");
	/* A whole entry: its own X-Flatpak, every Exec; removed exactly. */
	std::string entry = std::string("[Desktop Entry]\nType=Application\nName=Chat\nExec=") + exec +
			"\nX-Flatpak=org.example.Chat\nActions=new;\n\n[Desktop Action new]\nName=New\n"
			"Exec=/usr/bin/flatpak run --command=chat org.example.Chat --new-window\n";
	std::string changed = entry_with(entry, opts("--a"));
	WB_CHECK(changed.find("org.example.Chat --a @@u %U @@") != std::string::npos);
	WB_CHECK(changed.find("org.example.Chat --a --new-window") != std::string::npos);
	WB_CHECK(entry_without(changed, opts("--a")) == entry);
	/* plan() through it: generated and in place alike. */
	Files f;
	f.source_path = "/var/lib/flatpak/exports/share/applications/org.example.Chat.desktop";
	f.source = entry;
	f.source_hash = "sha256:1";
	Step st = plan(f, std::nullopt, opts("--a"));
	WB_CHECK(st.kind == Step::Kind::Write && entry_exec(st.text) ==
			std::string("/usr/bin/flatpak run --branch=stable --arch=x86_64 --command=chat "
			"org.example.Chat --a @@u %U @@"));
	f.user = changed;
	f.source.reset();
	st = plan(f, opts("--a"), Options{});
	WB_CHECK(st.kind == Step::Kind::Write && st.text == entry);
}

WB_TEST(entry_with_every_exec_and_nothing_else) {
	Options o = opts("--a", {{"A", "1"}});
	std::string with = entry_with(kSource, o);
	std::string expected = kSource;
	auto swap = [&expected](const std::string &from, const std::string &to) {
		size_t at = expected.find(from);
		WB_CHECK(at != std::string::npos);
		if (at != std::string::npos)
			expected.replace(at, from.size(), to);
	};
	swap("Exec=browser %u", "Exec=env A=1 browser --a %u");
	swap("Exec=browser --new-window", "Exec=env A=1 browser --a --new-window");
	swap("Exec = \"/opt/My Browser/browser\" --private %u",
			"Exec = env A=1 \"/opt/My Browser/browser\" --a --private %u");
	WB_CHECK_EQ(with, expected);
	WB_CHECK(entry_without(with, o) == kSource);
	WB_CHECK(entry_with(with, o) == with);
	WB_CHECK(entry_exec(with) == "env A=1 browser --a %u");
	WB_CHECK(entry_action_count(kSource) == 2);
	WB_CHECK(entry_with("no groups at all\n", o) == "no groups at all\n");
}

WB_TEST(generate_marks_and_plan_rebuilds_on_hash) {
	Options o = opts("--a");
	std::string gen = generate(kSource, "/usr/share/applications/browser.desktop", "sha256:1", o);
	std::optional<Marker> m = marker(gen);
	WB_CHECK(m.has_value());
	if (m)
		WB_CHECK(m->source == "/usr/share/applications/browser.desktop" && m->hash == "sha256:1");
	WB_CHECK(!marker(kSource).has_value());
	WB_CHECK(entry_exec(gen) == "browser --a %u");

	Files f;
	f.source_path = "/usr/share/applications/browser.desktop";
	f.source = kSource;
	f.source_hash = "sha256:1";
	/* None yet: generated. */
	Step s = plan(f, std::nullopt, o);
	WB_CHECK(s.kind == Step::Kind::Write && s.text == gen && s.mode == Mode::Generated);
	/* There and current: nothing. */
	f.user = gen;
	s = plan(f, o, o);
	WB_CHECK(s.kind == Step::Kind::Nothing && s.mode == Mode::Generated);
	/* The source updated: rebuilt from it. */
	std::string updated = std::string(kSource) + "Keywords=web;\n";
	f.source = updated;
	f.source_hash = "sha256:2";
	s = plan(f, o, o);
	WB_CHECK(s.kind == Step::Kind::Write);
	WB_CHECK(s.text == generate(updated, f.source_path, "sha256:2", o));
	/* The same text but another hash (or path): marked anew. */
	f.source = kSource;
	s = plan(f, o, o);
	WB_CHECK(s.kind == Step::Kind::Write && marker(s.text)->hash == "sha256:2");
	f.source_hash = "sha256:1";
	f.source_path = "/usr/local/share/applications/browser.desktop";
	s = plan(f, o, o);
	WB_CHECK(s.kind == Step::Kind::Write && marker(s.text)->source == f.source_path);
	f.source_path = "/usr/share/applications/browser.desktop";
	/* Other options: rebuilt with them. */
	Options other = opts("--b");
	s = plan(f, o, other);
	WB_CHECK(s.kind == Step::Kind::Write && entry_exec(s.text) == "browser --b %u");
	/* A generated file that lost the options: rebuilt. */
	f.user = generate(kSource, f.source_path, f.source_hash, Options{});
	s = plan(f, o, o);
	WB_CHECK(s.kind == Step::Kind::Write && s.text == gen);
	/* Removed: deleted. Its source gone: deleted. */
	f.user = gen;
	s = plan(f, o, Options{});
	WB_CHECK(s.kind == Step::Kind::Delete && !s.mode);
	Files gone = f;
	gone.source.reset();
	gone.source_path.clear();
	WB_CHECK(plan(gone, o, o).kind == Step::Kind::Delete);
	/* No source and no file: nothing to do (it isn't installed). */
	gone.user.reset();
	s = plan(gone, o, o);
	WB_CHECK(s.kind == Step::Kind::Nothing && !s.mode);
	/* Nothing wanted, nothing there. */
	Files none = f;
	none.user.reset();
	WB_CHECK(plan(none, std::nullopt, Options{}).kind == Step::Kind::Nothing);
}

WB_TEST(plan_in_place_adopt_reapply_and_remove) {
	/* The user's own file (no marker): changed where it is. */
	std::string mine = "[Desktop Entry]\nType=Application\nName=Mine\nExec=mine %F\n"
			"X-Custom=kept\n";
	Files f;
	f.user = mine;
	f.source_path = "/usr/share/applications/mine.desktop";
	f.source = kSource;
	f.source_hash = "sha256:1";
	Options o = opts("--a", {{"A", "1"}});
	Step s = plan(f, std::nullopt, o);
	WB_CHECK(s.kind == Step::Kind::Write && s.mode == Mode::InPlace);
	WB_CHECK(s.text == "[Desktop Entry]\nType=Application\nName=Mine\n"
			"Exec=env A=1 mine --a %F\nX-Custom=kept\n");
	WB_CHECK(!marker(s.text).has_value());
	std::string applied = s.text;
	/* As it is: nothing. */
	f.user = applied;
	s = plan(f, o, o);
	WB_CHECK(s.kind == Step::Kind::Nothing && s.mode == Mode::InPlace);
	/* Rewritten without the change (by the app): put back. */
	std::string rewritten = "[Desktop Entry]\nType=Application\nName=Mine 2\nExec=mine %F\n";
	f.user = rewritten;
	s = plan(f, o, o);
	WB_CHECK(s.kind == Step::Kind::Write &&
			s.text == "[Desktop Entry]\nType=Application\nName=Mine 2\nExec=env A=1 mine --a %F\n");
	/* Other options: the old ones out, the new in. */
	f.user = applied;
	Options other = opts("--b");
	s = plan(f, o, other);
	WB_CHECK(s.kind == Step::Kind::Write &&
			s.text == "[Desktop Entry]\nType=Application\nName=Mine\nExec=mine --b %F\n"
			"X-Custom=kept\n");
	/* Removed: back to exactly what it was. */
	s = plan(f, o, Options{});
	WB_CHECK(s.kind == Step::Kind::Write && s.text == mine && !s.mode);
	/* Removed when it was never applied: nothing. */
	f.user = mine;
	WB_CHECK(plan(f, std::nullopt, Options{}).kind == Step::Kind::Nothing);
	/* No source at all (a file only the user has): in place still. */
	Files only;
	only.user = mine;
	s = plan(only, std::nullopt, o);
	WB_CHECK(s.kind == Step::Kind::Write && s.mode == Mode::InPlace);
}

WB_TEST(summary_and_empty) {
	WB_CHECK(summary(opts("  --a  ", {{"A", "1"}})) == "A=1 --a");
	WB_CHECK(summary(Options{}).empty());
	WB_CHECK(opts("   ").empty());
	WB_CHECK(!opts("", {{"A", ""}}).empty());
	WB_CHECK(mode_from(mode_name(Mode::InPlace)) == Mode::InPlace);
	WB_CHECK(mode_from(mode_name(Mode::Generated)) == Mode::Generated);
	WB_CHECK(!mode_from("other").has_value());
}

WB_TEST(store_round_trip_keeps_comments) {
	std::map<std::string, Stored> e;
	e["b.desktop"] = {opts("--x 'y z'", {{"GDK_SCALE", "2"}}), Mode::Generated};
	e["a.desktop"] = {opts("", {{"MESA_X", "1"}}), Mode::InPlace};
	std::string text = store_text("", e);
	WB_CHECK(text.starts_with("# Launch options"));
	WB_CHECK(parse_store(text) == e);
	/* Edited by hand: a comment of the user's stays. */
	text += "# mine\n";
	std::map<std::string, Stored> fewer;
	fewer["b.desktop"] = {opts("", {{"GDK_SCALE", "3"}}), Mode::Generated};
	std::string now = store_text(text, fewer);
	WB_CHECK(parse_store(now) == fewer);
	WB_CHECK(now.find("a.desktop") == std::string::npos);
	WB_CHECK(now.find("Arguments") == std::string::npos);
	WB_CHECK(now.find("# mine") != std::string::npos);
	WB_CHECK(now.starts_with("# Launch options"));
	/* Mode gone: its key too. */
	fewer["b.desktop"].mode.reset();
	WB_CHECK(store_text(now, fewer).find("Mode=") == std::string::npos);
	/* An invalid name or an empty group isn't an entry. */
	auto read = parse_store("[x.desktop]\nEnvironment.A-B=1\n[y.desktop]\nArguments=--y\n"
			"Mode=nonsense\n");
	WB_CHECK(read.size() == 1 && read.contains("y.desktop"));
	WB_CHECK(!read["y.desktop"].mode.has_value());
	WB_CHECK(store_text(text, {}).find("[") == std::string::npos);
}
