#ifndef WB_CONFIG_HISTORY_HPP
#define WB_CONFIG_HISTORY_HPP

/*
 * wbconf's saves, kept so each can be undone (#243). A save is one private
 * file (0600, in a 0700 folder): the files it changed as they were before
 * and after it, and what changed, in words. It's written before the first
 * file is, so a save cut short can be undone too.
 *
 * Undoing never overwrites what it didn't expect: a file that's no longer
 * as the save left it is named (changed by a later save, or outside
 * wbconf) and left alone unless asked for, and looked at again right
 * before it's written. If one can't be written, those already put back
 * return to how they were. An undo is a save of its own, so it can be
 * undone.
 *
 * No GTK here (test/config_history_test.cpp); what isn't a file (GSettings
 * keys) goes through the Store the caller gives.
 */
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <utility>
#include <vector>

#include "waybox/change_list.hpp"

namespace wb::history {

/* What a file held, and its permissions. */
struct Content {
	std::string text;
	mode_t mode = 0644;
	bool operator==(const Content &) const = default;
};

/* A file as it is now. Unreadable (no permission, a folder, a FIFO) is
 * never taken for missing: undoing a file that was "missing" removes it. */
struct Now {
	enum class Kind { Missing, Present, Unreadable } kind = Kind::Missing;
	Content content;    /* Present */
	std::string error;  /* Unreadable */

	/* Its content, or nullopt when it isn't there. */
	std::optional<Content> value() const {
		return kind == Kind::Present ? std::optional(content) : std::nullopt;
	}
};

/* Something a save changed. */
struct Item {
	enum class Kind { File, Setting } kind = Kind::File;
	std::string name;    /* File: its path as wbconf knows it; Setting: the store's name */
	std::string target;  /* File: where `name` led (a symlink's target), what's written */
	std::optional<Content> before, after;  /* nullopt: wasn't there */
};

struct Save {
	/* Reverted: monitor settings no one confirmed, put back. */
	enum class Kind { Saved, Undone, Reverted } kind = Kind::Saved;
	std::string id;        /* sorts by age */
	int64_t time = 0;      /* seconds since 1970 */
	std::string undoes;    /* Undone: the save's id */
	bool partial = false;  /* Undone: only some of its items */
	bool finished = false; /* false: cut short, so `after` isn't known */
	std::vector<ChangeItem> words;
	std::vector<Item> items;
};

/* Reading and writing an item: files by default. */
struct Store {
	std::function<Now(const Item &)> read;
	/* nullopt: removed. False with why. */
	std::function<bool(const Item &, const std::optional<Content> &, std::string *)> write;
};
Store file_store();

/* Where `path` leads, links followed one by one: to the file, or to where
 * a dangling link says one would be. A loop: `path` itself. */
std::string resolve_links(const std::string &path);

/* The saves kept: at most `max_saves` and `max_bytes` in all, the oldest
 * going first; the newest always stays. */
struct Limits {
	size_t max_saves = 50;
	uintmax_t max_bytes = 32u << 20;
};

class History {
public:
	explicit History(std::string folder, Store store = file_store(), Limits limits = {});

	/* Every save kept, the newest first; a file that isn't one is skipped. */
	std::vector<Save> list() const;

	/* ---- A save ---- */
	void begin(Save::Kind kind = Save::Kind::Saved, const std::string &undoes = "");
	bool open() const { return current_.has_value(); }
	/* Called before an item is written (or removed): what it holds goes in
	 * the history first. An item already kept in this save isn't again.
	 * False with why: it couldn't be read or kept. */
	bool keep(Item::Kind kind, const std::string &name, std::string *error);
	/* The save is done: what each item holds now, and what changed, in
	 * words. An item that didn't change isn't listed; a save that changed
	 * nothing isn't kept. Its id ("" if none was kept). */
	std::string finish(std::vector<ChangeItem> words);

	/* ---- Undoing ---- */
	enum class State {
		Ready,       /* as the save left it */
		AlreadyBack, /* as it was before the save: nothing to do */
		Later,       /* a later save changed it */
		Outside,     /* changed outside wbconf since */
		Moved,       /* its symlink leads elsewhere now */
		Unknown,     /* the save was cut short: can't tell */
		Unreadable,
	};
	struct Planned {
		Item item;
		State state = State::Ready;
		Now now;  /* as looked at */
		bool conflict() const {
			return state == State::Later || state == State::Outside || state == State::Unknown;
		}
		/* Can't be undone, whatever's chosen. */
		bool blocked() const { return state == State::Moved || state == State::Unreadable; }
	};
	std::vector<Planned> plan(const Save &save) const;

	struct Result {
		bool ok = false;
		std::string error;               /* why not */
		std::string id;                  /* the undo, as a save */
		std::vector<std::string> done;   /* put back */
		/* After a failure: put back and not returned to how they were (a
		 * second failure). The undo is then kept with just these. */
		std::vector<std::string> stuck;
	};
	/* `plan`'s ready items put back, with `replace` those in conflict too;
	 * `words` as list() gave them. Stops at the first that fails, with
	 * nothing changed (see Result::stuck). */
	Result undo(const Save &save, const std::vector<Planned> &plan, bool replace);

	/* A save undone, all of it (by an undo not itself undone). */
	static bool undone(const std::vector<Save> &saves, const std::string &id);

	const std::string &folder() const { return folder_; }

private:
	bool write_current(std::string *error);
	std::string file_of(const std::string &id) const { return folder_ + "/" + id + ".json"; }
	std::string new_id() const;
	void prune() const;

	std::string folder_;
	Store store_;
	Limits limits_;
	std::optional<Save> current_;
};

/* A save as its file has it, and read back (nullopt: not one). */
std::string to_text(const Save &save);
std::optional<Save> from_text(std::string_view text);

}  // namespace wb::history

#endif /* WB_CONFIG_HISTORY_HPP */
