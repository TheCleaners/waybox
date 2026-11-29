#ifndef WB_TITLEBAR_DRAW_HPP
#define WB_TITLEBAR_DRAW_HPP

/*
 * Drawing a window's titlebar with Cairo: the same code for Waybox's frames
 * and wbconf's previews, so the preview is what windows look like. No
 * wlroots; the caller provides the Cairo context.
 */
#include <optional>
#include <cairo.h>
#include <string>
#include <vector>

#include "waybox/frame.hpp"
#include "waybox/style.hpp"

namespace wb {

struct TitlebarState {
	std::string title;
	bool maximized = false;
	bool shaded = false;
	bool omnipresent = false;
	cairo_surface_t *icon = nullptr;  /* the window icon (N), or a glyph */
	int hovered = -1, pressed = -1;   /* button indices */
};

/* rc.xml's <titlebar> sizes, in pixels; unset, each follows the theme and
 * the label's font. (A negative padding or grab, or a button under 1, is
 * as unset.) */
struct TitlebarSizes {
	std::optional<int> pad_y;        /* vertical padding per side */
	std::optional<int> button_size;  /* a button's square edge (else 2/3 of the bar) */
	std::optional<int> resize_grab;  /* the invisible resize border's width */
};

/* A frame's metrics from the theme and the titlebar settings. */
FrameMetrics frame_metrics_for(const Theme &theme, const FrameStyle &style,
		const TitlebarSizes &sizes = {});

/* The titlebar of a frame `outer_w` wide, drawn at (0, 0): fill, title,
 * buttons in `buttons` order (the first `left` on the left). */
void draw_titlebar(cairo_t *cr, int outer_w, const FrameMetrics &m, const FrameStyle &s,
		const std::vector<FrameButton> &buttons, int left, const TitlebarState &st);

/* A whole sample window at (x, y): border, titlebar and a client area of
 * client_w x client_h (filled with `client`). For previews. */
void draw_frame_sample(cairo_t *cr, double x, double y, int client_w, int client_h,
		const FrameMetrics &m, const FrameStyle &s, const std::vector<FrameButton> &buttons,
		int left, const TitlebarState &st, const Color &client);

/* A button glyph centred in `r`; `on` is its state (maximized, rolled up,
 * on all desktops). */
void paint_button_glyph(cairo_t *cr, const Rect &r, FrameButton kind, bool on,
		const Color &fg);
/* `icon` scaled to fit `r`, keeping its aspect ratio. */
void paint_icon(cairo_t *cr, const Rect &r, cairo_surface_t *icon);

}  // namespace wb

#endif
