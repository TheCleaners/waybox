#ifndef WB_AGENT_LINE_DIFF_HPP
#define WB_AGENT_LINE_DIFF_HPP

/*
 * A file's change as a question shows it (doc/agent-tools.md, "A file
 * replaced is shown as the change"): a unified diff by lines, three lines
 * of context, each line's control characters escaped (\u00XX; tabs kept),
 * so what's shown is what's there. Pure; unit-tested.
 */
#include <cstddef>
#include <string>
#include <string_view>

namespace wb::agent {

struct LineDiff {
	std::string text;  /* "--- NAME" … hunks; "" when nothing differs */
	size_t added = 0, removed = 0;  /* lines */
	/* Too different to work out line by line within the bound: shown as
	 * every old line removed and every new one added. */
	bool whole = false;
};

/* `before` → `after`, named `name` in the header. Texts that differ only
 * in a last newline say so in `text`. */
LineDiff line_diff(std::string_view before, std::string_view after, std::string_view name);

}  // namespace wb::agent

#endif /* WB_AGENT_LINE_DIFF_HPP */
