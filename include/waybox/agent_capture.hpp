#ifndef WB_AGENT_CAPTURE_HPP
#define WB_AGENT_CAPTURE_HPP

/*
 * The compositor interface's Capture (doc/agent-tools.md, "The hub's own
 * tools: capture and input"): one window drawn by Waybox, as a PNG in a
 * sealed memfd. The window's own contents only: its surface and
 * subsurfaces within its geometry (no frame, no popups), as the window
 * looks now, whether shown, on another desktop or minimized. A surface's
 * buffer transform and viewport crop aren't applied (rare in toplevels).
 */
#include <optional>
#include <string>

#include "waybox/unique_fd.hpp"

struct wb_toplevel;

namespace wb {

struct CaptureImage {
	UniqueFd fd;            /* a sealed memfd, read from 0 */
	int width = 0, height = 0;
	size_t bytes = 0;
};

/* `max_size`: the longer side at most, in pixels (scaled down to fit,
 * never up). Nothing, and why, if it can't be drawn. */
std::optional<CaptureImage> capture_window(struct wb_toplevel *toplevel, unsigned max_size,
		std::string *why);

}  // namespace wb

#endif /* WB_AGENT_CAPTURE_HPP */
