/*
 * A consent question, drawn by Waybox (ask_card.hpp).
 */
#include "waybox/ask_card.hpp"

#include <time.h>

#include <algorithm>

#include "waybox/render.hpp"
#include "waybox/server.h"
#include "waybox/session_lock.h"

namespace wb {

namespace {

constexpr int kPad = 22;
constexpr int kGap = 8;
constexpr int kButtonGap = 10;
constexpr int kWidth = 560;          /* the content's width, logical px */
constexpr size_t kSummaryRows = 6;   /* argument lines shown folded */
constexpr size_t kExpandedRows = 14; /* and unfolded (scrolled) */
constexpr int kFadeSteps = 6;        /* the fade after an answer, */
constexpr int kFadeStepMs = 35;      /* about 200 ms */

Color dimmed(Color c, double by) {
	c.a = static_cast<uint8_t>(c.a * by);
	return c;
}

}  // namespace

double ask_now_ms() {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return static_cast<double>(ts.tv_sec) * 1000.0 + static_cast<double>(ts.tv_nsec) / 1e6;
}

AskCard::AskCard(struct wb_server *server, const SwitcherStyle &style, AskModel model)
	: server_(server), style_(style), model_(std::move(model)) {
	int cx = static_cast<int>(server_->cursor->cursor->x);
	int cy = static_cast<int>(server_->cursor->cursor->y);
	struct wlr_output *output = wlr_output_layout_output_at(server_->output_layout, cx, cy);
	if (output != nullptr) {
		wlr_output_layout_get_box(server_->output_layout, output, &output_);
		scale_ = output->scale > 0 ? output->scale : 1.0f;
	}
	tree_ = wlr_scene_tree_create(&server_->scene->tree);
	wlr_scene_node_raise_to_top(&tree_->node);
	session_lock_keep_on_top(server_);
	layout();
	/* Drawn again once the pause is over (the buttons undimmed). */
	pause_timer_ = wl_event_loop_add_timer(wl_display_get_event_loop(server_->wl_display),
			[](void *data) {
				auto *card = static_cast<AskCard *>(data);
				card->render();
				return 0;
			}, this);
	double wait = model_.accept_from() - ask_now_ms();
	wl_event_source_timer_update(pause_timer_, std::max(1, static_cast<int>(wait) + 1));
	if (!model_.question().reason.empty() && model_.question().confirm)
		wlr_log(WLR_INFO, "wb-ask asked-by-program %u", model_.question().id);
	wlr_log(WLR_INFO, "wb-ask open %u %s", model_.question().id,
			model_.question().confirm ? ("confirm " + model_.question().kind).c_str()
			: AskModel::escaped(model_.question().tool, 64).c_str());
}

AskCard::~AskCard() {
	if (pause_timer_ != nullptr)
		wl_event_source_remove(pause_timer_);
	if (ack_timer_ != nullptr)
		wl_event_source_remove(ack_timer_);
	if (ack_idle_ != nullptr)
		wl_event_source_remove(ack_idle_);
	canvas_.reset();
	if (tree_ != nullptr)
		wlr_scene_node_destroy(&tree_->node);
}

void AskCard::set_waiting(size_t n) {
	if (n != waiting_) {
		waiting_ = n;
		layout();
	}
}

/* Its size follows what it shows (folded or not). Top to bottom: the
 * title; the facts (who, the provider); the agent's claim, set apart; the
 * arguments' well, with Show All as a link in its corner; how many more
 * wait; the answers, right-aligned, Deny first. */
void AskCard::layout() {
	const FontSpec &font = style_.item_text.font;
	FontSpec mono = font;
	mono.family = "monospace";
	FontSpec title = font;
	title.size_pt = font.size_pt * 13 / 10;
	title.weight = 700;
	FontSpec small = font;
	small.size_pt = std::max(7, font.size_pt * 9 / 10);
	int line_h = measure_text("Ag", font).height;
	int mono_h = measure_text("Ag", mono).height;
	const AskQuestion &q = model_.question();

	/* The answers' widths decide the card's, when they need more. */
	const auto &bs = model_.buttons();
	std::vector<int> widths;
	int answers_w = 0;
	for (size_t i = 0; i < bs.size(); ++i) {
		widths.push_back(measure_text(AskModel::label_for(bs[i], q.timed_for, q.confirm, q.kind), i == 0 ? small : font).width +
				(i == 0 ? 8 : 28));
		if (i > 0)
			answers_w += widths[i] + (i > 1 ? kButtonGap : 0);
	}
	int content_w = std::max(kWidth, answers_w);

	int y = kPad + measure_text("Ag", title).height + kGap;
	if (q.confirm || q.kind == "ask_private")
		y += 2 * (line_h + 2);               /* what it is; what the answers do */
	else
		y += 4 * (line_h + 2);               /* the tool, assistant, provider, its id */
	if (!q.agent_claim.empty())
		y += line_h + 2;
	if (!q.agent_purpose.empty())
		y += line_h + 2;
	if (!q.reason.empty() || q.remote)
		y += line_h + 2;
	if (!q.consequence.empty())
		y += line_h + 2;
	y += kGap;
	size_t arg_rows = model_.expanded()
			? std::min(kExpandedRows, std::max<size_t>(1, model_.argument_lines(64).size()))
			: std::min(kSummaryRows, std::max<size_t>(1, q.summary.size()));
	well_y_ = y;
	well_h_ = static_cast<int>(arg_rows) * (mono_h + 1) + 16 + line_h;  /* (a row for the link) */
	y += well_h_ + kGap;
	footer_y_ = y;
	if (waiting_ > 0)
		y += line_h + 2;
	int bh = line_h + 14;
	y += kGap;
	int by = y;
	y += bh + kPad;

	rect_.width = content_w + 2 * kPad;
	rect_.height = std::min(y, output_.height * 9 / 10);
	rect_.x = output_.x + (output_.width - rect_.width) / 2;
	rect_.y = output_.y + (output_.height - rect_.height) / 2;
	wlr_log(WLR_INFO, "wb-ask rect %u %d %d %d %d", model_.question().id, rect_.x, rect_.y,
			rect_.width, rect_.height);

	buttons_.assign(bs.size(), Rect{0, 0, 0, 0});
	int x = rect_.width - kPad;
	for (size_t i = bs.size(); i-- > 1;) {
		x -= widths[i];
		buttons_[i] = {x, by, widths[i], bh};
		x -= kButtonGap;
	}
	/* Show All: a link at the well's bottom-right. */
	int lw = widths[0];
	buttons_[0] = {kPad + content_w - lw - 6, well_y_ + well_h_ - line_h - 4, lw, line_h};

	canvas_ = std::make_unique<SceneCanvas>(tree_, rect_.width, rect_.height, scale_);
	canvas_->set_position(rect_.x, rect_.y);
	render();
}

void AskCard::render() {
	if (canvas_ == nullptr)
		return;
	cairo_t *cr = canvas_->cr();
	paint_panel(cr, rect_.width, rect_.height, style_.panel);
	const FontSpec &font = style_.item_text.font;
	FontSpec mono = font;
	mono.family = "monospace";
	FontSpec title = font;
	title.size_pt = font.size_pt * 13 / 10;
	title.weight = 700;
	FontSpec small = font;
	small.size_pt = std::max(7, font.size_pt * 9 / 10);
	const StateStyle &normal = style_.item.for_state(WidgetState::Normal);
	const StateStyle &hilite = style_.item.for_state(WidgetState::Hover);
	const AskQuestion &q = model_.question();
	int line_h = measure_text("Ag", font).height;
	int mono_h = measure_text("Ag", mono).height;
	int w = rect_.width - 2 * kPad;
	int y = kPad;

	if (q.kind == "ask_private") {
		/* Asking about a private window: who marked it (the compositor's
		 * words), what sharing does; the ask and the window in the well. */
		paint_text(cr, kPad, y, "Share a private window?", normal.fg, title);
		y += measure_text("Ag", title).height + kGap;
		paint_text(cr, kPad, y, AskModel::escaped(q.reason, 120), normal.fg, font, w);
		y += line_h + 2;
		paint_text(cr, kPad, y, "Sharing lets this ask's assistant see it, for this ask only.",
				dimmed(normal.fg, 0.8), small, w);
		y += line_h + 2;
	} else if (q.confirm) {
		/* A confirmation: all of it the compositor's words, but the lines
		 * (the settings' keys and values, in the well). */
		bool resume = q.kind == "resume", binding = q.kind == "binding", provider = q.kind == "provider";
		paint_text(cr, kPad, y, resume ? "Resume assistants?" : binding ? "Bind an assistant?"
				: provider ? "Approve a tool provider?" : "Allow assistants more?", normal.fg, title);
		y += measure_text("Ag", title).height + kGap;
		if (resume) {
			/* First what to watch for (a card a program asked for says so, in
			 * the compositor's words: it may be the stopped assistant), then
			 * the line that leads into the list. */
			bool proposed = !q.reason.empty();
			paint_text(cr, kPad, y, proposed ? q.reason : "Until you resume, they may only read.",
					proposed ? normal.fg : dimmed(normal.fg, 0.8), proposed ? font : small, w);
			y += line_h + 2;
			paint_text(cr, kPad, y, "Resuming gives back:", normal.fg, font, w);
			y += line_h + 2;
		} else if (provider) {
			/* (its tools will be offered to assistants, at their levels) */
			paint_text(cr, kPad, y, "Approve only a program you installed and trust: it runs as you.",
					dimmed(normal.fg, 0.8), small, w);
			y += line_h + 2;
			paint_text(cr, kPad, y, "Assistants may then use its tools, at their levels:", normal.fg, font, w);
			y += line_h + 2;
		} else if (binding) {
			/* (asked for by a program: a settings tool, or an agent itself) */
			paint_text(cr, kPad, y, "Bind only an assistant you're setting up yourself.",
					dimmed(normal.fg, 0.8), small, w);
			y += line_h + 2;
			paint_text(cr, kPad, y, "It gets a token file of its own, and with it:", normal.fg, font, w);
			y += line_h + 2;
		} else {
			paint_text(cr, kPad, y, "The agent tools settings now allow more:", normal.fg, font, w);
			y += line_h + 2;
			/* (it can't know who edited the file: an assistant with a shell
			 * can too; the user's own judgment is the check) */
			paint_text(cr, kPad, y, "Allow only a change you made yourself. Otherwise, keep it as is.",
					dimmed(normal.fg, 0.8), small, w);
			y += line_h + 2;
		}
	} else {
		/* What it is, in words (the manifest's title, in the user's
		 * language); then the compositor's words and the tool's name, an
		 * identifier, in monospace: always shown, so a title can't hide
		 * which tool it is. */
		paint_text(cr, kPad, y, AskModel::heading_for(q), normal.fg, title, w);
		y += measure_text("Ag", title).height + kGap;
		FontSpec small_mono = small;
		small_mono.family = "monospace";
		const std::string lead = "An assistant asks to use ";
		paint_text(cr, kPad, y, lead, dimmed(normal.fg, 0.75), small);
		int lw = measure_text(lead, small).width;
		paint_text(cr, kPad + lw, y, AskModel::escaped(q.tool, 48), dimmed(normal.fg, 0.75), small_mono,
				w - lw);
		y += line_h + 2;
		/* The facts (the user's settings, the approved manifest). */
		std::string who = q.label.empty() ? "An assistant" : "Assistant: " + AskModel::escaped(q.label, 40);
		who += " \xc2\xb7 profile: " + AskModel::escaped(q.profile, 24);
		paint_text(cr, kPad, y, who, normal.fg, font, w);
		y += line_h + 2;
		paint_text(cr, kPad, y, "Provider: " + AskModel::escaped(q.provider, 48) + " \xc2\xb7 sensitivity: " +
				AskModel::escaped(q.sensitivity, 16), normal.fg, font, w);
		y += line_h + 2;
		paint_text(cr, kPad, y, AskModel::escaped(q.provider_id, 80), dimmed(normal.fg, 0.6), small, w);
		y += line_h + 2;
		/* What the agent says of itself: a claim, set apart. */
		if (!q.agent_claim.empty()) {
			paint_text(cr, kPad, y, "It calls itself \xe2\x80\x9c" + AskModel::escaped(q.agent_claim, 40) +
					"\xe2\x80\x9d (its own word, not checked)", dimmed(normal.fg, 0.65), small, w);
			y += line_h + 2;
		}
		/* What it says the call is for: its words too, set apart the same way. */
		if (!q.agent_purpose.empty()) {
			paint_text(cr, kPad, y, "It says this is for: \xe2\x80\x9c" +
					AskModel::escaped(q.agent_purpose, 120) + "\xe2\x80\x9d", dimmed(normal.fg, 0.65),
					small, w);
			y += line_h + 2;
		}
		if (!q.reason.empty() || q.remote) {
			std::string extra = q.remote ? "Connected from another device. " : "";
			extra += AskModel::escaped(q.reason, 120);
			paint_text(cr, kPad, y, extra, normal.fg, font, w);
			y += line_h + 2;
		}
		/* What it takes with it (the compositor's own words; app ids
		 * escaped). */
		if (!q.consequence.empty()) {
			FontSpec bold = font;
			bold.weight = 700;
			paint_text(cr, kPad, y, AskModel::escaped(q.consequence, 200), normal.fg, bold, w);
			y += line_h + 2;
		}
	}

	/* The arguments: monospace, in a well of their own, never silently cut. */
	std::vector<std::string> rows;
	size_t more = 0;
	if (model_.expanded()) {
		auto all = model_.argument_lines(64);
		size_t from = std::min(model_.scroll(), all.size() > 0 ? all.size() - 1 : 0);
		for (size_t i = from; i < all.size() && rows.size() < kExpandedRows; ++i)
			rows.push_back(all[i]);
		more = all.size() > from + rows.size() ? all.size() - from - rows.size() : 0;
	} else {
		for (size_t i = 0; i < q.summary.size() && rows.size() < kSummaryRows; ++i)
			rows.push_back(AskModel::escaped(q.summary[i], 80));
		more = q.summary.size() > rows.size() ? q.summary.size() - rows.size() : 0;
	}
	if (rows.empty())
		rows.push_back("(no arguments)");
	paint_rect(cr, kPad, well_y_, w, well_h_, dimmed(normal.fg, 0.08));
	int ry = well_y_ + 8;
	for (const std::string &r : rows) {
		paint_text(cr, kPad + 10, ry, r, normal.fg, mono, w - 20);
		ry += mono_h + 1;
	}
	if (more > 0)
		paint_text(cr, kPad + 10, well_y_ + well_h_ - line_h - 4,
				"\xe2\x80\xa6 " + std::to_string(more) + " more line" + (more == 1 ? "" : "s"),
				dimmed(normal.fg, 0.7), small);
	if (waiting_ > 0)
		paint_text(cr, kPad, footer_y_, std::to_string(waiting_) + " more waiting",
				dimmed(normal.fg, 0.6), small);

	/* Answered: the outcome where the answers were, right-aligned, a
	 * check mark when allowed. */
	if (acknowledged()) {
		const Rect &last = buttons_.back();
		std::string text = (ack_.allowed ? "\xe2\x9c\x93  " : "") + ack_.text;
		TextExtents t = measure_text(text, title);
		Color fg = ack_.allowed ? normal.fg : dimmed(normal.fg, 0.7);
		paint_text(cr, last.x + last.width - t.width, last.y + (last.height - t.height) / 2.0, text, fg,
				title);
		canvas_->commit();
		wlr_scene_buffer_set_opacity(canvas_->node(), 1.0f);
		return;
	}
	/* The buttons: dimmed, and taking nothing, until the pause is over. */
	bool live = model_.accepting(ask_now_ms());
	const auto &bs = model_.buttons();
	for (size_t i = 0; i < bs.size(); ++i) {
		const Rect &r = buttons_[i];
		bool focus = has_keys_ && i == model_.focus();  /* (not when the desktop has the keys) */
		if (bs[i] == AskModel::Button::ShowAll) {
			/* A link: underlined when focused or under the pointer. */
			std::string label = model_.expanded() ? "Show less" : "Show all";
			Color fg = dimmed(normal.fg, live ? 0.85 : 0.4);
			paint_text(cr, r.x + 4, r.y, label, fg, small);
			if (live && (focus || static_cast<int>(i) == hover_)) {
				TextExtents t = measure_text(label, small);
				paint_rect(cr, r.x + 4, r.y + t.height, t.width, 1, fg);
			}
			continue;
		}
		Color fg = focus ? hilite.fg : normal.fg;
		if (!live)
			fg = dimmed(fg, 0.4);
		if (focus && live) {
			paint_fill(cr, r.x, r.y, r.width, r.height, hilite.fill);
		} else if (static_cast<int>(i) == hover_ && live) {
			paint_rect(cr, r.x, r.y, r.width, r.height, dimmed(normal.fg, 0.16));
		}
		if (!(focus && live)) {
			Color edge = dimmed(normal.fg, live ? 0.45 : 0.25);
			cairo_rectangle(cr, r.x + 0.5, r.y + 0.5, r.width - 1.0, r.height - 1.0);
			cairo_set_source_rgba(cr, edge.r / 255.0, edge.g / 255.0, edge.b / 255.0, edge.a / 255.0);
			cairo_set_line_width(cr, 1.0);
			cairo_stroke(cr);
		}
		std::string label = AskModel::label_for(bs[i], q.timed_for, q.confirm, q.kind);
		TextExtents t = measure_text(label, font);
		paint_text(cr, r.x + (r.width - t.width) / 2.0, r.y + (r.height - t.height) / 2.0, label, fg, font);
	}
	canvas_->commit();
	wlr_scene_buffer_set_opacity(canvas_->node(), 1.0f);  /* (never see-through: it's trusted) */
}

void AskCard::acknowledge(const AskModel::Answer &a, double hold_ms, std::function<void()> done) {
	ack_ = AskModel::outcome_of(a, confirm(), kind());
	done_ = std::move(done);
	hover_ = -1;
	wlr_log(WLR_INFO, "wb-ask acknowledged %u %s", id(), ack_.text.c_str());
	render();
	ack_timer_ = wl_event_loop_add_timer(wl_display_get_event_loop(server_->wl_display),
			on_ack_timer, this);
	wl_event_source_timer_update(ack_timer_, std::max(1, static_cast<int>(hold_ms)));
}

/* The hold over: the fade, a step at a time; then `done`, from an idle
 * callback (the card may be destroyed there, not inside its own timer). */
int AskCard::on_ack_timer(void *data) {
	auto *card = static_cast<AskCard *>(data);
	if (++card->fade_step_ <= kFadeSteps) {
		wlr_scene_buffer_set_opacity(card->canvas_->node(),
				1.0f - static_cast<float>(card->fade_step_) / (kFadeSteps + 1));
		wl_event_source_timer_update(card->ack_timer_, kFadeStepMs);
		return 0;
	}
	wlr_scene_node_set_enabled(&card->tree_->node, false);
	card->ack_idle_ = wl_event_loop_add_idle(wl_display_get_event_loop(card->server_->wl_display),
			[](void *d) {
				auto *c = static_cast<AskCard *>(d);
				c->ack_idle_ = nullptr;  /* (an idle source is gone once it ran) */
				std::function<void()> done = std::move(c->done_);
				if (done)
					done();
			}, card);
	return 0;
}

bool AskCard::contains(double x, double y) const {
	return x >= rect_.x && x < rect_.x + rect_.width && y >= rect_.y && y < rect_.y + rect_.height;
}

void AskCard::set_has_keys(bool on) {
	if (on == has_keys_)
		return;
	has_keys_ = on;
	if (!acknowledged())
		render();
}

int AskCard::button_at(double x, double y) const {
	double lx = x - rect_.x, ly = y - rect_.y;
	for (size_t i = 0; i < buttons_.size(); ++i) {
		const Rect &r = buttons_[i];
		if (lx >= r.x && lx < r.x + r.width && ly >= r.y && ly < r.y + r.height)
			return static_cast<int>(i);
	}
	return -1;
}

AskModel::Answer AskCard::on_key(const std::string &name) {
	bool was_expanded = model_.expanded();
	AskModel::Answer a = model_.key(name, ask_now_ms());
	if (!a.given) {
		if (model_.expanded() != was_expanded)
			layout();
		else
			render();
	}
	return a;
}

void AskCard::on_motion(double x, double y) {
	int h = button_at(x, y);
	if (h != hover_) {
		hover_ = h;
		render();
	}
}

AskModel::Answer AskCard::on_press(double x, double y) {
	int b = button_at(x, y);
	if (b < 0)
		return {};
	bool was_expanded = model_.expanded();
	AskModel::Answer a = model_.press(static_cast<size_t>(b), ask_now_ms());
	if (!a.given && model_.expanded() != was_expanded)
		layout();
	return a;
}

}  // namespace wb
