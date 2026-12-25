#include "waybox/list_edit.hpp"

#include "waybox/contains.hpp"

namespace wb::lists {

namespace {

bool blank(char c) {
	return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

/* Past the comment at `p`; a line comment's line break isn't part of it. */
size_t comment_end(std::string_view t, size_t p, char style) {
	if (style == '/' && p + 1 < t.size() && t[p + 1] == '*') {
		size_t e = t.find("*/", p + 2);
		return e == std::string_view::npos ? t.size() : e + 2;
	}
	size_t nl = t.find('\n', p);
	if (nl == std::string_view::npos)
		return t.size();
	return nl > p && t[nl - 1] == '\r' ? nl - 1 : nl;
}

/* Past blanks and comments. */
size_t skip(std::string_view t, size_t p, char style) {
	while (p < t.size()) {
		if (blank(t[p]))
			++p;
		else if (t[p] == style)
			p = comment_end(t, p, style);
		else
			break;
	}
	return p;
}

/* Between two items there are only blanks and comments. */
bool has_comment(std::string_view gap, char style) {
	return wb::contains(gap, style);
}

bool has_newline(std::string_view gap) {
	return wb::contains(gap, '\n');
}

/* Only spaces: where an item is on its line, not part of it. */
bool plain(std::string_view gap, char style) {
	return !has_comment(gap, style) && !has_newline(gap);
}

/* What follows `gap` would be in its last comment. */
bool in_line_comment(std::string_view gap, char style) {
	size_t p = 0;
	while (p < gap.size()) {
		if (gap[p] != style) {
			++p;
			continue;
		}
		bool line = style != '/' || gap.substr(p, 2) != "/*";
		p = comment_end(gap, p, style);
		if (line && p >= gap.size())
			return true;
	}
	return false;
}

/* A gap's comments, without the blanks after the last. */
std::string comments_of(std::string_view gap, char style) {
	if (!has_comment(gap, style))
		return "";
	size_t end = 0;
	for (size_t p = 0; p < gap.size();) {
		if (gap[p] == style)
			end = p = comment_end(gap, p, style);
		else
			++p;
	}
	return std::string(gap.substr(0, end));
}

bool starts_with_newline(std::string_view gap) {
	size_t p = gap.find_first_not_of(" \t\r");
	return p != std::string_view::npos && gap[p] == '\n';
}

/* The spaces the line of `at` starts with. */
std::string line_indent(std::string_view t, size_t at) {
	size_t ls = at;
	while (ls > 0 && t[ls - 1] != '\n')
		--ls;
	size_t e = ls;
	while (e < t.size() && (t[e] == ' ' || t[e] == '\t'))
		++e;
	return std::string(t.substr(ls, e - ls));
}

struct Piece {
	std::string before;  /* from the last one (its comma, its line's comment) */
	std::string text;
	std::string pre;     /* between it and its comma */
	std::string post;    /* after that, to the end of the line: a comment */
	bool used = false;
};

}  // namespace

std::string eol_of(std::string_view text) {
	size_t nl = text.find('\n');
	return nl != std::string_view::npos && nl > 0 && text[nl - 1] == '\r' ? "\r\n" : "\n";
}

std::string with_eol(const std::string &s, const std::string &eol) {
	if (eol == "\n")
		return s;
	std::string out;
	for (char c : s) {
		if (c == '\n')
			out += eol;
		else
			out += c;
	}
	return out;
}

std::string rewrite(std::string_view t, size_t open, size_t close,
		const std::vector<Span> &items, const std::vector<Wanted> &wanted, const Style &style) {
	char cs = style.comment;
	std::vector<Piece> old;
	size_t pos = open + 1;
	bool trailing = false;
	for (const Span &it : items) {
		Piece p;
		p.before = t.substr(pos, it.start - pos);
		p.text = t.substr(it.start, it.end - it.start);
		size_t after = it.end;
		size_t comma = skip(t, it.end, cs);
		trailing = comma < close && t[comma] == ',';
		if (trailing) {
			p.pre = t.substr(it.end, comma - it.end);
			after = comma + 1;
		}
		/* The rest of its line, if nothing else is on it. */
		size_t q = after;
		while (q < close && t[q] != '\n' && t[q] != '\r' && (blank(t[q]) || t[q] == cs))
			q = t[q] == cs ? comment_end(t, q, cs) : q + 1;
		std::string_view rest = t.substr(after, q - after);
		if (q < close && (t[q] == '\n' || t[q] == '\r') && !has_newline(rest))
			p.post = rest;
		pos = after + p.post.size();
		old.push_back(std::move(p));
	}
	std::string tail(t.substr(pos, close - pos));
	/* A comment beside the opening bracket is the list's. */
	std::string head;
	std::string &first = old.empty() ? tail : old[0].before;
	size_t nl = 0;  /* (the line's end; past it if a comment goes on below) */
	while (nl < first.size() && first[nl] != '\r' && first[nl] != '\n')
		nl = first[nl] == cs ? comment_end(first, nl, cs) : nl + 1;
	std::string_view line = std::string_view(first).substr(0, nl);
	if (nl < first.size() && has_comment(line, cs) && !has_newline(line)) {
		head = std::string(line);
		first.erase(0, nl);
	}

	/* How a new item is laid out: as the last one, or in an empty list on
	 * several lines, a line of its own. */
	const std::string first_gap = !old.empty() && plain(old[0].before, cs) ? old[0].before : "";
	const std::string next_gap = old.size() > 1 && plain(old[1].before, cs) ? old[1].before : " ";
	bool own_lines = has_newline(old.empty() ? tail : old.back().before);
	std::string indent = line_indent(t, open) + style.unit;
	for (const Piece &p : old)
		if (size_t b = p.before.rfind('\n'); b != std::string::npos &&
				!has_comment(std::string_view(p.before).substr(b), cs))
			indent = p.before.substr(b + 1);

	for (const Wanted &w : wanted)
		if (w.from)
			old[*w.from].used = true;
	/* `b` after `a`, on another line if it would be in a's comment. */
	auto join = [&](const std::string &a, const std::string &b, const std::string &in) {
		bool apart = in_line_comment(a, cs) && !starts_with_newline(b);
		return a + (apart ? style.eol + in : "") + b;
	};
	std::string pending;  /* the comments of items gone */
	for (size_t k = 0; k < old.size(); ++k) {
		Piece &p = old[k];
		if (p.used) {
			p.before = join(pending, p.before, indent);
			pending.clear();
			continue;
		}
		bool alone = has_newline(p.before) &&
				starts_with_newline(k + 1 < old.size() ? old[k + 1].before : tail);
		std::string own[] = {comments_of(p.before, cs), alone ? "" : comments_of(p.pre, cs),
				alone ? "" : comments_of(p.post, cs)};
		for (const std::string &c : own)
			if (!c.empty())
				pending = join(pending, c, indent);
	}

	std::string out(1, t[open]);
	out += head;
	std::string gap = head;
	auto add_gap = [&](const std::string &b, const std::string &in) {
		out += join(gap, b, in).substr(gap.size());
	};
	for (size_t j = 0; j < wanted.size(); ++j) {
		const Wanted &w = wanted[j];
		Piece p;
		if (w.from)
			p = old[*w.from];
		else if (own_lines)
			p.before = style.eol + indent;
		if (!w.kept)
			p.text = w.text;
		if (plain(p.before, cs))
			p.before = j == 0 ? first_gap : next_gap;
		add_gap(p.before, indent);
		out += p.text + p.pre + (trailing || j + 1 < wanted.size() ? "," : "") + p.post;
		gap = p.pre + p.post;
	}
	std::string rest = join(pending, tail, line_indent(t, open));
	if (wanted.empty() && !has_comment(head + rest, cs))
		return std::string(1, t[open]) + t[close];
	add_gap(rest, line_indent(t, open));
	return out + t[close];
}

}  // namespace wb::lists
