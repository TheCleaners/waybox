/*
 * The agent tools' indicator (agent_indicator.hpp).
 */
#include "waybox/agent_indicator.hpp"

#include <algorithm>

#include "waybox/render.hpp"
#include "waybox/server.h"
#include "waybox/session_lock.h"
#include "waybox/output.h"
#include "waybox/xdg_shell.h"

namespace wb {

namespace {

constexpr int kPadX = 12;
constexpr int kPadY = 6;
constexpr int kMargin = 8;  /* from the monitor's edges */

Color dimmed(Color c, double by) {
	c.a = static_cast<uint8_t>(c.a * by);
	return c;
}

}  // namespace

std::string AgentIndicator::title_of(State s) {
	switch (s) {
	case State::Stopped: return "\xe2\x96\xa0  Assistants stopped";
	case State::Unavailable: return "Assistants unavailable";
	case State::Captured: return "\xe2\x97\x8f  An assistant captured a window";
	case State::Hidden: return {};
	}
	return {};
}

std::string AgentIndicator::hint_of(State s, const std::string &stop_key, const std::string &who) {
	switch (s) {
	case State::Stopped: return "Click or " + stop_key + " to resume";
	case State::Unavailable: return "Agent tools aren't running";
	case State::Captured:
		return (who.empty() ? std::string("An unbound assistant") : who) + " \xc2\xb7 " + stop_key +
				" stops assistants";
	case State::Hidden: return {};
	}
	return {};
}

AgentIndicator::AgentIndicator(struct wb_server *server, const SwitcherStyle &style)
	: server_(server), style_(style) {}

AgentIndicator::~AgentIndicator() {
	canvases_.clear();
	if (tree_ != nullptr)
		wlr_scene_node_destroy(&tree_->node);
}

void AgentIndicator::set(State state, const std::string &stop_key, const std::string &who) {
	if (state == state_ && stop_key == stop_key_ && who == who_)
		return;
	state_ = state;
	stop_key_ = stop_key;
	who_ = who;
	wlr_log(WLR_INFO, "wb-indicator %s", state == State::Stopped ? "stopped"
			: state == State::Unavailable ? "unavailable"
			: state == State::Captured ? "captured" : "hidden");
	draw();
}

void AgentIndicator::relayout() {
	draw();
}

bool AgentIndicator::hit(double x, double y) const {
	/* Only while stopped (a click asks to resume); otherwise clicks go to
	 * what's under it. */
	if (state_ != State::Stopped)
		return false;
	return std::ranges::any_of(rects_, [&](const Rect &r) {
		return x >= r.x && x < r.x + r.width && y >= r.y && y < r.y + r.height;
	});
}

/* On each monitor: the panel's look (the theme's OSD), the title in bold,
 * the hint below it, dimmed; unavailable dimmed as a whole. */
void AgentIndicator::draw() {
	canvases_.clear();
	rects_.clear();
	if (state_ == State::Hidden) {
		if (tree_ != nullptr) {
			wlr_scene_node_destroy(&tree_->node);
			tree_ = nullptr;
		}
		return;
	}
	if (tree_ == nullptr)
		tree_ = wlr_scene_tree_create(&server_->scene->tree);
	wlr_scene_node_raise_to_top(&tree_->node);
	session_lock_keep_on_top(server_);

	FontSpec title = style_.item_text.font;
	title.weight = 700;
	FontSpec small = style_.item_text.font;
	small.size_pt = std::max(7, small.size_pt * 9 / 10);
	std::string t = title_of(state_), h = hint_of(state_, stop_key_, who_);
	TextExtents te = measure_text(t, title), he = measure_text(h, small);
	int w = std::max(te.width, he.width) + 2 * kPadX;
	int ht = te.height + he.height + 2 + 2 * kPadY;
	const StateStyle &normal = style_.item.for_state(WidgetState::Normal);
	double alpha = state_ == State::Unavailable ? 0.7 : 1.0;

	struct wb_output *o;
	wl_list_for_each(o, &server_->outputs, link) {
		if (!o->wlr_output->enabled)
			continue;
		/* The bottom right of what panels leave free: clear of them, and of
		 * titlebars and their buttons (still above every window). */
		struct wlr_box box = output_usable_area(server_, o->wlr_output);
		if (box.width <= 0 || box.height <= 0)
			continue;
		float scale = o->wlr_output->scale > 0 ? o->wlr_output->scale : 1.0f;
		auto canvas = std::make_unique<SceneCanvas>(tree_, w, ht, scale);
		Rect r{box.x + box.width - w - kMargin, box.y + box.height - ht - kMargin, w, ht};
		canvas->set_position(r.x, r.y);
		cairo_t *cr = canvas->cr();
		paint_panel(cr, w, ht, style_.panel);
		paint_text(cr, kPadX, kPadY, t, dimmed(normal.fg, alpha), title);
		paint_text(cr, kPadX, kPadY + te.height + 2, h, dimmed(normal.fg, 0.7 * alpha), small);
		canvas->commit();
		wlr_scene_buffer_set_opacity(canvas->node(), 1.0f);  /* (never see-through: it's trusted) */
		canvases_.push_back(std::move(canvas));
		rects_.push_back(r);
	}
}

}  // namespace wb
