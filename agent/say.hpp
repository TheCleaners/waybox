#pragma once

/* A line on the hub's log (its stderr: the session's journal):
 * "waybox-agent-hub: ...". The format is checked when it's compiled
 * (std::format_string), as G_GNUC_PRINTF checked printf's. */

#include <cstdio>
#include <format>
#include <string>
#include <utility>

namespace wb::agent {

template <class... A>
void say(std::format_string<A...> fmt, A &&...args) {
	std::string line = std::format(fmt, std::forward<A>(args)...);
	std::fprintf(stderr, "waybox-agent-hub: %s\n", line.c_str());
}

}  // namespace wb::agent
