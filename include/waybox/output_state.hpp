#pragma once

/* A wlr_output_state that finishes itself (wlr_output_state_finish): one
 * per test or commit, however the code leaves.
 *
 *   wb::OutputState state;
 *   wlr_output_state_set_enabled(state.get(), true);
 *   if (!wlr_output_commit_state(output, state.get()))
 *       return false;  // finished here too */

#include "waybox/wlroots.hpp"

namespace wb {

class OutputState {
public:
	OutputState() { wlr_output_state_init(&state_); }
	~OutputState() { wlr_output_state_finish(&state_); }
	OutputState(const OutputState &) = delete;
	OutputState &operator=(const OutputState &) = delete;

	struct wlr_output_state *get() { return &state_; }
	struct wlr_output_state *operator->() { return &state_; }

private:
	struct wlr_output_state state_;
};

}  // namespace wb
