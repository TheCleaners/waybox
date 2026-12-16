#include "waybox/desktop_popup.hpp"

#include <algorithm>
#include <cmath>
#include <format>

#include <cairo.h>

#include "waybox/icon_loader.hpp"
#include "waybox/render.hpp"
#include "waybox/script_ui.hpp"
#include "waybox/server.h"
#include "waybox/session_lock.h"

namespace wb {

DesktopPopup::DesktopPopup(struct wb_server *server, const SwitcherStyle &style)
	: server_(server), style_(style) {
	tree_ = wlr_scene_tree_create(&server_->scene->tree);
	timer_ = wl_event_loop_add_timer(server_->wl_event_loop, [](void *data) {
		static_cast<DesktopPopup *>(data)->hide();
		return 0;
	}, this);
}

DesktopPopup::~DesktopPopup() {
	if (timer_ != nullptr)
		wl_event_source_remove(timer_);
	canvases_.clear();
	if (tree_ != nullptr)
		wlr_scene_node_destroy(&tree_->node);
}

void DesktopPopup::hide() {
	if (canvases_.empty())
		return;
	canvases_.clear();
	level_id_.clear();
	wlr_log(WLR_INFO, "wb-desktop-popup hidden");
}

void DesktopPopup::show(const std::string &label, int duration_ms) {
	/* The monitor under the pointer. */
	int cx = static_cast<int>(server_->cursor->cursor->x);
	int cy = static_cast<int>(server_->cursor->cursor->y);
	struct wlr_output *output =
			wlr_output_layout_output_at(server_->output_layout, cx, cy);
	if (output == nullptr)
		output = wlr_output_layout_get_center_output(server_->output_layout);
	show_on(output, label, duration_ms);
}

void DesktopPopup::show_on(struct wlr_output *output, const std::string &label,
		int duration_ms) {
	show_on_each({output}, label, duration_ms);
}

void DesktopPopup::show_on_each(const std::vector<struct wlr_output *> &outputs,
		const std::string &label, int duration_ms, std::optional<Pager> pager) {
	if (duration_ms <= 0 || session_locked(server_))
		return;
	canvases_.clear();
	int shown = 0;
	for (struct wlr_output *output : outputs)
		if (output != nullptr && add_on(output, label, pager))
			++shown;
	if (shown == 0)
		return;
	/* Above windows and panels; a lock screen stays above everything. */
	wlr_scene_node_raise_to_top(&tree_->node);
	session_lock_keep_on_top(server_);
	wl_event_source_timer_update(timer_, duration_ms);
	if (pager)
		wlr_log(WLR_INFO, "wb-desktop-popup %s on %d pager %d/%d", label.c_str(), shown,
				pager->current.number(), pager->count);
	else
		wlr_log(WLR_INFO, "wb-desktop-popup %s on %d", label.c_str(), shown);
}

void DesktopPopup::show_level(const Level &l, int duration_ms) {
	if (duration_ms <= 0 || session_locked(server_))
		return;
	int cx = static_cast<int>(server_->cursor->cursor->x);
	int cy = static_cast<int>(server_->cursor->cursor->y);
	struct wlr_output *output = wlr_output_layout_output_at(server_->output_layout, cx, cy);
	if (output == nullptr)
		output = wlr_output_layout_get_center_output(server_->output_layout);
	canvases_.clear();
	if (output == nullptr || !add_level_on(output, l))
		return;
	wlr_scene_node_raise_to_top(&tree_->node);
	session_lock_keep_on_top(server_);
	wl_event_source_timer_update(timer_, duration_ms);
	if (l.level)
		wlr_log(WLR_INFO, "wb-desktop-popup %s level %ld%%%s (%d px)", l.label.c_str(),
				std::lround(*l.level * 100), icon_ ? " icon" : "", level_w_);
	else
		wlr_log(WLR_INFO, "wb-desktop-popup %s%s (%d px)", l.label.c_str(), icon_ ? " icon" : "",
				level_w_);
}

namespace {

/* A themed icon's name (or file) that's drawn in the text's color. */
bool symbolic(const std::string &icon) {
	return icon.find("-symbolic") != std::string::npos;
}

}  // namespace

/* The level OSD:
 *
 *   [icon]  Label               60%
 *           ██████████████░░░░░░░░
 *
 * The icon as tall as both rows; the bar a third of a text line tall (at
 * least 4 px), at least 220 px wide; the percentage dimmed, room kept for
 * the widest it can say (as wide every time). */
bool DesktopPopup::add_level_on(struct wlr_output *output, const Level &l) {
	struct wlr_box box = {};
	wlr_output_layout_get_box(server_->output_layout, output, &box);
	if (box.width <= 0 || box.height <= 0)
		return false;
	const float scale = output->scale > 0 ? output->scale : 1.0f;
	const FontSpec &font = style_.item_text.font;
	FontSpec small = font;
	small.size_pt = font.size_pt * 9 / 10;
	const TextExtents text = measure_text(l.label, font);
	const int line_h = measure_text("Ag", font).height;
	const int pad_x = std::max(style_.panel.padding.left, 8) * 2;
	const int pad_y = std::max(style_.panel.padding.top, 6) * 2;
	const bool has_level = l.level.has_value();
	const double max = std::max(l.max, 1.0);
	const int bar_h = std::max(line_h / 3, 4);
	const int row_gap = 8;
	const int rows_h = (l.label.empty() ? 0 : line_h) + (has_level ? bar_h : 0) +
			(!l.label.empty() && has_level ? row_gap : 0);
	/* Its icon: loaded once for its name and size, kept for the next. */
	const int icon_px = l.icon.empty() ? 0 : std::max(rows_h, 24);
	const int want_px = static_cast<int>(std::ceil(icon_px * scale));
	if (l.icon.empty()) {
		icon_ = {};
		icon_name_.clear();
	} else if (l.icon != icon_name_ || want_px != icon_px_) {
		icon_ = load_themed_icon(l.icon, icon_theme(), want_px);
		icon_name_ = l.icon;
		icon_px_ = want_px;
		if (!icon_)
			wlr_log(WLR_INFO, "wb-desktop-popup no icon %s", l.icon.c_str());
	}
	const int icon_w = icon_ ? icon_px + 14 : 0;
	const std::string widest = std::format("{}%", std::lround(max * 100));
	const int pct_w = has_level ? measure_text(widest, small).width : 0;
	const int beside = !l.label.empty() && pct_w > 0 ? pct_w + 16 : 0;
	const int content_w = std::max({text.width + beside, has_level ? 220 : 0});
	int w = icon_w + content_w + 2 * pad_x;
	if (!l.id.empty() && l.id == level_id_)
		w = std::max(w, level_w_);
	w = std::min(w, std::max(box.width - 40, 80));
	level_id_ = l.id;
	level_w_ = w;
	int h = std::max(rows_h, icon_ ? icon_px : 0) + 2 * pad_y;
	int x = box.x + (box.width - w) / 2;
	int y = osd_y(style_.position, box.y, box.height, h);

	auto canvas = std::make_unique<SceneCanvas>(tree_, w, h, scale);
	canvas->set_position(x, y);
	cairo_t *cr = canvas->cr();
	paint_panel(cr, w, h, style_.panel);
	const StateStyle &st = style_.item.for_state(WidgetState::Normal);
	if (icon_) {
		int iw = cairo_image_surface_get_width(icon_.get());
		int ih = cairo_image_surface_get_height(icon_.get());
		if (iw > 0 && ih > 0) {
			double s = static_cast<double>(icon_px) / std::max(iw, ih);
			cairo_save(cr);
			cairo_translate(cr, pad_x, (h - icon_px) / 2.0);
			cairo_scale(cr, s, s);
			if (symbolic(l.icon)) {
				/* (a symbolic icon is a shape: in the text's color, as GTK
				 * draws them, so a dark theme's isn't dark on dark) */
				cairo_set_source_rgba(cr, st.fg.r / 255.0, st.fg.g / 255.0, st.fg.b / 255.0,
						st.fg.a / 255.0);
				cairo_mask_surface(cr, icon_.get(), 0, 0);
			} else {
				cairo_set_source_surface(cr, icon_.get(), 0, 0);
				cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
				cairo_paint(cr);
			}
			cairo_restore(cr);
		}
	}
	const int left = pad_x + icon_w;
	const int right = w - pad_x;
	int ty = (h - rows_h) / 2;
	if (!l.label.empty()) {
		paint_text(cr, left, ty, l.label, st.fg, font, right - left - beside);
		ty += line_h + row_gap;
	}
	if (has_level) {
		const double v = std::clamp(*l.level, 0.0, max);
		Color dim = st.fg;
		dim.a = static_cast<uint8_t>(dim.a * 0.7);
		std::string pct = std::format("{}%", std::lround(v * 100));
		TextExtents pt = measure_text(pct, small);
		/* Beside the label; without one, after the bar. */
		int pct_y = l.label.empty() ? ty + (bar_h - pt.height) / 2
				: ty - line_h - row_gap + (line_h - pt.height) / 2;
		int bar_w = right - left - (l.label.empty() ? pct_w + 12 : 0);
		paint_text(cr, right - pt.width, pct_y, pct, dim, small);
		/* The track: the text's color, faint; the level: the theme's
		 * highlight (the desktop popup's shown desktop), or the text's
		 * color where that's too like the panel; past 100%, the warning
		 * color, after a mark. */
		Color track = st.fg;
		track.a = static_cast<uint8_t>(track.a * 0.22);
		paint_rect(cr, left, ty, bar_w, bar_h, track);
		const LevelBar bar = level_bar(bar_w, v, max);
		Color on = color_of(style_.pager_on);
		if (std::abs(lightness(on) - lightness(color_of(style_.panel.fill))) < 0.2)
			on = st.fg;
		paint_rect(cr, left, ty, bar.fill, bar_h, on);
		if (bar.mark > 0) {
			if (bar.boost > 0)
				paint_rect(cr, left + bar.mark, ty, bar.boost, bar_h, boost_color(on));
			paint_rect(cr, left + bar.mark - 1, ty - 2, 2, bar_h + 4, dim);
		}
	}
	canvas->commit();
	wlr_scene_buffer_set_opacity(canvas->node(),
			static_cast<float>(std::clamp(style_.panel.opacity, 0.1, 1.0)));
	canvases_.push_back(std::move(canvas));
	return true;
}

/* The label in the middle (or as the OSD's position says) of `output`;
 * with a pager, its squares in a row before it. */
bool DesktopPopup::add_on(struct wlr_output *output, const std::string &label,
		const std::optional<Pager> &pager) {
	level_id_.clear();
	struct wlr_box box = {};
	wlr_output_layout_get_box(server_->output_layout, output, &box);
	if (box.width <= 0 || box.height <= 0)
		return false;

	const TextExtents text = measure_text(label, style_.item_text.font);
	const int pad_x = std::max(style_.panel.padding.left, 8) * 2;
	const int pad_y = std::max(style_.panel.padding.top, 6) * 2;
	/* The squares: as tall as the text, a border-width (at least 2 px)
	 * apart, then the label after a gap; at most as many as fit. */
	const int line = std::max(style_.panel.border.width, 1);
	const int cell = std::max(text.height, 8);
	const int gap = std::max(line, 2) + 1;
	int cells = pager ? std::clamp(pager->count, 0, 64) : 0;
	int strip = cells > 0 ? cells * cell + (cells - 1) * gap + pad_x : 0;
	int w = std::min(strip + text.width + 2 * pad_x, std::max(box.width - 40, 80));
	int h = text.height + 2 * pad_y;
	int x = box.x + (box.width - w) / 2;
	int y = osd_y(style_.position, box.y, box.height, h);

	auto canvas = std::make_unique<SceneCanvas>(tree_, w, h,
			output->scale > 0 ? output->scale : 1.0f);
	canvas->set_position(x, y);
	cairo_t *cr = canvas->cr();
	paint_panel(cr, w, h, style_.panel);
	const StateStyle &st = style_.item.for_state(WidgetState::Normal);
	if (cells > 0) {
		int x0 = pad_x, y0 = (h - cell) / 2;
		for (int i = 0; i < cells; ++i) {
			int cx = x0 + i * (cell + gap);
			paint_rect(cr, cx, y0, cell, cell, style_.panel.border.color);
			paint_fill(cr, cx + line, y0 + line, cell - 2 * line, cell - 2 * line,
					i == pager->current.index ? style_.pager_on : style_.pager_off);
		}
	}
	int text_x = cells > 0 ? pad_x + strip : (w - text.width) / 2;
	paint_text(cr, text_x, (h - text.height) / 2, label, st.fg, style_.item_text.font);
	canvas->commit();
	wlr_scene_buffer_set_opacity(canvas->node(),
			static_cast<float>(std::clamp(style_.panel.opacity, 0.1, 1.0)));
	/* Only shown: a click there reaches what's under it (ClickToKill's
	 * hint is over the windows it picks from). */
	canvas->node()->point_accepts_input = [](struct wlr_scene_buffer *, double *, double *) {
		return false;
	};
	canvases_.push_back(std::move(canvas));
	return true;
}

}  // namespace wb
