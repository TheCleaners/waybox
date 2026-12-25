/*
 * A consent question, drawn by Waybox (ask_card.hpp).
 */
#include "waybox/ask_card.hpp"

#include <time.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <numeric>
#include <thread>

#include "waybox/icon_loader.hpp"
#include "waybox/render.hpp"
#include "waybox/server.h"

namespace wb {

namespace {

constexpr int kPad = 22;
constexpr int kGap = 8;
constexpr int kButtonGap = 10;
constexpr int kWidth = 560;          /* the content's width, logical px */
constexpr size_t kSummaryRows = 6;   /* argument lines shown folded */
constexpr size_t kExpandedRows = 14; /* and unfolded (scrolled) */
constexpr size_t kWrapAhead = 2000;  /* lines wrapped at once: past them, as scrolled to */
constexpr int kFadeSteps = 6;        /* the fade after an answer, */
constexpr int kFadeStepMs = 35;      /* about 200 ms */
/* (a sandbox may be given much: not said to be safe) */
constexpr const char *kSandboxedAdvice =
		"Approve only an app you installed and trust: its tools can do what its sandbox lets it.";

/* Tests only: WAYBOX_TEST_ASK_DRAW_MS makes drawing a card take that long,
 * as very long arguments or a busy machine may. */
void test_slow_draw() {
	static const int ms = [] {
		const char *v = getenv("WAYBOX_TEST_ASK_DRAW_MS");
		return v != nullptr ? std::clamp(atoi(v), 0, 10'000) : 0;
	}();
	if (ms > 0)
		std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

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
	monitor_ = wlr_output_layout_output_at(server_->output_layout, cx, cy);
	if (monitor_ == nullptr)  /* (the pointer's monitor just went) */
		monitor_ = wlr_output_layout_get_center_output(server_->output_layout);
	if (monitor_ != nullptr) {
		wlr_output_layout_get_box(server_->output_layout, monitor_, &output_);
		scale_ = monitor_->scale > 0 ? monitor_->scale : 1.0f;
		present_.connect(&monitor_->events.present, [this](void *data) {
			on_present(static_cast<const struct wlr_output_event_present *>(data));
		});
		commit_.connect(&monitor_->events.commit, [this](void *) {
			if (!monitor_->enabled)  /* (off: nobody sees it) */
				unseen();
		});
		monitor_gone_.connect(&monitor_->events.destroy, [this](void *) {
			present_.disconnect();
			commit_.disconnect();
			monitor_gone_.disconnect();
			monitor_ = nullptr;
			unseen();
		});
	}
	tree_ = wlr_scene_tree_create(server_->session_tree);
	wlr_scene_node_raise_to_top(&tree_->node);
	/* (armed once it's seen) */
	pause_timer_ = wl_event_loop_add_timer(wl_display_get_event_loop(server_->wl_display),
			[](void *data) {
				static_cast<AskCard *>(data)->on_pause_timer();
				return 0;
			}, this);
	layout();
	if (!model_.question().reason.empty() && model_.question().confirm)
		wlr_log(WLR_INFO, "wb-ask asked-by-program %u", model_.question().id);
	wlr_log(WLR_INFO, "wb-ask open %u %s", model_.question().id,
			model_.question().confirm ? ("confirm " + model_.question().kind +
					(model_.question().role.empty() ? "" : " " + AskModel::escaped(model_.question().role, 16))).c_str()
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

void AskCard::unseen() {
	model_.unseen();
	shown_in_.reset();
	pause_over_ = settled_ = false;
	wl_event_source_timer_update(pause_timer_, 0);
}

void AskCard::on_frame(struct wlr_output *output) {
	if (output == monitor_ && !model_.is_seen() && !shown_in_)
		shown_in_ = output->commit_seq;
}

/* A frame reached the screen (or was dropped): the pause starts at the
 * first with the card as it is. */
void AskCard::on_present(const struct wlr_output_event_present *event) {
	uint32_t seq = event->commit_seq;
#if WLR_HAS_X11_BACKEND
	/* (nested in X11, wlroots 0.20 gives the number before the commit's) */
	if (wlr_output_is_x11(monitor_))
		++seq;
#endif
	if (!shown_in_ || static_cast<int32_t>(seq - *shown_in_) < 0)
		return;
	shown_in_.reset();
	if (!event->presented) {
		if (!acknowledged())
			render();  /* (another frame: nothing else may ask for one) */
		return;
	}
	model_.seen(ask_now_ms());
	wlr_log(WLR_INFO, "wb-ask seen %u", id());
	on_pause_timer();
}

/* Drawn again once the pause is over (the buttons undimmed); then once more
 * around the event loop: what comes after that was made after the pause. */
void AskCard::on_pause_timer() {
	double wait = model_.accept_from() - ask_now_ms();
	if (wait > 0) {
		wl_event_source_timer_update(pause_timer_, static_cast<int>(wait) + 1);
	} else if (!pause_over_) {
		pause_over_ = true;
		if (!acknowledged())
			render();
		wl_event_source_timer_update(pause_timer_, 1);
	} else {
		settled_ = true;
	}
}

double AskCard::input_time(uint32_t time_msec) const {
	double at = AskModel::input_time(time_msec, ask_now_ms(), settled_);
	if (!model_.accepting(at))
		wlr_log(WLR_INFO, "wb-ask early %u", id());
	return at;
}

bool AskCard::misplaced() const {
	struct wlr_box box{};
	if (monitor_ != nullptr)
		wlr_output_layout_get_box(server_->output_layout, monitor_, &box);
	return !wlr_box_equal(&box, &output_);
}

void AskCard::raise() {
	wlr_scene_node_raise_to_top(&tree_->node);
}

void AskCard::set_waiting(size_t n) {
	if (n == waiting_)
		return;
	waiting_ = n;
	/* The pause anew only if something moved under the pointer: else a
	 * program that keeps asking would hold off every answer, a no too. */
	const Rect card = rect_;
	const std::vector<Rect> buttons = buttons_;
	layout();
	if (rect_ != card || buttons_ != buttons)
		unseen();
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
		bool link = i == 0 || AskModel::lasting(bs[i]);  /* (Show all, the lasting no's: links) */
		widths.push_back(measure_text(AskModel::label_for(bs[i], q.timed_for, q.confirm, q.kind), link ? small : font).width +
				(link ? 8 : 28));
		if (i > 0 && !AskModel::lasting(bs[i]))
			answers_w += widths[i] + (i > 1 ? kButtonGap : 0);
	}
	/* Wide enough for the answers, and for 64 of the well's monospace
	 * characters (a wide font gets a wider card), within 90% of the screen. */
	int well_w = measure_text(std::string(64, 'n'), mono).width + 20;
	int content_w = std::min(std::max({kWidth, answers_w, well_w}),
			std::max(kWidth, output_.width * 9 / 10 - 2 * kPad));

	int y = 0;
	bool provider = model_.provider_rows();
	if (provider) {
		/* A provider's card: measured with the selected tool in view (the
		 * list scrolled to it, as few rows as it takes). */
		y = paint_provider(nullptr, content_w);
		/* (the selected row's top in view, when the keys moved it; then
		 * the window kept within the rows) */
		size_t sel = model_.tool_selected();
		if (follow_selection_ && sel < row_spans_.size()) {
			auto [top, bottom] = row_spans_[sel];
			/* (the row's selection band reaches 6 above its top: the
			 * list's own padding for the first) */
			if (top - 6 < scroll_px_)
				scroll_px_ = top - 6;
			else if (bottom > scroll_px_ + list_h_)
				scroll_px_ = std::min(top - 6, bottom - list_h_);
		}
		follow_selection_ = false;
		scroll_px_ = std::clamp(scroll_px_, 0, std::max(0, content_h_ - list_h_));
		well_y_ = well_h_ = 0;
	} else {
		/* (wrapped as they're drawn: the top, and the well's rows) */
		y = paint_head(nullptr, content_w) + kGap;
		size_t more = 0;
		size_t arg_rows = std::max<size_t>(1, well_rows(content_w, &more).size());
		well_y_ = y;
		well_h_ = static_cast<int>(arg_rows) * (mono_h + 1) + 16 + line_h;  /* (a row for the link) */
		y += well_h_ + kGap;
	}
	footer_y_ = y;
	/* (the row's room kept from then on: asking and withdrawing in turns
	 * moves nothing either) */
	waiting_row_ = waiting_row_ || waiting_ > 0;
	if (waiting_row_)
		y += line_h + 2;
	int bh = line_h + 14;
	y += kGap;
	int by = y;
	y += bh;
	/* The lasting no's: a row of links under the answers. */
	std::string lead = model_.lasting_lead();
	int ly = y + 8;
	if (!lead.empty())
		y += 8 + measure_text("Ag", small).height + 2;
	y += kPad;

	rect_.width = content_w + 2 * kPad;
	rect_.height = std::min(y, output_.height * 9 / 10);
	rect_.x = output_.x + (output_.width - rect_.width) / 2;
	rect_.y = output_.y + (output_.height - rect_.height) / 2;
	wlr_log(WLR_INFO, "wb-ask rect %u %d %d %d %d", model_.question().id, rect_.x, rect_.y,
			rect_.width, rect_.height);

	buttons_.assign(bs.size(), Rect{0, 0, 0, 0});
	int x = rect_.width - kPad;
	for (size_t i = bs.size(); i-- > 1;) {
		if (AskModel::lasting(bs[i]))
			continue;
		x -= widths[i];
		buttons_[i] = {x, by, widths[i], bh};
		x -= kButtonGap;
	}
	/* (right-aligned too, the lead before them) */
	int lx = rect_.width - kPad;
	int small_h = measure_text("Ag", small).height;
	for (size_t i = bs.size(); i-- > 1;) {
		if (!AskModel::lasting(bs[i]))
			continue;
		lx -= widths[i];
		buttons_[i] = {lx, ly - 2, widths[i], small_h + 4};
		lx -= measure_text(" \u00b7 ", small).width;
	}
	lead_x_ = lx - measure_text(lead, small).width + measure_text(" \u00b7 ", small).width - 6;
	lead_y_ = ly;
	/* Show All: a link at the well's bottom-right; on a provider's rows,
	 * above them at the right (they unfold; it shows every word). */
	int lw = widths[0];
	buttons_[0] = provider ? Rect{kPad + content_w - lw, count_y_, lw, small_h + 2}
			: Rect{kPad + content_w - lw - 6, well_y_ + well_h_ - line_h - 4, lw, line_h};

	if (q.provider_card.given)
		wlr_log(WLR_INFO, "wb-ask %s %u at %d %d more %zu %zu", model_.expanded() ? "everything" : "rows", q.id,
				buttons_[0].x + buttons_[0].width / 2, buttons_[0].y + buttons_[0].height / 2,
				q.provider_card.more_tools.size(), std::accumulate(q.provider_card.tools.begin(),
						q.provider_card.tools.end(), size_t{0},
						[](size_t n, const ProviderTool &t) { return n + t.args_more; }));
	canvas_ = std::make_unique<SceneCanvas>(tree_, rect_.width, rect_.height, scale_);
	canvas_->set_position(rect_.x, rect_.y);
	render();
}

/* The card's top, above the well: drawn when `cr` is given, else only
 * measured (layout() sizes the card by it); each text wrapped to `w` at
 * its words, never cut. The bottom's y. */
namespace {

/* `text` in `w`: as is if it fits, else its start and its end with "…"
 * between (a command's interpreter and its script both kept). */
std::string middle_cut(const std::string &text, const FontSpec &f, int w) {
	if (measure_text(text, f).width <= w)
		return text;
	std::vector<size_t> starts;  /* (each character's first byte: UTF-8) */
	for (size_t i = 0; i < text.size(); ++i)
		if ((static_cast<unsigned char>(text[i]) & 0xC0) != 0x80)
			starts.push_back(i);
	size_t n = starts.size();
	auto cut = [&](size_t keep) {
		size_t head = keep * 2 / 5, tail = keep - head;
		return text.substr(0, starts[head]) + "…" + text.substr(starts[n - tail]);
	};
	size_t lo = 0, hi = n - 1;  /* (characters kept: the most that fit) */
	while (lo < hi) {
		size_t mid = (lo + hi + 1) / 2;
		if (measure_text(cut(mid), f).width <= w)
			lo = mid;
		else
			hi = mid - 1;
	}
	return cut(lo);
}

bool inside(const Rect &r, double x, double y) {
	return r.width > 0 && x >= r.x && x < r.x + r.width && y >= r.y && y < r.y + r.height;
}

/* A sensitivity's color: the riskier, the louder. */
Color badge_color(const std::string &s, const Color &fg) {
	if (s == "act")
		return Color{0xE0, 0x9A, 0x2B, 0xFF};
	if (s == "destroy" || s == "capture" || s == "input" || s == "exec")
		return Color{0xE5, 0x55, 0x55, 0xFF};
	return dimmed(fg, 0.9);
}

}  // namespace

int AskCard::paint_provider(cairo_t *cr, int w) {
	const FontSpec &font = style_.item_text.font;
	FontSpec mono = font;
	mono.family = "monospace";
	FontSpec title = font;
	title.size_pt = font.size_pt * 13 / 10;
	title.weight = 700;
	FontSpec small = font;
	small.size_pt = std::max(7, font.size_pt * 9 / 10);
	FontSpec small_mono = small;
	small_mono.family = "monospace";
	FontSpec bold = font;
	bold.weight = 700;
	const StateStyle &normal = style_.item.for_state(WidgetState::Normal);
	const ProviderFacts &pf = model_.question().provider_card;
	auto esc = [](const std::string &t, size_t max) { return AskModel::escaped(t, max); };
	int line_h = measure_text("Ag", font).height;
	int small_h = measure_text("Ag", small).height;
	int y = kPad;
	/* Wrapped text at x, within width; drawn when there's a cr. */
	auto put_at = [&](int x, int width, const std::string &text, const Color &color, const FontSpec &f) {
		int h = measure_text("Ag", f).height;
		for (const std::string &line : wrap_text(text, f, width)) {
			if (cr != nullptr)
				paint_text(cr, x, y, line, color, f, width);
			y += h + 2;
		}
	};

	/* Its icon (its own claim, beside its Id below), then what this is. */
	constexpr int kIcon = 40;
	if (!provider_icon_) {
		std::string icon = pf.icon.empty() ? desktop_file_icon(pf.id) : pf.icon;
		if (!icon.empty())
			provider_icon_ = load_themed_icon(icon, icon_theme(), static_cast<int>(kIcon * scale_));
		if (!provider_icon_)
			provider_icon_ = load_themed_icon("application-x-addon", icon_theme(),
					static_cast<int>(kIcon * scale_));
	}
	if (cr != nullptr && !provider_icon_) {
		/* No icon found: its name's initial, in a rounded square. */
		std::string who = pf.name.empty() ? pf.id : pf.name;
		std::string initial = who.empty() ? "?" : who.substr(0, 1);
		if (!initial.empty() && (static_cast<unsigned char>(initial[0]) & 0x80))
			initial = "?";  /* (not ASCII: a placeholder, not half a character) */
		Color c = dimmed(normal.fg, 0.18);
		double r = 8, x0 = kPad, y0 = y, s = kIcon;
		cairo_new_sub_path(cr);
		cairo_arc(cr, x0 + s - r, y0 + r, r, -G_PI / 2, 0);
		cairo_arc(cr, x0 + s - r, y0 + s - r, r, 0, G_PI / 2);
		cairo_arc(cr, x0 + r, y0 + s - r, r, G_PI / 2, G_PI);
		cairo_arc(cr, x0 + r, y0 + r, r, G_PI, 3 * G_PI / 2);
		cairo_close_path(cr);
		cairo_set_source_rgba(cr, c.r / 255.0, c.g / 255.0, c.b / 255.0, c.a / 255.0);
		cairo_fill(cr);
		TextExtents t = measure_text(initial, title);
		paint_text(cr, x0 + (s - t.width) / 2.0, y0 + (s - t.height) / 2.0, initial, normal.fg, title);
	}
	if (cr != nullptr && provider_icon_) {
		int iw = cairo_image_surface_get_width(provider_icon_.get());
		int ih = cairo_image_surface_get_height(provider_icon_.get());
		if (iw > 0 && ih > 0) {
			double s = static_cast<double>(kIcon) / std::max(iw, ih);
			cairo_save(cr);
			cairo_translate(cr, kPad, y);
			cairo_scale(cr, s, s);
			cairo_set_source_surface(cr, provider_icon_.get(), 0, 0);
			cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
			cairo_paint(cr);
			cairo_restore(cr);
		}
	}
	int top = y, tx = kPad + kIcon + 12, tw = w - kIcon - 12;
	put_at(tx, tw, "Approve a tool provider?", normal.fg, title);
	put_at(tx, tw, pf.hosted ? "Approve only a script you wrote or trust: Waybox runs it, as you."
			: !pf.sandbox.empty() ? kSandboxedAdvice
			: "Approve only a program you installed and trust: it runs as you.", dimmed(normal.fg, 0.8), small);
	y = std::max(y, top + kIcon) + kGap + 4;
	/* Why it asks again, first: what changed since the user's yes. */
	if (pf.tools_changed) {
		FontSpec warn = font;
		warn.weight = 700;
		put_at(kPad, w, "\u26a0 Its tools changed since you approved it (their arguments or texts): "
				"look again before approving.", Color{0xE0, 0x9A, 0x2B, 0xFF}, warn);
		y += kGap;
	}

	/* Its facts: labels, then values. */
	int lw = std::max({measure_text("Provider", small).width, measure_text("Program", small).width,
			measure_text("Says", small).width}) + 14;
	int vx = kPad + lw, vw = w - lw;
	/* The labels: tinted with the theme's highlight (its Not Now's fill),
	 * as far toward it as still reads on the card (a dark highlight on a
	 * dark card: less of it). */
	Color accent = color_of(style_.item.for_state(WidgetState::Hover).fill);
	double bg = lightness(color_of(style_.panel.fill));
	Color tint = mix(normal.fg, accent, 0.6);
	for (double t : {0.45, 0.3, 0.15})
		if (std::abs(lightness(tint) - bg) < 0.4)
			tint = mix(normal.fg, accent, t);
	auto label = [&](const char *text) {
		if (cr != nullptr)
			paint_text(cr, kPad, y + (line_h - small_h) / 2, text, tint, small);
	};
	label("Provider");
	put_at(vx, vw, esc(pf.name.empty() ? pf.id : pf.name, 120), normal.fg, bold);
	if (cr != nullptr)
		paint_text(cr, vx, y, middle_cut(esc(pf.id, 200), small_mono, vw), dimmed(normal.fg, 0.6), small_mono);
	y += small_h + 6;
	/* The program (a script's tools: the script): one line, its middle
	 * cut; a click unfolds it whole. */
	label(pf.hosted ? "Script" : !pf.sandbox.empty() ? "App" : "Program");
	std::string arrow = model_.program_open() ? "▾ " : "▸ ";
	int aw = measure_text(arrow, small).width;
	program_hit_ = {kPad, y - 2, w, line_h + 4};
	if (cr != nullptr) {
		paint_text(cr, vx, y + (line_h - small_h) / 2, arrow, dimmed(normal.fg, 0.7), small);
		paint_text(cr, vx + aw, y, middle_cut(esc(pf.exec, 4096), mono, vw - aw), normal.fg, mono);
	}
	y += line_h + 4;
	if (model_.program_open())
		put_at(vx + aw, vw - aw, esc(pf.exec, 4096), dimmed(normal.fg, 0.75), small_mono);
	/* What the script loaded, pinned with it: a line each, their middles
	 * cut (at most 8 shown, then how many more). */
	if (!pf.loads.empty()) {
		if (cr != nullptr)
			paint_text(cr, kPad, y, "Loads", tint, small);  /* (on its first line's) */
		size_t shown = std::min<size_t>(pf.loads.size(), 8);
		for (size_t i = 0; i < shown; ++i) {
			if (cr != nullptr)
				paint_text(cr, vx + aw, y, middle_cut(esc(pf.loads[i], 4096), small_mono, vw - aw),
						normal.fg, small_mono);
			y += small_h + 2;
		}
		if (pf.loads.size() > shown)
			put_at(vx + aw, vw - aw, "and " + std::to_string(pf.loads.size() - shown) + " more",
					dimmed(normal.fg, 0.75), small);
		y += 2;
	}
	if (!pf.description.empty()) {
		label("Says");
		put_at(vx, vw, esc(pf.description, 400), normal.fg, font);
		if (!pf.description_plain.empty())
			put_at(vx, vw, "Assistants read: " + esc(pf.description_plain, 400), dimmed(normal.fg, 0.65), small);
	}
	y += kGap;

	/* Its tools: how many, the riskiest; then a row each, in a well. */
	size_t all = pf.tools.size() + pf.more_tools.size();
	std::string count = std::to_string(all) + (all == 1 ? " tool" : " tools");
	if (std::string h = pf.highest(); !h.empty())
		count += " · up to " + h;
	if (!pf.more_tools.empty())
		count += " · the first " + std::to_string(pf.tools.size()) + " here, all under Show all";
	count_y_ = y;
	put_at(kPad, w, count, dimmed(normal.fg, 0.75), small);
	int list_y = y + 2, list_max = std::max(4 * (line_h + 10), output_.height * 2 / 5);
	/* The rows are laid out in the list's own coordinates and shown
	 * through a window scroll_px_ down them (the wheel, ▲ and ▼, the
	 * selection kept in view): a row taller than the list scrolls through. */
	int scroll = scroll_px_;
	y = list_y + 6 - scroll;
	tool_hits_.clear();
	row_spans_.clear();
	tools_shown_ = 0;
	above_hit_ = below_hit_ = {0, 0, 0, 0};
	/* Columns, over every tool (so scrolling doesn't move them): the name,
	 * the badge. */
	int name_col = 0, badge_col = 0;
	for (const ProviderTool &t : pf.tools) {
		name_col = std::max(name_col, measure_text(esc(t.name, 64), mono).width);
		badge_col = std::max(badge_col, measure_text(t.sensitivity.empty() ? "?" : t.sensitivity, small).width + 12);
	}
	name_col = std::min(name_col, w / 3);
	/* (and a column for "outside", if any tool reaches out) */
	int outside_col = std::ranges::any_of(pf.tools, [](const ProviderTool &t) { return t.reach == "outside"; })
			? measure_text("outside", small).width + 10 : 0;
	if (cr != nullptr) {
		/* (the well first, as layout() measured it; its rows clipped to it) */
		paint_rect(cr, kPad, list_y, w, list_h_, dimmed(normal.fg, 0.06));
		cairo_save(cr);
		cairo_rectangle(cr, kPad, list_y, w, list_h_);
		cairo_clip(cr);
	}
	/* A row's header (its arrow, name, badge, "outside", title or
	 * description) at hy: drawn in its row, and pinned atop the list while
	 * its row is scrolled through. */
	auto draw_header = [&](size_t i, int hy) {
		const ProviderTool &t = pf.tools[i];
		bool open = model_.tool_open(i);
		if (cr != nullptr && has_keys_ && i == model_.tool_selected())
			paint_rect(cr, kPad + 2, hy - 3, w - 4, line_h + 6, dimmed(normal.fg, 0.10));
		int x = kPad + 10;
		std::string row_arrow = open ? "▾" : "▸";
		if (cr != nullptr)
			paint_text(cr, x, hy + (line_h - small_h) / 2, row_arrow, dimmed(normal.fg, 0.7), small);
		x += aw + 2;
		std::string name = esc(t.name, 64);
		if (cr != nullptr)
			paint_text(cr, x, hy, name, normal.fg, mono, name_col);
		x += name_col + 10;
		/* The badge: its sensitivity, framed in its color. */
		std::string sens = t.sensitivity.empty() ? "?" : t.sensitivity;
		int bw = measure_text(sens, small).width + 12;
		if (cr != nullptr) {
			/* The riskier ones solid, their text in contrast (colored text on
			 * a tint of itself is hard to read); the rest outlined. */
			Color c = badge_color(t.sensitivity, normal.fg);
			bool loud = t.sensitivity == "act" || c.r == 0xE5;
			FontSpec badge_font = small;
			badge_font.weight = 700;
			if (loud) {
				paint_rect(cr, x, hy, bw, line_h, c);
			} else {
				cairo_rectangle(cr, x + 0.5, hy + 0.5, bw - 1.0, line_h - 1.0);
				cairo_set_source_rgba(cr, c.r / 255.0, c.g / 255.0, c.b / 255.0, c.a / 255.0 * 0.8);
				cairo_set_line_width(cr, 1.0);
				cairo_stroke(cr);
			}
			Color text = !loud ? c : t.sensitivity == "act" ? Color{0x1E, 0x1E, 0x1E, 0xFF}
					: Color{0xFF, 0xFF, 0xFF, 0xFF};
			paint_text(cr, x + 6, hy + (line_h - small_h) / 2, sens, text, badge_font);
		}
		x += badge_col + 8;
		/* Reaching outside the computer: said on its row too. */
		if (t.reach == "outside" && cr != nullptr)
			paint_text(cr, x, hy + (line_h - small_h) / 2, "outside", dimmed(normal.fg, 0.65), small);
		x += outside_col;
		std::string lead = esc(t.title.empty() ? t.description : t.title, 200);
		if (cr != nullptr && x < kPad + w - 10)
			paint_text(cr, x, hy, lead, open ? normal.fg : dimmed(normal.fg, 0.85), font, kPad + w - 10 - x);
	};
	int view_top = list_y, view_bottom = list_y + list_h_;
	for (size_t i = 0; i < pf.tools.size(); ++i) {
		const ProviderTool &t = pf.tools[i];
		int row_y = y;
		bool open = model_.tool_open(i);
		if (cr != nullptr)
			draw_header(i, row_y);
		y += line_h + 6;
		/* (a header in view takes a click; one scrolled out doesn't) */
		bool header_shown = row_y - 3 >= view_top && row_y + line_h + 3 <= view_bottom;
		if (header_shown) {
			tool_hits_.push_back({i, Rect{kPad, row_y - 3, w, line_h + 6}});
			++tools_shown_;
		}
		if (open) {
			int ix = kPad + 10 + aw + 2, iw = w - (ix - kPad) - 10;
			if (!t.title.empty() && !t.description.empty())
				put_at(ix, iw, esc(t.description, 400), normal.fg, font);
			if (!t.description_plain.empty())
				put_at(ix, iw, "Assistants read: " + esc(t.description_plain, 400), dimmed(normal.fg, 0.65), small);
			if (t.reach == "outside")
				put_at(ix, iw, "Reaches outside this computer.", dimmed(normal.fg, 0.8), small);
			if (!t.unchecked.empty())
				put_at(ix, iw, "Waybox doesn't check these parts of its arguments: " + esc(t.unchecked, 200) +
						" (left to the program).", dimmed(normal.fg, 0.7), small);
			if (!pf.arguments_known) {
				put_at(ix, iw, "Its arguments are shown once it has run.", dimmed(normal.fg, 0.6), small);
			} else if (t.args.empty()) {
				put_at(ix, iw, "No arguments.", dimmed(normal.fg, 0.6), small);
			} else {
				for (const ProviderArg &a : t.args) {
					int ax = ix + 16 * a.depth;
					std::string head = esc(a.name, 64);
					std::string kind = esc(a.type, 40) + (a.required ? ", required" : "");
					int hw = measure_text(head, small_mono).width;
					if (cr != nullptr) {
						paint_text(cr, ax, y, head, normal.fg, small_mono);
						paint_text(cr, ax + hw + 8, y, kind, dimmed(normal.fg, 0.6), small, iw - (ax - ix) - hw - 8);
					}
					y += small_h + 2;
					std::string more = esc(a.description, 300);
					if (!a.values.empty())
						more += (more.empty() ? "" : " ") + std::string("(one of: ") + esc(a.values, 300) + ")";
					if (!more.empty())
						put_at(ax + 12, iw - (ax - ix) - 12, more, dimmed(normal.fg, 0.8), small);
				}
				if (t.args_more > 0)
					put_at(ix, iw, "and " + std::to_string(t.args_more) + " more arguments", dimmed(normal.fg, 0.8), small);
			}
			/* (the rows leave out some of a definition's texts, and cut the
			 * longest: said on each, whatever it has) */
			if (pf.arguments_known)
				put_at(ix, iw, "Every word assistants get of it, what it returns included: Show all.",
						dimmed(normal.fg, 0.7), small);
			y += 4;
		}
		row_spans_.push_back({row_y + scroll - list_y, y + scroll - list_y});
	}
	/* The row scrolled through (its header out of view, its body still in
	 * it): its header pinned atop the list, over a band of the well. */
	for (size_t i = 0; cr != nullptr && i < row_spans_.size(); ++i) {
		auto [top, bottom] = row_spans_[i];
		if (top + 3 < scroll && bottom > scroll + line_h + 10) {
			paint_rect(cr, kPad, list_y, w, line_h + 9, color_of(style_.panel.fill));
			paint_rect(cr, kPad, list_y, w, line_h + 9, dimmed(normal.fg, 0.12));
			draw_header(i, list_y + 4);
			tool_hits_.insert(tool_hits_.begin(), {i, Rect{kPad, list_y, w, line_h + 9}});
			break;
		}
	}
	if (pf.tools.empty())
		put_at(kPad + 10, w - 20, "No tools.", dimmed(normal.fg, 0.6), small);
	int content_h = y + scroll - list_y + 2;
	int list_h = std::min(content_h, list_max);
	if (cr != nullptr) {
		cairo_restore(cr);
	} else {
		list_h_ = list_h;
		content_h_ = content_h;
	}
	/* More above or below (rows wholly or partly out of view): a click
	 * there, the wheel, or the selection moves the list. */
	size_t above = 0, below = 0;
	for (const auto &[top, bottom] : row_spans_) {
		if (top < scroll)
			++above;
		if (bottom > scroll + list_h)
			++below;
	}
	if (above > 0 || below > 0) {
		std::string up = above > 0 ? "▲ " + std::to_string(above) + " more" : "";
		std::string down = below > 0 ? "▼ " + std::to_string(below) + " more" : "";
		int ry = list_y + list_h + 2;
		if (!up.empty()) {
			int uw = measure_text(up, small).width;
			above_hit_ = {kPad + w - uw - 8 - (down.empty() ? 0 : measure_text(down, small).width + 16), ry, uw + 8, small_h + 4};
			if (cr != nullptr)
				paint_text(cr, above_hit_.x + 4, ry, up, dimmed(normal.fg, 0.75), small);
		}
		if (!down.empty()) {
			int dw = measure_text(down, small).width;
			below_hit_ = {kPad + w - dw - 8, ry, dw + 8, small_h + 4};
			if (cr != nullptr)
				paint_text(cr, below_hit_.x + 4, ry, down, dimmed(normal.fg, 0.75), small);
		}
		list_h += small_h + 6;
	}
	y = list_y + list_h + kGap;
	if (cr == nullptr)
		wlr_log(WLR_INFO, "wb-ask provider %u%s%s program %d %d tools from %d shown %zu row %zu %d %d", id(),
				pf.tools_changed ? " changed" : "", pf.description_plain.empty() ? "" : " plain",
				program_hit_.x + program_hit_.width / 2, program_hit_.y + program_hit_.height / 2, scroll,
				tools_shown_, tool_hits_.empty() ? size_t{0} : tool_hits_[0].first,
				tool_hits_.empty() ? 0 : tool_hits_[0].second.x + tool_hits_[0].second.width / 2,
				tool_hits_.empty() ? 0 : tool_hits_[0].second.y + tool_hits_[0].second.height / 2);
	if (!pf.note.empty())
		put_at(kPad, w, esc(pf.note, 300), dimmed(normal.fg, 0.75), small);
	return y;
}

/* Each line wrapped at its words, an indented one's rest indented alike. */
void AskCard::wrap_full(int w, size_t rows) {
	const bool anew = w != full_.w;
	if (anew)
		full_ = {w, model_.argument_lines(static_cast<size_t>(-1)), {}, 0};
	FontSpec mono = style_.item_text.font;
	mono.family = "monospace";
	const auto &lines = full_.lines;
	auto indent_of = [](const std::string &line) {
		size_t in = std::min<size_t>(line.find_first_not_of(' '), 24);
		return in < line.size() ? in : 0;
	};
	while (full_.next < lines.size() && (full_.next < kWrapAhead || full_.rows.size() < rows)) {
		/* Those of one indentation together: Pango is set up once for all. */
		const size_t in = indent_of(lines[full_.next]);
		std::string text = lines[full_.next++].substr(in);
		while (full_.next < std::min(lines.size(), kWrapAhead) && indent_of(lines[full_.next]) == in)
			text.append("\n").append(lines[full_.next++], in);
		const std::string pad(in, ' ');
		int pad_w = in > 0 ? measure_text(std::string(in, 'n'), mono).width : 0;
		for (std::string &part : wrap_text(text, mono, w - pad_w))
			full_.rows.push_back(pad + std::move(part));
	}
	if (anew)
		wlr_log(WLR_INFO, "wb-ask wrapped %u rows=%zu", id(), full_.rows.size());
}

std::vector<std::string> AskCard::well_rows(int w, size_t *more) {
	FontSpec mono = style_.item_text.font;
	mono.family = "monospace";
	const AskQuestion &q = model_.question();
	int inner = w - 20;  /* (the well's margins) */
	if (model_.expanded()) {
		wrap_full(inner, model_.scroll() + kExpandedRows + 1);
		const auto &all = full_.rows;
		size_t from = std::min(model_.scroll(), all.size() - std::min(all.size(), kExpandedRows));
		model_.set_scroll(from);
		size_t to = std::min(all.size(), from + kExpandedRows);
		/* (a line not wrapped yet: at least a row) */
		*more = all.size() - to + (full_.lines.size() - full_.next);
		return {all.begin() + static_cast<std::ptrdiff_t>(from), all.begin() + static_cast<std::ptrdiff_t>(to)};
	}
	if (summary_.w != inner) {
		summary_ = {inner, {}};
		for (const std::string &line : q.summary)
			for (std::string &part : wrap_text(AskModel::escaped(line, 400), mono, inner))
				summary_.rows.push_back(std::move(part));
		wlr_log(WLR_INFO, "wb-ask wrapped %u rows=%zu", id(), summary_.rows.size());
	}
	const auto &all = summary_.rows;
	std::vector<std::string> rows(all.begin(), all.begin() +
			static_cast<std::ptrdiff_t>(std::min(all.size(), kSummaryRows)));
	*more = all.size() - rows.size();
	return rows;
}

int AskCard::paint_head(cairo_t *cr, int w) const {
	const FontSpec &font = style_.item_text.font;
	FontSpec title = font;
	title.size_pt = font.size_pt * 13 / 10;
	title.weight = 700;
	FontSpec small = font;
	small.size_pt = std::max(7, font.size_pt * 9 / 10);
	const StateStyle &normal = style_.item.for_state(WidgetState::Normal);
	const AskQuestion &q = model_.question();
	int y = kPad;
	auto put = [&](const std::string &text, const Color &color, const FontSpec &f) {
		int h = measure_text("Ag", f).height;
		for (const std::string &line : wrap_text(text, f, w)) {
			if (cr != nullptr)
				paint_text(cr, kPad, y, line, color, f, w);
			y += h + 2;
		}
	};

	if (q.kind == "ask_private") {
		/* Asking about a private window: who marked it (the compositor's
		 * words), what sharing does; the ask and the window in the well. */
		put("Share a private window?", normal.fg, title);
		y += kGap - 2;
		put(AskModel::escaped(q.reason, 120), normal.fg, font);
		put("Sharing lets this ask's assistant see it, for this ask only.",
				dimmed(normal.fg, 0.8), small);
		if (std::ranges::find(q.scopes, "session") == q.scopes.end())
			put("The system manages the settings here: Waybox asks each time.",
					dimmed(normal.fg, 0.8), small);
	} else if (q.confirm) {
		/* A confirmation: all of it the compositor's words, but the lines
		 * (the settings' keys and values, in the well). */
		bool resume = q.kind == "resume", binding = q.kind == "binding", provider = q.kind == "provider";
		bool portal = q.kind == "portal", offers = portal && q.role == "provider";
		put(resume ? "Resume assistants?" : binding ? "Bind an assistant?"
				: provider ? "Approve a tool provider?" : offers ? "Let an app offer tools to your assistants?" : portal ? "Let an app use your desktop's tools?"
				: "Allow assistants more?", normal.fg, title);
		y += kGap - 2;
		if (resume) {
			/* First what to watch for (a card a program asked for says so, in
			 * the compositor's words: it may be the stopped assistant), then
			 * the line that leads into the list. */
			bool proposed = !q.reason.empty();
			put(proposed ? q.reason : "Until you resume, they may only read.",
					proposed ? normal.fg : dimmed(normal.fg, 0.8), proposed ? font : small);
			put("Resuming gives back:", normal.fg, font);
		} else if (provider) {
			/* (its tools will be offered to assistants, at their levels) */
			put(!q.provider_card.sandbox.empty() ? kSandboxedAdvice
					: q.provider_card.hosted ? "Approve only a script you wrote or trust: Waybox runs it, as you."
					: "Approve only a program you installed and trust: it runs as you.",
					dimmed(normal.fg, 0.8), small);
			put("Assistants may then use its tools, at their levels:", normal.fg, font);
		} else if (portal) {
			/* (a sandboxed app, through the Agent portal: its app id
			 * certain, its name its own words) */
			put(offers ? "A sandboxed app asks to offer tools. You're shown them before any is offered:"
					: "A sandboxed app asks to act as an assistant, at its profile's levels:",
					normal.fg, font);
			put("Allow only an app you're using for this now.", dimmed(normal.fg, 0.8), small);
		} else if (binding) {
			/* (asked for by a program: a settings tool, or an agent itself) */
			put("Bind only an assistant you're setting up yourself.",
					dimmed(normal.fg, 0.8), small);
			put("It gets a token file of its own, and with it:", normal.fg, font);
		} else {
			put("The agent tools settings now allow more:", normal.fg, font);
			/* (it can't know who edited the file: an assistant with a shell
			 * can too; the user's own judgment is the check) */
			put("Allow only a change you made yourself. Otherwise, keep it as is.",
					dimmed(normal.fg, 0.8), small);
		}
	} else {
		/* What it is, in words (the manifest's title, in the user's
		 * language); then the compositor's words and the tool's name, an
		 * identifier, in monospace: always shown, so a title can't hide
		 * which tool it is. */
		put(AskModel::heading_for(q), normal.fg, title);
		y += kGap - 2;
		FontSpec small_mono = small;
		small_mono.family = "monospace";
		const std::string lead = "An assistant asks to use ";
		/* (two fonts on one line: the tool's name cut, never wrapped) */
		if (cr != nullptr) {
			paint_text(cr, kPad, y, lead, dimmed(normal.fg, 0.75), small);
			int lw = measure_text(lead, small).width;
			paint_text(cr, kPad + lw, y, AskModel::escaped(q.tool, 48), dimmed(normal.fg, 0.75), small_mono,
					w - lw);
		}
		y += measure_text("Ag", small).height + 2;
		/* The facts (the user's settings, the approved manifest). */
		std::string who = q.label.empty() ? "An assistant" : "Assistant: " + AskModel::escaped(q.label, 40);
		who += " \xc2\xb7 profile: " + AskModel::escaped(q.profile, 24);
		put(who, normal.fg, font);
		put("Provider: " + AskModel::escaped(q.provider, 48) + " \xc2\xb7 sensitivity: " +
				AskModel::escaped(q.sensitivity, 16), normal.fg, font);
		put(AskModel::escaped(q.provider_id, 80), dimmed(normal.fg, 0.6), small);
		/* What the agent says of itself: a claim, set apart. */
		if (!q.agent_claim.empty()) {
			put("It calls itself \xe2\x80\x9c" + AskModel::escaped(q.agent_claim, 40) +
					"\xe2\x80\x9d (its own word, not checked)", dimmed(normal.fg, 0.65), small);
		}
		/* What it says the call is for: its words too, set apart the same way. */
		if (!q.agent_purpose.empty()) {
			put("It says this is for: \xe2\x80\x9c" +
					AskModel::escaped(q.agent_purpose, 120) + "\xe2\x80\x9d", dimmed(normal.fg, 0.65),
					small);
		}
		if (!q.reason.empty() || q.remote) {
			std::string extra = q.remote ? "Connected from another device. " : "";
			extra += AskModel::escaped(q.reason, 120);
			put(extra, normal.fg, font);
		}
		/* What it takes with it (the compositor's own words; app ids
		 * escaped). */
		if (!q.consequence.empty()) {
			FontSpec bold = font;
			bold.weight = 700;
			put(AskModel::escaped(q.consequence, 200), normal.fg, bold);
		}
	}

	return y;
}

void AskCard::render() {
	if (canvas_ == nullptr)
		return;
	test_slow_draw();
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
	if (model_.provider_rows()) {
		paint_provider(cr, w);
	} else {
		paint_head(cr, w);  /* (where layout() measured it: the well below) */

		/* The arguments: monospace, in a well of their own, never silently cut. */
		size_t more = 0;
		std::vector<std::string> rows = well_rows(w, &more);
		if (rows.empty())
			rows.push_back("(no arguments)");
		paint_rect(cr, kPad, well_y_, w, well_h_, dimmed(normal.fg, 0.08));
		int ry = well_y_ + 8;
		for (const std::string &r : rows) {
			paint_text(cr, kPad + 10, ry, r, normal.fg, mono);  /* (wrapped to fit: never cut) */
			ry += mono_h + 1;
		}
		if (more > 0)
			paint_text(cr, kPad + 10, well_y_ + well_h_ - line_h - 4,
					"\xe2\x80\xa6 " + std::to_string(more) + " more line" + (more == 1 ? "" : "s"),
					dimmed(normal.fg, 0.7), small);
	}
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
	bool live = pause_over_;
	const auto &bs = model_.buttons();
	for (size_t i = 0; i < bs.size(); ++i) {
		const Rect &r = buttons_[i];
		bool focus = has_keys_ && i == model_.focus();  /* (not when the desktop has the keys) */
		if (AskModel::lasting(bs[i])) {
			/* A link: dimmed, underlined when focused or under the pointer;
			 * "·" between them, the lead before the first. */
			std::string label = AskModel::label_for(bs[i], q.timed_for, q.confirm, q.kind);
			Color fg = dimmed(normal.fg, live ? 0.85 : 0.4);
			paint_text(cr, r.x + 4, r.y + 2, label, fg, small);
			if (live && (focus || static_cast<int>(i) == hover_)) {
				TextExtents t = measure_text(label, small);
				paint_rect(cr, r.x + 4, r.y + 2 + t.height, t.width, 1, fg);
			}
			if (i + 1 < bs.size() && AskModel::lasting(bs[i + 1]))
				paint_text(cr, r.x + r.width, r.y + 2, " \u00b7 ", dimmed(normal.fg, 0.5), small);
			if (i == 0 || !AskModel::lasting(bs[i - 1]))
				paint_text(cr, lead_x_, lead_y_, model_.lasting_lead(), dimmed(normal.fg, 0.7), small);
			continue;
		}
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
		bool hovered = static_cast<int>(i) == hover_ && live;
		if (focus && live) {
			paint_fill(cr, r.x, r.y, r.width, r.height, hilite.fill);
			/* (under the pointer too: lighter, framed, as any button answers
			 * the pointer; the fill still says Return presses it) */
			if (hovered) {
				paint_rect(cr, r.x, r.y, r.width, r.height, dimmed(hilite.fg, 0.18));
				Color edge = dimmed(hilite.fg, 0.7);
				cairo_rectangle(cr, r.x + 0.5, r.y + 0.5, r.width - 1.0, r.height - 1.0);
				cairo_set_source_rgba(cr, edge.r / 255.0, edge.g / 255.0, edge.b / 255.0, edge.a / 255.0);
				cairo_set_line_width(cr, 1.0);
				cairo_stroke(cr);
			}
		} else if (hovered) {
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

AskModel::Answer AskCard::on_key(const std::string &name, uint32_t time_msec) {
	bool was_expanded = model_.expanded();
	size_t was_at = model_.scroll();
	AskModel::Answer a = model_.key(name, input_time(time_msec));
	if (!a.given) {
		/* (a provider's rows: the selection kept in view, a row unfolded) */
		if (model_.provider_rows())
			follow_selection_ = name == "Up" || name == "Down";
		if (model_.provider_rows() && !was_expanded && name == "space")
			wlr_log(WLR_INFO, "wb-ask tool %u %zu %s", id(), model_.tool_selected(),
					model_.tool_open(model_.tool_selected()) ? "open" : "closed");
		if (model_.expanded() != was_expanded || model_.provider_rows())
			layout();
		else
			render();
		if (model_.scroll() != was_at)
			wlr_log(WLR_INFO, "wb-ask scroll %u %zu", id(), model_.scroll());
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

void AskCard::scroll_list(int by) {
	int to = std::clamp(scroll_px_ + by, 0, std::max(0, content_h_ - list_h_));
	if (to == scroll_px_)
		return;
	scroll_px_ = to;
	wlr_log(WLR_INFO, "wb-ask scroll %u %d", id(), scroll_px_);
	layout();
}

bool AskCard::on_scroll(double x, double y, double delta) {
	if (!contains(x, y) || !(model_.provider_rows() || model_.expanded()))
		return false;
	if (model_.expanded()) {
		/* (three lines a notch, down to where the text ends) */
		auto by = static_cast<std::ptrdiff_t>(std::lround(delta / 5));
		auto from = static_cast<std::ptrdiff_t>(model_.scroll());
		model_.set_scroll(static_cast<size_t>(std::max<std::ptrdiff_t>(0, from + by)));
		render();
		wlr_log(WLR_INFO, "wb-ask scroll %u %zu", id(), model_.scroll());
		return true;
	}
	/* (a wheel notch is about 15: three lines' worth of the list) */
	scroll_list(static_cast<int>(delta * 3));
	return true;
}

AskModel::Answer AskCard::on_press(double x, double y, uint32_t time_msec) {
	/* A provider's card: its program and its tools unfold; its list
	 * scrolls. None of it answers. */
	if (model_.provider_rows()) {
		double lx = x - rect_.x, ly = y - rect_.y;
		if (inside(above_hit_, lx, ly) || inside(below_hit_, lx, ly)) {
			scroll_list((inside(above_hit_, lx, ly) ? -1 : 1) * std::max(list_h_ * 3 / 4, 20));
			return {};
		}
		if (inside(program_hit_, lx, ly)) {
			model_.toggle_program();
			wlr_log(WLR_INFO, "wb-ask program %u %s", id(), model_.program_open() ? "open" : "closed");
			layout();
			return {};
		}
		for (const auto &[i, r] : tool_hits_)
			if (inside(r, lx, ly)) {
				model_.toggle_tool(i);
				wlr_log(WLR_INFO, "wb-ask tool %u %zu %s", id(), i, model_.tool_open(i) ? "open" : "closed");
				layout();
				return {};
			}
	}
	int b = button_at(x, y);
	if (b < 0)
		return {};
	bool was_expanded = model_.expanded();
	AskModel::Answer a = model_.press(static_cast<size_t>(b), input_time(time_msec));
	if (!a.given && model_.expanded() != was_expanded)
		layout();
	return a;
}

}  // namespace wb
