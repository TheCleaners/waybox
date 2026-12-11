/*
 * A file's change, by lines (line_diff.hpp).
 */
#include "line_diff.hpp"

#include <algorithm>
#include <format>
#include <vector>

namespace wb::agent {

namespace {

/* Myers' work (edit distance × the lines between) past which the change
 * is shown whole: a bound on time and memory whatever the files. */
constexpr size_t kMaxWork = 1'000'000;
constexpr size_t kContext = 3;

std::vector<std::string_view> lines_of(std::string_view text) {
	std::vector<std::string_view> out;
	size_t at = 0;
	while (at < text.size()) {
		size_t nl = text.find('\n', at);
		if (nl == std::string_view::npos) {
			out.push_back(text.substr(at));
			break;
		}
		out.push_back(text.substr(at, nl - at));
		at = nl + 1;
	}
	return out;
}

std::string escaped(std::string_view line) {
	std::string out;
	out.reserve(line.size());
	for (unsigned char c : line) {
		if ((c < 0x20 && c != '\t') || c == 0x7f)
			out += std::format("\\u{:04x}", static_cast<unsigned>(c));
		else
			out += static_cast<char>(c);
	}
	return out;
}

enum class Op { Same, Del, Add };

struct Step {
	Op op;
	size_t a, b;  /* the line's index in before (Same, Del) and after (Same, Add) */
};

/* The shortest edit script between a[0..n) and b[0..m) (Myers 1986), or
 * nothing if it would take more than kMaxWork. */
bool myers(const std::vector<std::string_view> &a, size_t a0, size_t n,
		const std::vector<std::string_view> &b, size_t b0, size_t m, std::vector<Step> &out) {
	const long N = static_cast<long>(n), M = static_cast<long>(m), MAX = N + M;
	if (MAX == 0)
		return true;
	const size_t width = static_cast<size_t>(2 * MAX + 1);
	std::vector<long> v(width, 0);
	std::vector<std::vector<long>> trace;
	auto at = [&](std::vector<long> &vec, long k) -> long & { return vec[static_cast<size_t>(k + MAX)]; };
	long found = -1;
	for (long d = 0; d <= MAX; ++d) {
		if (static_cast<size_t>(d + 1) * width > kMaxWork)
			return false;
		trace.push_back(v);
		for (long k = -d; k <= d; k += 2) {
			long x = (k == -d || (k != d && at(v, k - 1) < at(v, k + 1))) ? at(v, k + 1) : at(v, k - 1) + 1;
			long y = x - k;
			while (x < N && y < M && a[a0 + static_cast<size_t>(x)] == b[b0 + static_cast<size_t>(y)]) {
				++x;
				++y;
			}
			at(v, k) = x;
			if (x >= N && y >= M) {
				found = d;
				break;
			}
		}
		if (found >= 0)
			break;
	}
	std::vector<Step> rev;
	long x = N, y = M;
	for (long d = found; d >= 0; --d) {
		std::vector<long> &vd = trace[static_cast<size_t>(d)];
		long k = x - y;
		long prev_k = (k == -d || (k != d && at(vd, k - 1) < at(vd, k + 1))) ? k + 1 : k - 1;
		long prev_x = at(vd, prev_k), prev_y = prev_x - prev_k;
		while (x > prev_x && y > prev_y) {
			--x;
			--y;
			rev.push_back({Op::Same, a0 + static_cast<size_t>(x), b0 + static_cast<size_t>(y)});
		}
		if (d > 0) {
			if (x == prev_x)
				rev.push_back({Op::Add, a0 + static_cast<size_t>(x), b0 + static_cast<size_t>(prev_y)});
			else
				rev.push_back({Op::Del, a0 + static_cast<size_t>(prev_x), b0 + static_cast<size_t>(y)});
		}
		x = prev_x;
		y = prev_y;
	}
	out.insert(out.end(), rev.rbegin(), rev.rend());
	return true;
}

}  // namespace

LineDiff line_diff(std::string_view before, std::string_view after, std::string_view name) {
	LineDiff r;
	if (before == after)
		return r;
	std::vector<std::string_view> a = lines_of(before), b = lines_of(after);
	if (a == b) {
		r.text = std::format("--- {0}\n+++ {0} (as it would be written)\n"
				"(the same lines: only a newline at the very end differs)\n", escaped(name));
		return r;
	}
	/* What's the same at the start and the end: not worked out again. */
	size_t pre = 0;
	while (pre < a.size() && pre < b.size() && a[pre] == b[pre])
		++pre;
	size_t post = 0;
	while (post < a.size() - pre && post < b.size() - pre &&
			a[a.size() - 1 - post] == b[b.size() - 1 - post])
		++post;
	std::vector<Step> steps;
	for (size_t i = 0; i < pre; ++i)
		steps.push_back({Op::Same, i, i});
	std::vector<Step> middle;
	if (!myers(a, pre, a.size() - pre - post, b, pre, b.size() - pre - post, middle)) {
		r.whole = true;
		middle.clear();
		for (size_t i = pre; i < a.size() - post; ++i)
			middle.push_back({Op::Del, i, pre});
		for (size_t j = pre; j < b.size() - post; ++j)
			middle.push_back({Op::Add, a.size() - post, j});
	}
	steps.insert(steps.end(), middle.begin(), middle.end());
	for (size_t i = 0; i < post; ++i)
		steps.push_back({Op::Same, a.size() - post + i, b.size() - post + i});

	r.text = std::format("--- {0}\n+++ {0} (as it would be written)\n", escaped(name));
	/* Hunks: each change with its context, changes closer than twice the
	 * context in one. */
	std::vector<size_t> changes;
	for (size_t i = 0; i < steps.size(); ++i)
		if (steps[i].op != Op::Same)
			changes.push_back(i);
	size_t ci = 0;
	while (ci < changes.size()) {
		size_t first = changes[ci], last = first;
		while (ci + 1 < changes.size() && changes[ci + 1] - last <= 2 * kContext + 1)
			last = changes[++ci];
		++ci;
		size_t from = first > kContext ? first - kContext : 0;
		size_t to = std::min(steps.size(), last + kContext + 1);
		/* Where the hunk starts in each file: lines before it. */
		size_t a_pos = 0, b_pos = 0;
		for (size_t i = 0; i < from; ++i) {
			if (steps[i].op != Op::Add)
				++a_pos;
			if (steps[i].op != Op::Del)
				++b_pos;
		}
		size_t a_len = 0, b_len = 0;
		std::string body;
		for (size_t i = from; i < to; ++i) {
			const Step &s = steps[i];
			if (s.op == Op::Same) {
				body += " " + escaped(a[s.a]) + "\n";
				++a_len;
				++b_len;
			} else if (s.op == Op::Del) {
				body += "-" + escaped(a[s.a]) + "\n";
				++a_len;
				++r.removed;
			} else {
				body += "+" + escaped(b[s.b]) + "\n";
				++b_len;
				++r.added;
			}
		}
		r.text += std::format("@@ -{},{} +{},{} @@\n", a_len ? a_pos + 1 : a_pos, a_len,
				b_len ? b_pos + 1 : b_pos, b_len);
		r.text += body;
	}
	return r;
}

}  // namespace wb::agent
