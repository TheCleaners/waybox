#include "wb_test.hpp"

#include "../agent/line_diff.hpp"

#include <string>

using wb::agent::line_diff;

WB_TEST(line_diff_nothing_changed) {
	auto d = line_diff("a\nb\n", "a\nb\n", "rc.xml");
	WB_CHECK(d.text.empty() && d.added == 0 && d.removed == 0);
}

WB_TEST(line_diff_one_line_changed) {
	std::string before, after;
	for (int i = 1; i <= 20; ++i) {
		before += "line " + std::to_string(i) + "\n";
		after += (i == 10 ? std::string("ten") : "line " + std::to_string(i)) + "\n";
	}
	auto d = line_diff(before, after, "rc.xml");
	WB_CHECK(d.added == 1 && d.removed == 1 && !d.whole);
	WB_CHECK(d.text ==
			"--- rc.xml\n+++ rc.xml (as it would be written)\n"
			"@@ -7,7 +7,7 @@\n"
			" line 7\n line 8\n line 9\n-line 10\n+ten\n line 11\n line 12\n line 13\n");
}

WB_TEST(line_diff_hunks_apart_and_together) {
	std::string before, far, near;
	for (int i = 1; i <= 30; ++i) {
		before += std::to_string(i) + "\n";
		far += (i == 2 || i == 25 ? "x" : std::to_string(i)) + "\n";
		near += (i == 10 || i == 15 ? "x" : std::to_string(i)) + "\n";
	}
	auto f = line_diff(before, far, "f");
	/* Changes far apart: a hunk each, the first clipped at the start. */
	WB_CHECK(f.text.find("@@ -1,5 +1,5 @@\n") != std::string::npos);
	WB_CHECK(f.text.find("@@ -22,7 +22,7 @@\n") != std::string::npos);
	/* Closer than twice the context: one hunk. */
	auto n = line_diff(before, near, "n");
	WB_CHECK(n.text.find("@@ -7,12 +7,12 @@\n") != std::string::npos);
	WB_CHECK(n.text.find("\n@@", n.text.find("@@ -7")) == std::string::npos);
	/* The bound: six same lines between keep one hunk, seven make two. */
	auto hunks = [&](int second) {
		std::string after;
		for (int i = 1; i <= 30; ++i)
			after += (i == 10 || i == second ? "x" : std::to_string(i)) + "\n";
		std::string t = line_diff(before, after, "b").text;
		size_t count = 0;
		for (size_t at = t.find("\n@@"); at != std::string::npos; at = t.find("\n@@", at + 1))
			++count;
		return count;
	};
	WB_CHECK(hunks(17) == 1 && hunks(18) == 2);
}

WB_TEST(line_diff_added_and_removed) {
	auto added = line_diff("a\nb\n", "a\nnew\nb\n", "f");
	WB_CHECK(added.added == 1 && added.removed == 0);
	WB_CHECK(added.text.find("@@ -1,2 +1,3 @@\n a\n+new\n b\n") != std::string::npos);
	/* A new file: every line added, from line 0 of nothing. */
	auto fresh = line_diff("", "x\ny\n", "f");
	WB_CHECK(fresh.added == 2 && fresh.text.find("@@ -0,0 +1,2 @@\n+x\n+y\n") != std::string::npos);
	auto gone = line_diff("x\ny\n", "", "f");
	WB_CHECK(gone.removed == 2 && gone.text.find("@@ -1,2 +0,0 @@\n-x\n-y\n") != std::string::npos);
}

WB_TEST(line_diff_escapes_and_last_newline) {
	/* Control characters shown, not acted on (a carriage return could
	 * hide what's before it); tabs kept. */
	auto d = line_diff("a\n", "a\tb\x1b[2K\r\n", "f");
	WB_CHECK(d.text.find("+a\tb\\u001b[2K\\u000d\n") != std::string::npos);
	auto nl = line_diff("a\nb", "a\nb\n", "f");
	WB_CHECK(!nl.text.empty() && nl.text.find("only a newline at the very end") != std::string::npos);
}

WB_TEST(line_diff_too_different_shown_whole) {
	/* Past the bound: every old line removed, every new one added, still
	 * correct. */
	std::string before, after;
	for (int i = 0; i < 3000; ++i) {
		before += "a" + std::to_string(i) + "\n";
		after += "b" + std::to_string(i) + "\n";
	}
	auto d = line_diff(before, after, "f");
	WB_CHECK(d.whole && d.removed == 3000 && d.added == 3000);
}
