#ifndef WB_AGENT_INDICATOR_HPP
#define WB_AGENT_INDICATOR_HPP

/*
 * The agent tools' indicator (doc/agent-tools.md, "The indicator"): drawn
 * by Waybox above everything (but the lock screen), at the bottom right of
 * what panels leave free on every monitor (clear of panels, titlebars and
 * their buttons), so no program can cover or imitate it. It shows the
 * first state that applies:
 * - stopped (the stop key), until the user resumes: clicking it asks to
 *   resume, as the stop key pressed again does;
 * - unavailable, while the hub is down or given up on (clicks go through
 *   it);
 * - captured, for a few seconds after an assistant captured a window
 *   (clicks go through it): which assistant (its binding's label, the
 *   user's own name for it), and the stop key;
 * - otherwise nothing (input, when it comes, adds its own).
 */
#include <memory>
#include <string>
#include <vector>

#include "waybox/geometry.hpp"
#include "waybox/scene_buffer.h"
#include "waybox/style.hpp"

struct wb_server;
struct wlr_scene_tree;

namespace wb {

class AgentIndicator {
public:
	enum class State { Hidden, Stopped, Unavailable, Captured };

	AgentIndicator(struct wb_server *server, const SwitcherStyle &style);
	~AgentIndicator();
	AgentIndicator(const AgentIndicator &) = delete;
	AgentIndicator &operator=(const AgentIndicator &) = delete;

	/* Its state, the stop key's name (in "… to resume"), and for a capture
	 * who made it (shown as plain text; "" for an unbound assistant). */
	void set(State state, const std::string &stop_key, const std::string &who = {});
	State state() const { return state_; }
	/* Monitors added, removed or moved: drawn again where they are. */
	void relayout();
	/* A press at layout (x, y): true if it's the indicator's (only while
	 * stopped). */
	bool hit(double x, double y) const;

	/* Its two lines for a state (the compositor's words). */
	static std::string title_of(State s);
	static std::string hint_of(State s, const std::string &stop_key, const std::string &who = {});

private:
	struct wb_server *server_;
	SwitcherStyle style_;
	State state_ = State::Hidden;
	std::string stop_key_, who_;
	struct wlr_scene_tree *tree_ = nullptr;
	std::vector<std::unique_ptr<SceneCanvas>> canvases_;
	std::vector<Rect> rects_;  /* each canvas's, in layout coordinates */
	void draw();
};

}  // namespace wb

#endif /* WB_AGENT_INDICATOR_HPP */
