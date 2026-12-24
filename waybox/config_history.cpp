#include "waybox/config_history.hpp"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <climits>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <ranges>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>

#include "waybox/atomic_file.hpp"
#include "waybox/json.hpp"
#include "waybox/unique_fd.hpp"

namespace wb::history {

namespace fs = std::filesystem;

namespace {

/* More than any settings file: past it, a file isn't kept (or changed). */
constexpr size_t kMaxFile = 16u << 20;
constexpr size_t kIdDigits = 15;  /* milliseconds since 1970, zeros first */

Now unreadable(std::string why) {
	return {Now::Kind::Unreadable, {}, std::move(why)};
}

Now read_file(const Item &item) {
	UniqueFd fd(::open(item.target.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC));
	if (!fd) {
		int e = errno;
		return e == ENOENT || e == ENOTDIR ? Now{} : unreadable(strerror(e));
	}
	struct stat st {};
	if (fstat(fd.get(), &st) != 0)
		return unreadable(strerror(errno));
	if (!S_ISREG(st.st_mode))
		return unreadable("not an ordinary file");
	Now now{Now::Kind::Present, {"", static_cast<mode_t>(st.st_mode & 07777)}, ""};
	char buf[8192];
	for (;;) {
		ssize_t n = ::read(fd.get(), buf, sizeof buf);
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0)
			return unreadable(strerror(errno));
		if (n == 0)
			return now;
		now.content.text.append(buf, static_cast<size_t>(n));
		if (now.content.text.size() > kMaxFile)
			return unreadable("too big to keep");
	}
}

bool write_file(const Item &item, const std::optional<Content> &content, std::string *error) {
	if (!content) {
		if (::unlink(item.target.c_str()) == 0 || errno == ENOENT)
			return true;
		*error = item.target + ": " + strerror(errno);
		return false;
	}
	std::error_code ec;
	fs::create_directories(fs::path(item.target).parent_path(), ec);
	return write_file_atomic(item.target, content->text, error, content->mode);
}

/* The same text, or both not there (permissions apart). */
bool same_text(const std::optional<Content> &a, const std::optional<Content> &b) {
	return a.has_value() == b.has_value() && (!a || a->text == b->text);
}

/* ---- A save as JSON ---- */

const char *kind_name(Save::Kind k) {
	switch (k) {
	case Save::Kind::Undone: return "undone";
	case Save::Kind::Reverted: return "reverted";
	case Save::Kind::Saved: break;
	}
	return "saved";
}

/* JSON text is UTF-8 and a file needn't be: one that wouldn't come back
 * the same is written in hexadecimal. */
json::Value content_value(const std::optional<Content> &c) {
	if (!c)
		return nullptr;
	json::Object o;
	o["mode"] = static_cast<int>(c->mode);
	auto back = json::parse(json::dump(json::Value(c->text)));
	if (back && back->string() != nullptr && *back->string() == c->text) {
		o["text"] = c->text;
	} else {
		std::string hex;
		hex.reserve(c->text.size() * 2);
		for (unsigned char b : c->text)
			hex += std::format("{:02x}", static_cast<unsigned>(b));
		o["hex"] = std::move(hex);
	}
	return o;
}

/* False: not a content (one half read would be restored as the whole). */
bool read_content(const json::Value *v, std::optional<Content> &out) {
	out.reset();
	if (v == nullptr)
		return false;
	if (v->is_null())
		return true;
	const json::Value *mode = v->get("mode");
	if (mode == nullptr || mode->number() == nullptr || *mode->number() < 0 ||
			*mode->number() > 07777)
		return false;
	Content c{"", static_cast<mode_t>(*mode->number())};
	if (const json::Value *t = v->get("text"); t != nullptr && t->string() != nullptr) {
		c.text = *t->string();
	} else if (const json::Value *h = v->get("hex"); h != nullptr && h->string() != nullptr) {
		const std::string &hex = *h->string();
		if (hex.size() % 2 != 0)
			return false;
		for (size_t i = 0; i < hex.size(); i += 2) {
			unsigned b = 0;
			auto [end, ec] = std::from_chars(hex.data() + i, hex.data() + i + 2, b, 16);
			if (ec != std::errc() || end != hex.data() + i + 2)
				return false;
			c.text += static_cast<char>(b);
		}
	} else {
		return false;
	}
	out = std::move(c);
	return true;
}

/* A save's file name without .json, or "": 15 digits. */
std::string id_of(const fs::path &file) {
	if (file.extension() != ".json")
		return {};
	std::string id = file.stem().string();
	bool digits = id.size() == kIdDigits &&
			std::ranges::all_of(id, [](char c) { return c >= '0' && c <= '9'; });
	return digits ? id : std::string();
}

/* The saves' ids in `folder`, the newest first. */
std::vector<std::string> ids_in(const std::string &folder) {
	std::vector<std::string> ids;
	std::error_code ec;
	fs::directory_iterator it(folder, ec), end;
	for (; !ec && it != end; it.increment(ec))
		if (std::string id = id_of(it->path()); !id.empty())
			ids.push_back(std::move(id));
	std::ranges::sort(ids, std::ranges::greater());
	return ids;
}

bool private_folder(const std::string &folder, std::string *error) {
	std::error_code ec;
	fs::create_directories(fs::path(folder).parent_path(), ec);
	struct stat st {};
	if ((::mkdir(folder.c_str(), 0700) != 0 && errno != EEXIST) ||
			::stat(folder.c_str(), &st) != 0) {
		*error = folder + ": " + strerror(errno);
		return false;
	}
	if ((st.st_mode & 077) != 0 && ::chmod(folder.c_str(), 0700) != 0) {
		*error = folder + ": " + strerror(errno);
		return false;
	}
	return true;
}

}  // namespace

Store file_store() {
	return {read_file, write_file};
}

std::string resolve_links(const std::string &path) {
	fs::path at = path;
	for (int hops = 0; hops < 40; ++hops) {
		std::error_code ec;
		if (!fs::is_symlink(fs::symlink_status(at, ec)))
			return at.string();
		fs::path to = fs::read_symlink(at, ec);
		if (ec)
			return path;
		at = to.is_absolute() ? to : at.parent_path() / to;
	}
	return path;
}

std::string to_text(const Save &save) {
	json::Array words, items;
	for (const ChangeItem &w : save.words)
		words.emplace_back(json::Object{{"where", w.where}, {"before", w.before},
				{"after", w.after}});
	for (const Item &i : save.items)
		items.emplace_back(json::Object{
				{"kind", i.kind == Item::Kind::File ? "file" : "setting"},
				{"name", i.name}, {"target", i.target},
				{"before", content_value(i.before)}, {"after", content_value(i.after)}});
	return json::dump(json::Object{{"version", 1}, {"kind", kind_name(save.kind)},
			{"time", static_cast<double>(save.time)}, {"undoes", save.undoes},
			{"partial", save.partial},
			{"finished", save.finished}, {"words", std::move(words)},
			{"items", std::move(items)}}) + "\n";
}

std::optional<Save> from_text(std::string_view text) {
	auto v = json::parse(text);
	if (!v)
		return std::nullopt;
	const json::Value *version = v->get("version"), *time = v->get("time"),
			*finished = v->get("finished"), *partial = v->get("partial"), *items = v->get("items"), *words = v->get("words");
	if (version == nullptr || version->number() == nullptr || *version->number() != 1 ||
			items == nullptr || items->array() == nullptr)
		return std::nullopt;
	Save s;
	std::string kind = v->str("kind");
	s.kind = kind == "undone" ? Save::Kind::Undone
			: kind == "reverted" ? Save::Kind::Reverted : Save::Kind::Saved;
	if (time != nullptr && time->number() != nullptr)
		s.time = static_cast<int64_t>(*time->number());
	s.undoes = v->str("undoes");
	s.partial = partial != nullptr && partial->boolean() != nullptr && *partial->boolean();
	s.finished = finished != nullptr && finished->boolean() != nullptr && *finished->boolean();
	if (words != nullptr && words->array() != nullptr)
		for (const json::Value &w : *words->array())
			s.words.push_back({w.str("where"), w.str("before"), w.str("after")});
	for (const json::Value &i : *items->array()) {
		Item item;
		item.kind = i.str("kind") == "setting" ? Item::Kind::Setting : Item::Kind::File;
		item.name = i.str("name");
		item.target = i.str("target");
		if (item.name.empty() || !read_content(i.get("before"), item.before) ||
				!read_content(i.get("after"), item.after))
			return std::nullopt;
		s.items.push_back(std::move(item));
	}
	return s;
}

/* ---- The folder ---- */

History::History(std::string folder, Store store, Limits limits)
		: folder_(std::move(folder)), store_(std::move(store)), limits_(limits) {}

std::vector<Save> History::list() const {
	std::vector<Save> out;
	for (const std::string &id : ids_in(folder_)) {
		Now file = read_file({Item::Kind::File, id, file_of(id), {}, {}});
		if (file.kind != Now::Kind::Present)
			continue;
		if (auto save = from_text(file.content.text)) {
			save->id = id;
			out.push_back(std::move(*save));
		}
	}
	return out;
}

std::string History::new_id() const {
	using namespace std::chrono;
	int64_t ms = duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
	/* After the newest, should the clock have gone back. */
	if (auto ids = ids_in(folder_); !ids.empty()) {
		int64_t newest = 0;
		std::from_chars(ids.front().data(), ids.front().data() + ids.front().size(), newest);
		ms = std::max(ms, newest + 1);
	}
	return std::format("{:015}", ms);
}

void History::prune() const {
	size_t kept = 0;
	uintmax_t bytes = 0;
	for (const std::string &id : ids_in(folder_)) {
		std::error_code ec;
		uintmax_t size = fs::file_size(file_of(id), ec);
		if (!ec)
			bytes += size;
		if (kept > 0 && (kept >= limits_.max_saves || bytes > limits_.max_bytes)) {
			fs::remove(file_of(id), ec);
			bytes = std::max(bytes, limits_.max_bytes + 1);  /* and all older ones */
			continue;
		}
		++kept;
	}
}

bool History::write_current(std::string *error) {
	return private_folder(folder_, error) &&
			write_file_atomic(file_of(current_->id), to_text(*current_), error, 0600);
}

/* ---- A save ---- */

void History::begin(Save::Kind kind, const std::string &undoes) {
	using namespace std::chrono;
	Save s;
	s.kind = kind;
	s.id = new_id();
	s.time = duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
	s.undoes = undoes;
	current_ = std::move(s);
}

bool History::keep(Item::Kind kind, const std::string &name, std::string *error) {
	std::string why;
	auto fail = [&] {
		if (error != nullptr)
			*error = why;
		return false;
	};
	if (!current_) {
		why = "no save is open";
		return fail();
	}
	Item item{kind, name, kind == Item::Kind::File ? resolve_links(name) : name, {}, {}};
	if (std::ranges::any_of(current_->items, [&](const Item &i) {
				return i.kind == kind && i.target == item.target;
			}))
		return true;
	Now now = store_.read(item);
	if (now.kind == Now::Kind::Unreadable) {
		why = item.target + ": " + now.error;
		return fail();
	}
	item.before = now.value();
	current_->items.push_back(std::move(item));
	if (!write_current(&why)) {
		current_->items.pop_back();
		return fail();
	}
	return true;
}

std::string History::finish(std::vector<ChangeItem> words) {
	if (!current_)
		return {};
	current_->finished = true;
	for (Item &i : current_->items) {
		Now now = store_.read(i);
		if (now.kind == Now::Kind::Unreadable)
			current_->finished = false;  /* what it left there isn't known */
		i.after = now.value();
	}
	if (current_->finished)
		std::erase_if(current_->items, [](const Item &i) { return i.before == i.after; });
	current_->words = std::move(words);
	std::string id = current_->id;
	if (current_->items.empty()) {
		std::error_code ec;
		fs::remove(file_of(id), ec);
		id.clear();
	} else {
		/* Failing, the one written before the first change stays. */
		std::string ignored;
		write_current(&ignored);
		prune();
	}
	current_.reset();
	return id;
}

/* ---- Undoing ---- */

bool History::undone(const std::vector<Save> &saves, const std::string &id) {
	return std::ranges::any_of(saves, [&](const Save &s) {
		return s.kind == Save::Kind::Undone && !s.partial && s.undoes == id && s.id > id &&
				!undone(saves, s.id);
	});
}

std::vector<History::Planned> History::plan(const Save &save) const {
	std::vector<Planned> out;
	const std::vector<Save> saves = list();
	for (const Item &item : save.items) {
		Planned p{item, State::Ready, store_.read(item)};
		const std::optional<Content> now = p.now.value();
		/* What the last save since that changed it left there. */
		const Item *later = nullptr;
		for (const Save &s : saves) {
			if (s.id <= save.id)
				break;
			auto it = std::ranges::find_if(s.items, [&](const Item &i) {
				return i.kind == item.kind && i.target == item.target;
			});
			if (it != s.items.end() && s.finished) {
				later = &*it;
				break;
			}
		}
		if (item.kind == Item::Kind::File && resolve_links(item.name) != item.target)
			p.state = State::Moved;
		else if (p.now.kind == Now::Kind::Unreadable)
			p.state = State::Unreadable;
		else if (now == item.before)
			p.state = State::AlreadyBack;
		else if (!save.finished)
			p.state = State::Unknown;
		else if (same_text(now, item.after))
			p.state = State::Ready;
		else if (same_text(now, item.before))
			p.state = State::AlreadyBack;
		else
			p.state = later != nullptr && same_text(now, later->after)
					? State::Later : State::Outside;
		out.push_back(std::move(p));
	}
	return out;
}

History::Result History::undo(const Save &save, const std::vector<Planned> &plan, bool replace) {
	Result r;
	if (current_) {
		r.error = "a save is under way";
		return r;
	}
	begin(Save::Kind::Undone, save.id);
	struct Written {
		const Planned *p;
		std::optional<Content> text;
	};
	std::vector<Written> written;
	bool all = true;
	for (const Planned &p : plan) {
		if (p.state != State::Ready && !(replace && p.conflict())) {
			all = all && p.state == State::AlreadyBack;
			continue;
		}
		/* What's there goes in the history first; and it's what was looked
		 * at (and agreed to), or nothing's written. */
		std::string why;
		if (!keep(p.item.kind, p.item.name, &why)) {
			r.error = why;
			break;
		}
		auto kept = std::ranges::find_if(current_->items, [&](const Item &i) {
			return i.kind == p.item.kind && i.target == p.item.target;
		});
		if (kept == current_->items.end() || kept->before != p.now.value()) {
			r.error = p.item.target + ": it changed just now";
			break;
		}
		std::optional<Content> back = p.item.before;
		/* Permissions someone changed since stay as they are. */
		if (back && p.now.kind == Now::Kind::Present && p.item.after &&
				p.now.content.mode != p.item.after->mode)
			back->mode = p.now.content.mode;
		if (!store_.write(p.item, back, &why)) {
			r.error = why;
			break;
		}
		written.push_back({&p, back});
	}
	if (!r.error.empty()) {
		/* Not half undone: those put back return to how they were, unless
		 * they changed again meanwhile. */
		for (const Written &w : std::views::reverse(written)) {
			std::string why;
			if (!same_text(store_.read(w.p->item).value(), w.text) ||
					!store_.write(w.p->item, w.p->now.value(), &why))
				r.stuck.push_back(w.p->item.name);
		}
		current_->partial = true;
		finish({});
		return r;
	}
	for (const Written &w : written)
		r.done.push_back(w.p->item.name);
	/* In words when all of it is undone: which words go with which file
	 * isn't known. */
	std::vector<ChangeItem> words;
	if (all)
		for (const ChangeItem &w : save.words)
			words.push_back({w.where, w.after, w.before});
	current_->partial = !all;
	r.id = finish(std::move(words));
	r.ok = true;
	return r;
}

}  // namespace wb::history
