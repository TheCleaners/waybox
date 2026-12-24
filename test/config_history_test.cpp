#include "wb_test.hpp"

#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <optional>
#include <string>
#include <sys/stat.h>
#include <system_error>
#include <utility>
#include <unistd.h>
#include <vector>

#include "waybox/config_history.hpp"

namespace fs = std::filesystem;
using namespace wb::history;
using State = History::State;

namespace {

/* A folder of its own for each test: the files, and the history. */
struct Box {
	std::string root;
	Box() {
		char t[] = "/tmp/wb-history-XXXXXX";
		root = mkdtemp(t);
	}
	~Box() {
		std::error_code ec;
		fs::remove_all(root, ec);
	}
	std::string path(const std::string &name) const { return root + "/" + name; }
	std::string folder() const { return root + "/state/history"; }
	void put(const std::string &name, const std::string &text) const {
		std::ofstream(path(name), std::ios::binary) << text;
	}
	std::optional<std::string> get(const std::string &name) const {
		std::ifstream f(path(name), std::ios::binary);
		if (!f)
			return std::nullopt;
		return std::string(std::istreambuf_iterator<char>(f), {});
	}
};

mode_t mode_of(const std::string &path) {
	struct stat st {};
	return ::stat(path.c_str(), &st) == 0 ? st.st_mode & 07777 : 0;
}

/* A save changing each file to its new text (nullopt: removed). */
std::string save(History &h, const Box &b,
		const std::vector<std::pair<std::string, std::optional<std::string>>> &files,
		std::vector<wb::ChangeItem> words = {}) {
	h.begin();
	for (const auto &[name, text] : files) {
		std::string err;
		WB_CHECK(h.keep(Item::Kind::File, b.path(name), &err));
		if (text)
			b.put(name, *text);
		else
			fs::remove(b.path(name));
	}
	return h.finish(std::move(words));
}

Save find(const History &h, const std::string &id) {
	for (Save &s : h.list())
		if (s.id == id)
			return s;
	WB_CHECK(false);
	return {};
}

History::Result undo(History &h, const std::string &id, bool replace = false) {
	Save s = find(h, id);
	return h.undo(s, h.plan(s), replace);
}

State state(const History &h, const std::string &id, size_t item = 0) {
	auto plan = h.plan(find(h, id));
	WB_CHECK(item < plan.size());
	return item < plan.size() ? plan[item].state : State::Unreadable;
}

/* The files, but the nth write and those after it (from 1) fail; `before`
 * runs ahead of each write. */
struct Failing {
	int fail_at = 0, fail_until = 1 << 20, writes = 0;
	std::function<void(int)> before;
	Store store() {
		Store s = file_store();
		auto real = s.write;
		s.write = [this, real](const Item &i, const std::optional<Content> &c, std::string *e) {
			++writes;
			if (before)
				before(writes);
			if (fail_at != 0 && writes >= fail_at && writes < fail_until) {
				*e = i.target + ": no space left";
				return false;
			}
			return real(i, c, e);
		};
		return s;
	}
};

}  // namespace

WB_TEST(history_save_and_undo) {
	Box b;
	b.put("rc.xml", "old");
	b.put("same", "same");
	History h(b.folder());
	std::string id = save(h, b, {{"rc.xml", "new"}, {"same", "same"}}, {{"Theme", "A", "B"}});
	WB_CHECK(!id.empty());
	auto saves = h.list();
	WB_CHECK(saves.size() == 1 && saves[0].finished && saves[0].time > 0);
	WB_CHECK(saves[0].items.size() == 1);  /* what didn't change isn't listed */
	WB_CHECK(saves[0].words.size() == 1 && saves[0].words[0].after == "B");
	auto r = undo(h, id);
	WB_CHECK(r.ok && r.error.empty() && r.done.size() == 1);
	WB_CHECK(b.get("rc.xml") == "old");
	saves = h.list();
	WB_CHECK(saves.size() == 2 && saves[0].kind == Save::Kind::Undone && saves[0].undoes == id);
	/* Its words are the save's, the other way round. */
	WB_CHECK(saves[0].words.size() == 1 && saves[0].words[0].before == "B" &&
			saves[0].words[0].after == "A");
	WB_CHECK(History::undone(saves, id) && !History::undone(saves, r.id));
	/* The undo undone: the save is back, and no longer undone. */
	auto again = undo(h, r.id);
	WB_CHECK(again.ok && b.get("rc.xml") == "new");
	saves = h.list();
	WB_CHECK(!History::undone(saves, id) && History::undone(saves, r.id));
}

WB_TEST(history_nothing_changed_keeps_nothing) {
	Box b;
	b.put("a", "x");
	History h(b.folder());
	WB_CHECK(save(h, b, {{"a", "x"}}).empty());
	WB_CHECK(h.list().empty() && fs::is_empty(b.folder()));
}

WB_TEST(history_new_and_removed_files) {
	Box b;
	b.put("gone", "text");
	::chmod(b.path("gone").c_str(), 0640);
	History h(b.folder());
	std::string id = save(h, b, {{"new", "made"}, {"gone", std::nullopt}});
	auto r = undo(h, id);
	WB_CHECK(r.ok);
	WB_CHECK(!fs::exists(b.path("new")));   /* wasn't there: removed */
	WB_CHECK(b.get("gone") == "text" && mode_of(b.path("gone")) == 0640);
	WB_CHECK(undo(h, r.id).ok);
	WB_CHECK(b.get("new") == "made" && !fs::exists(b.path("gone")));
}

/* The history holds what the files do: private, whatever they are. */
WB_TEST(history_private) {
	Box b;
	b.put("a", "secret");
	fs::create_directories(b.folder());
	::chmod(b.folder().c_str(), 0755);
	History h(b.folder());
	std::string id = save(h, b, {{"a", "b"}});
	WB_CHECK(mode_of(b.folder()) == 0700);
	WB_CHECK(mode_of(b.folder() + "/" + id + ".json") == 0600);
	/* Before the save is done too. */
	h.begin();
	WB_CHECK(h.keep(Item::Kind::File, b.path("a"), nullptr));
	for (const auto &e : fs::directory_iterator(b.folder()))
		WB_CHECK(mode_of(e.path().string()) == 0600);
	h.finish({});
}

WB_TEST(history_permissions) {
	Box b;
	b.put("autostart", "one");
	::chmod(b.path("autostart").c_str(), 0600);
	History h(b.folder());
	h.begin();
	WB_CHECK(h.keep(Item::Kind::File, b.path("autostart"), nullptr));
	b.put("autostart", "two");
	::chmod(b.path("autostart").c_str(), 0711);
	std::string id = h.finish({});
	WB_CHECK(undo(h, id).ok);
	WB_CHECK(b.get("autostart") == "one" && mode_of(b.path("autostart")) == 0600);
	/* Changed by someone since: theirs stay. */
	std::string second = save(h, b, {{"autostart", "three"}});
	::chmod(b.path("autostart").c_str(), 0400);
	WB_CHECK(state(h, second) == State::Ready);
	WB_CHECK(undo(h, second).ok);
	WB_CHECK(b.get("autostart") == "one" && mode_of(b.path("autostart")) == 0400);
	/* Permissions alone are a change. */
	h.begin();
	WB_CHECK(h.keep(Item::Kind::File, b.path("autostart"), nullptr));
	::chmod(b.path("autostart").c_str(), 0755);
	std::string third = h.finish({});
	WB_CHECK(!third.empty() && state(h, third) == State::Ready);
	WB_CHECK(undo(h, third).ok && mode_of(b.path("autostart")) == 0400);
}

WB_TEST(history_outside_change_is_kept) {
	Box b;
	b.put("rc.xml", "old");
	b.put("menu.xml", "m1");
	History h(b.folder());
	std::string id = save(h, b, {{"rc.xml", "new"}, {"menu.xml", "m2"}}, {{"Theme", "A", "B"}});
	b.put("rc.xml", "edited by hand");
	WB_CHECK(state(h, id, 0) == State::Outside && state(h, id, 1) == State::Ready);
	/* The rest undone, that one left; and the save isn't undone whole. */
	auto r = undo(h, id);
	WB_CHECK(r.ok && r.done == std::vector<std::string>{b.path("menu.xml")});
	WB_CHECK(b.get("rc.xml") == "edited by hand" && b.get("menu.xml") == "m1");
	WB_CHECK(!History::undone(h.list(), id));
	WB_CHECK(find(h, r.id).partial && find(h, r.id).words.empty());
	/* Asked for: replaced, and the hand edit comes back by undoing that. */
	r = undo(h, id, true);
	WB_CHECK(r.ok && b.get("rc.xml") == "old");
	WB_CHECK(History::undone(h.list(), id));
	WB_CHECK(undo(h, r.id).ok && b.get("rc.xml") == "edited by hand");
}

WB_TEST(history_removed_outside) {
	Box b;
	b.put("a", "old");
	History h(b.folder());
	std::string id = save(h, b, {{"a", "new"}, {"made", "x"}});
	fs::remove(b.path("a"));
	fs::remove(b.path("made"));
	WB_CHECK(state(h, id, 0) == State::Outside);
	WB_CHECK(state(h, id, 1) == State::AlreadyBack);
	WB_CHECK(undo(h, id).ok && !fs::exists(b.path("a")));
}

WB_TEST(history_later_save) {
	Box b;
	b.put("rc.xml", "1");
	b.put("menu.xml", "m1");
	History h(b.folder());
	std::string first = save(h, b, {{"rc.xml", "2"}, {"menu.xml", "m2"}});
	std::string second = save(h, b, {{"rc.xml", "3"}});
	WB_CHECK(first < second);
	WB_CHECK(state(h, first, 0) == State::Later && state(h, first, 1) == State::Ready);
	WB_CHECK(state(h, second) == State::Ready);
	b.put("rc.xml", "by hand");
	WB_CHECK(state(h, first, 0) == State::Outside);
	b.put("rc.xml", "1");
	WB_CHECK(state(h, first, 0) == State::AlreadyBack);
	/* In turn, the newest first: each as it was. */
	b.put("rc.xml", "3");
	WB_CHECK(undo(h, second).ok && b.get("rc.xml") == "2");
	WB_CHECK(state(h, first, 0) == State::Ready);
	WB_CHECK(undo(h, first).ok && b.get("rc.xml") == "1" && b.get("menu.xml") == "m1");
}

/* Changed between the look and the write: not overwritten. */
WB_TEST(history_changed_at_the_last_moment) {
	Box b;
	b.put("a", "a1");
	b.put("b", "b1");
	History h(b.folder());
	std::string id = save(h, b, {{"a", "a2"}, {"b", "b2"}});
	Save s = find(h, id);
	auto plan = h.plan(s);
	b.put("b", "just now");
	auto r = h.undo(s, plan, true);
	WB_CHECK(!r.ok && r.error.find("just now") != std::string::npos && r.stuck.empty());
	WB_CHECK(b.get("b") == "just now");
	WB_CHECK(b.get("a") == "a2");       /* and the first is as it was */
	WB_CHECK(h.list().size() == 1);     /* nothing changed: no undo kept */
}

/* A write that fails part-way: nothing half undone. */
WB_TEST(history_failed_undo_rolls_back) {
	Box b;
	b.put("a", "a1");
	b.put("c", "c1");
	Failing f;
	History h(b.folder(), f.store());
	std::string id = save(h, b, {{"a", "a2"}, {"made", "m"}, {"c", "c2"}});
	f.fail_at = 3;
	f.fail_until = 4;
	auto r = undo(h, id);
	WB_CHECK(!r.ok && r.error.find("no space") != std::string::npos);
	WB_CHECK(r.done.empty() && r.stuck.empty() && r.id.empty());
	WB_CHECK(b.get("a") == "a2" && b.get("made") == "m" && b.get("c") == "c2");
	WB_CHECK(h.list().size() == 1 && !h.open());
	WB_CHECK(undo(h, id).ok && b.get("a") == "a1" && b.get("c") == "c1");
}

/* And the way back fails too: said, and kept so it can be undone. */
WB_TEST(history_failed_undo_stuck) {
	Box b;
	b.put("a", "a1");
	b.put("c", "c1");
	Failing f;
	History h(b.folder(), f.store());
	std::string id = save(h, b, {{"a", "a2"}, {"c", "c2"}});
	f.fail_at = 2;
	auto r = undo(h, id);
	WB_CHECK(!r.ok && r.stuck == std::vector<std::string>{b.path("a")});
	WB_CHECK(b.get("a") == "a1" && b.get("c") == "c2");
	auto saves = h.list();
	WB_CHECK(saves.size() == 2 && saves[0].partial && saves[0].items.size() == 1);
	WB_CHECK(!History::undone(saves, id));
	f.fail_at = 0;
	WB_CHECK(undo(h, saves[0].id).ok && b.get("a") == "a2");
}

/* Changed by someone while the undo was failing: theirs isn't replaced. */
WB_TEST(history_rollback_keeps_outside_change) {
	Box b;
	b.put("a", "a1");
	b.put("c", "c1");
	Failing f;
	History h(b.folder(), f.store());
	std::string id = save(h, b, {{"a", "a2"}, {"c", "c2"}});
	f.fail_at = 2;
	f.fail_until = 3;
	f.before = [&](int n) {
		if (n == 2)
			b.put("a", "someone else's");
	};
	auto r = undo(h, id);
	WB_CHECK(!r.ok && r.stuck.size() == 1);
	WB_CHECK(b.get("a") == "someone else's");
}

/* wbconf gone halfway through a save: still there, and never undone
 * without asking. */
WB_TEST(history_cut_short) {
	Box b;
	b.put("a", "old");
	b.put("untouched", "u");
	{
		History h(b.folder());
		h.begin();
		WB_CHECK(h.keep(Item::Kind::File, b.path("a"), nullptr));
		b.put("a", "new");
		WB_CHECK(h.keep(Item::Kind::File, b.path("untouched"), nullptr));
	}
	History h(b.folder());
	auto saves = h.list();
	WB_CHECK(saves.size() == 1 && !saves[0].finished);
	WB_CHECK(state(h, saves[0].id, 0) == State::Unknown);
	WB_CHECK(state(h, saves[0].id, 1) == State::AlreadyBack);
	undo(h, saves[0].id);
	WB_CHECK(b.get("a") == "new");
	WB_CHECK(undo(h, saves[0].id, true).ok && b.get("a") == "old");
}

WB_TEST(history_symlinks) {
	Box b;
	b.put("real", "old");
	fs::create_symlink("real", b.path("link"));
	fs::create_symlink(b.path("not-yet"), b.path("dangling"));
	WB_CHECK(resolve_links(b.path("link")) == b.path("real"));
	WB_CHECK(resolve_links(b.path("dangling")) == b.path("not-yet"));
	fs::create_symlink("loop", b.path("loop"));
	WB_CHECK(resolve_links(b.path("loop")) == b.path("loop"));
	History h(b.folder());
	std::string id = save(h, b, {{"link", "new"}, {"dangling", "made"}});
	WB_CHECK(undo(h, id).ok);
	WB_CHECK(b.get("real") == "old" && fs::is_symlink(b.path("link")));
	WB_CHECK(!fs::exists(b.path("not-yet")) && fs::is_symlink(b.path("dangling")));
	/* The link leading elsewhere since: neither file written. */
	id = save(h, b, {{"link", "newer"}});
	b.put("other", "other");
	fs::remove(b.path("link"));
	fs::create_symlink("other", b.path("link"));
	WB_CHECK(state(h, id) == State::Moved);
	undo(h, id, true);
	WB_CHECK(b.get("real") == "newer" && b.get("other") == "other");
}

/* What can't be read isn't taken for missing (undoing would remove it). */
WB_TEST(history_unreadable) {
	Box b;
	fs::create_directory(b.path("folder"));
	History h(b.folder());
	h.begin();
	std::string err;
	WB_CHECK(!h.keep(Item::Kind::File, b.path("folder"), &err) && !err.empty());
	h.finish({});
	b.put("a", "old");
	std::string id = save(h, b, {{"a", "new"}});
	fs::remove(b.path("a"));
	fs::create_directory(b.path("a"));
	WB_CHECK(state(h, id) == State::Unreadable);
	undo(h, id, true);
	WB_CHECK(fs::is_directory(b.path("a")));
	/* Replacing leaves it out, and still undoes the others. */
	id = save(h, b, {{"b", "new"}, {"c", "new"}});
	fs::remove(b.path("b"));
	fs::create_directory(b.path("b"));
	b.put("c", "by hand");
	auto r = undo(h, id, true);
	WB_CHECK(r.ok && r.done == std::vector<std::string>{b.path("c")});
	WB_CHECK(fs::is_directory(b.path("b")) && !fs::exists(b.path("c")));
	WB_CHECK(!History::undone(h.list(), id));
}

/* No history to write to: said before the file is touched, and no undo
 * that couldn't itself be undone. */
WB_TEST(history_cannot_be_kept) {
	Box b;
	b.put("a", "old");
	b.put("state", "a file where the folder would be");
	History h(b.folder());
	h.begin();
	std::string err;
	WB_CHECK(!h.keep(Item::Kind::File, b.path("a"), &err) && !err.empty());
	h.finish({});
	fs::remove(b.path("state"));
	std::string id = save(h, b, {{"a", "new"}});
	Save s = find(h, id);
	auto plan = h.plan(s);
	fs::remove_all(b.path("state"));
	b.put("state", "again");
	auto r = h.undo(s, plan, false);
	WB_CHECK(!r.ok && b.get("a") == "new");
}

WB_TEST(history_any_bytes) {
	Box b;
	std::string odd("a\0b\xff\xfe\n\x01\"\\", 9);
	b.put("a", odd);
	History h(b.folder());
	std::string id = save(h, b, {{"a", "plain é\n"}});
	WB_CHECK(undo(h, id).ok && b.get("a") == odd);
}

WB_TEST(history_limits) {
	Box b;
	b.put("a", "0");
	History h(b.folder(), file_store(), {.max_saves = 3, .max_bytes = 1 << 20});
	std::string last;
	for (int i = 1; i <= 5; ++i)
		last = save(h, b, {{"a", std::to_string(i)}});
	auto saves = h.list();
	WB_CHECK(saves.size() == 3 && saves[0].id == last && saves[2].items[0].after->text == "3");
	/* By size: the newest stays, however big. */
	History small(b.folder(), file_store(), {.max_saves = 50, .max_bytes = 4096});
	last = save(small, b, {{"a", std::string(10000, 'x')}});
	saves = small.list();
	WB_CHECK(saves.size() == 1 && saves[0].id == last);
}

/* A file cut or changed isn't a save: skipped, never half restored. */
WB_TEST(history_damaged_files) {
	Box b;
	b.put("a", "old");
	History h(b.folder());
	std::string id = save(h, b, {{"a", "new"}});
	std::string text = to_text(find(h, id));
	WB_CHECK(from_text(text).has_value());
	WB_CHECK(!from_text(text.substr(0, text.size() / 2)));
	WB_CHECK(!from_text("{}") && !from_text("[]") && !from_text(""));
	std::string no_before = R"({"version":1,"kind":"saved","items":[{"kind":"file",)"
			R"("name":"/x","target":"/x","after":null}]})";
	WB_CHECK(!from_text(no_before));
	std::string bad_hex = R"({"version":1,"kind":"saved","items":[{"kind":"file",)"
			R"("name":"/x","target":"/x","before":{"mode":420,"hex":"6g"},"after":null}]})";
	WB_CHECK(!from_text(bad_hex));
	std::ofstream(b.folder() + "/000000000000001.json") << "{";
	std::ofstream(b.folder() + "/notes.json") << text;
	WB_CHECK(h.list().size() == 1);
}

/* The clock set back: a new save is still the newest. */
WB_TEST(history_clock_back) {
	Box b;
	b.put("a", "1");
	History h(b.folder());
	std::string id = save(h, b, {{"a", "2"}});
	fs::rename(b.folder() + "/" + id + ".json", b.folder() + "/900000000000000.json");
	std::string next = save(h, b, {{"a", "3"}});
	WB_CHECK(next == "900000000000001" && h.list()[0].id == next);
}

/* Settings that aren't files, through the store given. */
WB_TEST(history_other_store) {
	Box b;
	std::optional<std::string> value = "Adwaita";
	Store s{[&](const Item &) {
				return value ? Now{Now::Kind::Present, {*value, 0}, ""} : Now{};
			},
			[&](const Item &, const std::optional<Content> &c, std::string *) {
				value = c ? std::optional(c->text) : std::nullopt;
				return true;
			}};
	History h(b.folder(), s);
	h.begin();
	WB_CHECK(h.keep(Item::Kind::Setting, "icon-theme", nullptr));
	value = "Papirus";
	std::string id = h.finish({});
	WB_CHECK(undo(h, id).ok && value == "Adwaita");
}
