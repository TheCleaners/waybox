#ifndef WB_ASK_CARD_HPP
#define WB_ASK_CARD_HPP

/*
 * A consent question (the compositor interface's Ask), drawn by Waybox
 * above everything, in the on-screen displays' style, in the middle of the
 * monitor under the pointer: what an assistant asks to do, who asks (the
 * user's facts plainly, the agent's claims set apart), the arguments in
 * monospace (cut visibly, or all of them with Show All), and the answers,
 * Deny first. A provider's card has its tools as rows, and under Show All
 * every word assistants get of them. Its logic is AskModel's (ask_model.hpp): this draws it and
 * maps clicks to its buttons.
 *
 * Answered, it stays up briefly with the outcome in place of its buttons
 * (a check mark when allowed), takes no input, and fades: then `done`.
 *
 * Only physical input reaches it (seat.cpp, cursor.cpp drop virtual
 * keyboards and pointers while it's up), and only after InputPause, which
 * starts when its monitor has shown a frame with it (and again after it
 * changed other than by the user's own doing, or its monitor was off); the
 * buttons are drawn dimmed until then.
 */
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "waybox/ask_model.hpp"
#include "waybox/cairo_surface.hpp"
#include "waybox/geometry.hpp"
#include "waybox/listener.hpp"
#include "waybox/scene_buffer.h"
#include "waybox/style.hpp"

struct wb_server;
struct wlr_output;
struct wlr_output_event_present;
struct wlr_scene_tree;
struct wl_event_source;

namespace wb {

class AskCard {
public:
	AskCard(struct wb_server *server, const SwitcherStyle &style, AskModel model);
	~AskCard();
	AskCard(const AskCard &) = delete;
	AskCard &operator=(const AskCard &) = delete;

	uint32_t id() const { return model_.question().id; }
	bool confirm() const { return model_.question().confirm; }
	bool local() const { return model_.question().local; }
	const std::string &kind() const { return model_.question().kind; }
	const AskQuestion &question() const { return model_.question(); }
	/* A key, by its xkb name ("Return", "Left"…), pressed at `time_msec`
	 * (the event's). */
	AskModel::Answer on_key(const std::string &name, uint32_t time_msec);
	/* The wheel over the card: a provider's tools scrolled; true if taken. */
	bool on_scroll(double x, double y, double delta);
	/* Whether (x, y), in layout coordinates, is on the card. */
	bool contains(double x, double y) const;
	/* Whether it has the keyboard (its focused button drawn so); a click
	 * elsewhere or a shortcut gives it back to the desktop. */
	void set_has_keys(bool on);
	bool has_keys() const { return has_keys_; }
	void on_motion(double x, double y);
	/* A press at layout (x, y), made at `time_msec` (the event's): a
	 * button's answer; elsewhere, nothing (a stray click doesn't decide). */
	AskModel::Answer on_press(double x, double y, uint32_t time_msec);
	/* `output` committed a frame of the scene as it is. */
	void on_frame(struct wlr_output *output);
	/* Its monitor is gone, or isn't where it was: it's to be shown anew. */
	bool misplaced() const;
	/* How many more questions wait behind this one. */
	void set_waiting(size_t n);
	/* Its question, to wait again (held back while the user is busy). */
	AskModel take_model() { return std::move(model_); }
	/* Answered: the outcome shown for `hold_ms`, then a fade, then `done`
	 * (called from the event loop, the card free to be destroyed). */
	void acknowledge(const AskModel::Answer &a, double hold_ms, std::function<void()> done);
	/* Above everything again (the lock's surfaces aside). */
	void raise();
	bool acknowledged() const { return !ack_.text.empty(); }

private:
	void layout();
	void render();
	/* Changed, or its monitor off: no answer until it's seen anew. */
	void unseen();
	void on_present(const struct wlr_output_event_present *event);
	void on_pause_timer();
	double input_time(uint32_t time_msec) const;
	int button_at(double x, double y) const;
	int paint_head(cairo_t *cr, int w) const;
	/* A provider's card (its fields given): icon and title, its facts, its
	 * tools as rows (scrolled, unfolding), its note. Measured or drawn as
	 * paint_head is; the click areas kept. The bottom's y. */
	int paint_provider(cairo_t *cr, int w);
	CairoSurface provider_icon_;
	Rect program_hit_{0, 0, 0, 0}, above_hit_{0, 0, 0, 0}, below_hit_{0, 0, 0, 0};
	std::vector<std::pair<size_t, Rect>> tool_hits_;  /* each shown row's header */
	int count_y_ = 0;  /* the line above the tools: how many, and Show all */
	size_t tools_shown_ = 0;  /* rows whose header is in view */
	int list_h_ = 0;  /* the tools' well's height, as measured */
	int content_h_ = 0;  /* all its rows' height */
	int scroll_px_ = 0;  /* how far down them it shows */
	bool follow_selection_ = false;  /* (the keys moved it: kept in view) */
	std::vector<std::pair<int, int>> row_spans_;  /* each row's top and bottom, in the list */
	void scroll_list(int by);
	/* The well's rows from the scroll on, as many as it shows; `more`: how
	 * many are left below. */
	std::vector<std::string> well_rows(int w, size_t *more);
	/* The full view's text as rows, wrapped as far as asked for: it may be
	 * long (all that assistants get of a provider), and is wrapped once. */
	struct {
		int w = -1;
		std::vector<std::string> lines, rows;
		size_t next = 0;  /* the first line not wrapped yet */
	} full_;
	void wrap_full(int w, size_t rows);
	/* The folded one's, wrapped once too. */
	struct {
		int w = -1;
		std::vector<std::string> rows;
	} summary_;

	struct wb_server *server_;
	SwitcherStyle style_;
	AskModel model_;
	struct wlr_scene_tree *tree_ = nullptr;
	std::unique_ptr<SceneCanvas> canvas_;
	struct wl_event_source *pause_timer_ = nullptr;
	struct wlr_output *monitor_ = nullptr;  /* the one it's on; null once gone */
	Listener present_, commit_, monitor_gone_;
	std::optional<uint32_t> shown_in_;  /* the first commit with it as it is, until shown */
	bool pause_over_ = false;  /* the buttons live, */
	bool settled_ = false;     /* and input waited for since (AskModel::input_time) */
	Rect rect_{0, 0, 0, 0};
	struct wlr_box output_{0, 0, 1920, 1080};
	float scale_ = 1.0f;
	std::vector<Rect> buttons_;  /* card-local, AskModel's order (Show All: a link in the well) */
	int well_y_ = 0, well_h_ = 0, footer_y_ = 0;
	int hover_ = -1;
	bool has_keys_ = true;
	int lead_x_ = 0, lead_y_ = 0;  /* the lasting no's lead ("Keep denying:") */
	size_t waiting_ = 0;
	bool waiting_row_ = false;  /* it has a row for them (once there were any) */
	AskModel::Outcome ack_;
	std::function<void()> done_;
	struct wl_event_source *ack_timer_ = nullptr;
	struct wl_event_source *ack_idle_ = nullptr;  /* (removed if destroyed first) */
	int fade_step_ = 0;
	static int on_ack_timer(void *data);
};

/* The time, in milliseconds, the cards and their model count in. */
double ask_now_ms();

}  // namespace wb

#endif /* WB_ASK_CARD_HPP */
