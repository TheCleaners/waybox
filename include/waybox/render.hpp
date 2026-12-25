#ifndef WB_RENDER_HPP
#define WB_RENDER_HPP

#include <string>
#include <string_view>
#include <vector>

#include <cairo.h>

#include "waybox/theme.hpp"
#include "waybox/widget.hpp"

namespace wb {

/*
 * Cairo/Pango painting primitives for compositor-drawn chrome. These operate on
 * a caller-supplied cairo_t (already scaled to the output) in logical pixels;
 * they have no wlroots dependency, so they can be pixel-tested in isolation
 * (test/render_test.cpp). The scene/buffer plumbing lives in scene_buffer.cpp.
 *
 * FontSpec lives in theme.hpp (the pure styling vocabulary).
 */

struct TextExtents {
	int width = 0;
	int height = 0;
};

/* Measure one line of text in logical pixels (uses a throwaway context). */
TextExtents measure_text(std::string_view text, const FontSpec &font);

/* Fill a rectangle with a solid colour (alpha respected). */
void paint_rect(cairo_t *cr, double x, double y, double w, double h,
		const Color &color);

/* Fill a rectangle with a texture: solid, or a vertical gradient from
 * color -> color_to. */
void paint_texture(cairo_t *cr, double x, double y, double w, double h,
		const Texture &texture);

/* Fill a rectangle with a wb::Paint. This is the CPU rasteriser, so it draws
 * solid and gradient paints directly and falls back to the carried solid colour
 * for image/shader paints (which need a GPU backend) — always safe to call. */
void paint_fill(cairo_t *cr, double x, double y, double w, double h,
		const Paint &paint);

/* An on-screen display's panel, w x h at (0, 0): its border, then its fill
 * inside, both with the corners rounded to panel.border.radius (outside
 * them left clear). Its opacity isn't applied here (the scene does that). */
void paint_panel(cairo_t *cr, double w, double h, const Surface &panel);

/* `a` toward `b` by t (0..1), each channel. */
Color mix(Color a, Color b, double t);
/* A paint's main color: a solid's, a gradient's middle, else gray. */
Color color_of(const Paint &p);
/* How light a color is, 0..1. */
double lightness(Color c);

/* Text as lines that each fit `max_width` (logical px): broken at spaces,
 * a word wider than that between its characters (what's drawn as one,
 * never inside); each '\n' starts another; at least one line. Only spaces
 * at a line's end are left out. */
std::vector<std::string> wrap_text(std::string_view text, const FontSpec &font, int max_width);

/* Draw one line of text with its top-left at (x, y). */
/* max_width > 0: cut the text to that width with an ellipsis. */
void paint_text(cairo_t *cr, double x, double y, std::string_view text,
		const Color &color, const FontSpec &font, int max_width = 0);

}  // namespace wb

#endif /* WB_RENDER_HPP */
