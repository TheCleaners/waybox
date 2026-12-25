#ifndef WB_LIST_EDIT_HPP
#define WB_LIST_EDIT_HPP

/*
 * A list in a text (JSONC's and TOML's arrays, TOML's inline tables) given
 * other items, keeping what's written around them. An item kept keeps its
 * text and the comments on its line and above it; one changed is replaced
 * where it is; a new one is laid out as the last one was; one that's gone
 * takes its line along, but the comments above it stay. Pure; unit-tested
 * through the documents.
 */
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace wb::lists {

struct Span {
	size_t start = 0, end = 0;
};

struct Wanted {
	std::optional<size_t> from;  /* the old item it is, or takes the place of */
	std::string text;            /* as written; unused for one kept */
	bool kept = false;
};

struct Style {
	char comment = '#';          /* '#', or '/' for // and slash-star */
	std::string eol = "\n";
	std::string unit = "    ";   /* of indentation */
};

/* The first line break's kind: "\r\n" or "\n". */
std::string eol_of(std::string_view text);
/* `s` with each "\n" as `eol`. */
std::string with_eol(const std::string &s, const std::string &eol);

/* Which old item each new one is: an equal one, in any order; when there
 * are as many as before, one changed takes the place of the one there. */
template <typename T, typename Same>
std::vector<Wanted> match(const std::vector<T> &was, const std::vector<T> &now, Same same) {
	std::vector<Wanted> out(now.size());
	std::vector<bool> used(was.size(), false);
	auto take = [&](size_t j, size_t k) {
		out[j].from = k;
		out[j].kept = used[k] = true;
	};
	/* (Where it was first: of two equal ones, each keeps its own.) */
	for (size_t j = 0; j < now.size() && j < was.size(); ++j)
		if (same(was[j], now[j]))
			take(j, j);
	for (size_t j = 0; j < now.size(); ++j)
		for (size_t k = 0; k < was.size() && !out[j].from; ++k)
			if (!used[k] && same(was[k], now[j]))
				take(j, k);
	if (was.size() == now.size())
		for (size_t j = 0; j < now.size(); ++j)
			if (!out[j].from && !used[j]) {
				out[j].from = j;
				used[j] = true;
			}
	return out;
}

/* The new text of the list in t[open, close], its brackets included. */
std::string rewrite(std::string_view t, size_t open, size_t close,
		const std::vector<Span> &items, const std::vector<Wanted> &wanted, const Style &style);

}  // namespace wb::lists

#endif
