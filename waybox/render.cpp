/*
 * Cairo/Pango painting primitives. Depends on cairo + pango (+ glib via pango),
 * but NOT on wlroots, so it links into the standalone pixel test.
 */
#include <cstdlib>
#include "waybox/render.hpp"

#include <cmath>

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include <pango/pangocairo.h>

namespace wb {

namespace {

void set_source(cairo_t *cr, const Color &c) {
	cairo_set_source_rgba(cr, c.r / 255.0, c.g / 255.0, c.b / 255.0,
			c.a / 255.0);
}

PangoLayout *make_layout(cairo_t *cr, std::string_view text,
		const FontSpec &font) {
	PangoLayout *layout = pango_cairo_create_layout(cr);
	PangoFontDescription *desc = pango_font_description_new();
	pango_font_description_set_family(desc, font.family.c_str());
	pango_font_description_set_weight(desc, static_cast<PangoWeight>(font.weight));
	if (font.italic)
		pango_font_description_set_style(desc, PANGO_STYLE_ITALIC);
	if (font.width != 100) {
		/* Pango's stretches, by the percent each stands for. */
		static const int percent[] = {50, 63, 75, 87, 100, 113, 125, 150, 200};
		int best = 4;
		for (int i = 0; i < 9; ++i)
			if (std::abs(percent[i] - font.width) < std::abs(percent[best] - font.width))
				best = i;
		pango_font_description_set_stretch(desc, static_cast<PangoStretch>(best));
	}
	pango_font_description_set_size(desc, font.size_pt * PANGO_SCALE);
	pango_layout_set_font_description(layout, desc);
	pango_font_description_free(desc);

	const std::string owned(text);
	pango_layout_set_text(layout, owned.c_str(), static_cast<int>(owned.size()));
	return layout;
}

}  // namespace

TextExtents measure_text(std::string_view text, const FontSpec &font) {
	cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
	cairo_t *cr = cairo_create(surface);
	PangoLayout *layout = make_layout(cr, text, font);

	int w = 0;
	int h = 0;
	pango_layout_get_pixel_size(layout, &w, &h);

	g_object_unref(layout);
	cairo_destroy(cr);
	cairo_surface_destroy(surface);
	return TextExtents{w, h};
}

Color mix(Color a, Color b, double t) {
	auto m = [t](uint8_t x, uint8_t y) {
		return static_cast<uint8_t>(x + (y - x) * t);
	};
	return {m(a.r, b.r), m(a.g, b.g), m(a.b, b.b), m(a.a, b.a)};
}

Color color_of(const Paint &p) {
	if (const auto *s = std::get_if<SolidPaint>(&p))
		return s->color;
	if (const auto *g = std::get_if<GradientPaint>(&p))
		return mix(g->from, g->to, 0.5);
	return {128, 128, 128, 255};
}

double lightness(Color c) {
	return (0.2126 * c.r + 0.7152 * c.g + 0.0722 * c.b) / 255.0;
}

std::vector<std::string> wrap_text(std::string_view text, const FontSpec &font, int max_width) {
	/* Pango shapes each paragraph once and says how wide its clusters are;
	 * the rows are broken by that. (Its own wrapping would break a command's
	 * "--option" after the dashes, and its time grows with the square of a
	 * paragraph's length: a second for 60 KB without a space.) */
	std::vector<std::string> rows;
	cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
	cairo_t *cr = cairo_create(surface);
	PangoLayout *layout = make_layout(cr, "", font);
	pango_layout_set_single_paragraph_mode(layout, TRUE);
	std::vector<int> widths;  /* (by the byte each cluster starts at; -1 inside one) */
	auto shape = [&](std::string_view line) {
		pango_layout_set_text(layout, line.data(), static_cast<int>(line.size()));
		widths.assign(line.size(), -1);
		PangoLayoutIter *it = pango_layout_get_iter(layout);
		do {
			size_t i = static_cast<size_t>(pango_layout_iter_get_index(it));
			if (pango_layout_iter_get_run_readonly(it) == nullptr || i >= widths.size())
				continue;  /* (the line's end) */
			PangoRectangle r;
			pango_layout_iter_get_cluster_extents(it, nullptr, &r);
			widths[i] = std::max(widths[i], 0) + r.width;
		} while (pango_layout_iter_next_cluster(it));
		pango_layout_iter_free(it);
	};
	const int64_t most = max_width > 0 ? int64_t{max_width} * PANGO_SCALE : INT64_MAX;
	/* A row to `next` added; how far it went. On its own it may be a little
	 * wider than its clusters were together (kerned, or joined, across the
	 * break): then it ends earlier. */
	PangoLayout *alone = make_layout(cr, "", font);
	pango_layout_set_single_paragraph_mode(alone, TRUE);
	auto add = [&](std::string_view line, size_t from, size_t next) {
		for (;;) {
			std::string_view row = line.substr(from, next - from);
			if (max_width > 0)  /* (spaces at its end may reach past the width) */
				row = row.substr(0, row.find_last_not_of(' ') + 1);
			if (max_width <= 0 || row.empty()) {
				rows.emplace_back(row);
				return next;
			}
			int w = 0;
			pango_layout_set_text(alone, row.data(), static_cast<int>(row.size()));
			pango_layout_get_pixel_size(alone, &w, nullptr);
			size_t space = row.rfind(' ');
			size_t before = from + row.size();
			do
				--before;
			while (before > from && widths[before] < 0);
			if (w <= max_width || before <= from) {
				rows.emplace_back(row);
				return next;
			}
			next = space != std::string_view::npos && row.find_first_not_of(' ') < space
					? from + space + 1 : before;
		}
	};

	for (size_t at = 0; at <= text.size();) {
		size_t end = std::min(text.find('\n', at), text.size());
		std::string_view line = text.substr(at, end - at);
		at = end + 1;
		if (line.empty()) {
			rows.emplace_back();
			continue;
		}
		shape(line);
		size_t row = 0, space = 0;  /* where the row starts; after its last space (0: none) */
		bool word = false;  /* (it has more than spaces) */
		int64_t width = 0;
		auto measure = [&](size_t to) {
			width = 0;
			for (size_t k = row; k < to; ++k)
				width += std::max(widths[k], 0);
		};
		for (size_t i = 0; i < line.size(); ++i) {
			if (widths[i] < 0)
				continue;
			if (line[i] == ' ') {
				width += widths[i];
				if (word)
					space = i + 1;
				continue;
			}
			if (width + widths[i] > most && i > row) {
				/* At its last space, else (a word wider than the row)
				 * here; what's after the break is counted again. */
				row = add(line, row, space > row ? space : i);
				measure(i);
			}
			word = true;
			width += widths[i];
			if (width > most && i > row) {  /* (the rest of its word doesn't fit either) */
				row = add(line, row, i);
				measure(i + 1);
			}
		}
		while ((row = add(line, row, line.size())) < line.size())
			;
	}
	g_object_unref(alone);
	g_object_unref(layout);
	cairo_destroy(cr);
	cairo_surface_destroy(surface);
	return rows;
}

void paint_rect(cairo_t *cr, double x, double y, double w, double h,
		const Color &color) {
	set_source(cr, color);
	cairo_rectangle(cr, x, y, w, h);
	cairo_fill(cr);
}

void paint_texture(cairo_t *cr, double x, double y, double w, double h,
		const Texture &texture) {
	if (texture.type == TextureType::Gradient) {
		cairo_pattern_t *grad = cairo_pattern_create_linear(x, y, x, y + h);
		const Color &a = texture.color;
		const Color &b = texture.color_to;
		cairo_pattern_add_color_stop_rgba(grad, 0.0, a.r / 255.0, a.g / 255.0,
				a.b / 255.0, a.a / 255.0);
		cairo_pattern_add_color_stop_rgba(grad, 1.0, b.r / 255.0, b.g / 255.0,
				b.b / 255.0, b.a / 255.0);
		cairo_set_source(cr, grad);
		cairo_rectangle(cr, x, y, w, h);
		cairo_fill(cr);
		cairo_pattern_destroy(grad);
		return;
	}
	paint_rect(cr, x, y, w, h, texture.color);
}

namespace {

void rounded_path(cairo_t *cr, double x, double y, double w, double h, double r) {
	r = std::max(0.0, std::min(r, std::min(w, h) / 2));
	cairo_new_sub_path(cr);
	if (r <= 0) {
		cairo_rectangle(cr, x, y, w, h);
		return;
	}
	cairo_arc(cr, x + w - r, y + r, r, -M_PI / 2, 0);
	cairo_arc(cr, x + w - r, y + h - r, r, 0, M_PI / 2);
	cairo_arc(cr, x + r, y + h - r, r, M_PI / 2, M_PI);
	cairo_arc(cr, x + r, y + r, r, M_PI, 3 * M_PI / 2);
	cairo_close_path(cr);
}

}  // namespace

void paint_panel(cairo_t *cr, double w, double h, const Surface &panel) {
	const Border &bd = panel.border;
	double r = bd.radius;
	cairo_save(cr);
	if (bd.width > 0) {
		rounded_path(cr, 0, 0, w, h, r);
		cairo_clip(cr);
		paint_rect(cr, 0, 0, w, h, bd.color);
		cairo_reset_clip(cr);
	}
	double b = bd.width;
	rounded_path(cr, b, b, w - 2 * b, h - 2 * b, std::max(0.0, r - b));
	cairo_clip(cr);
	paint_fill(cr, b, b, w - 2 * b, h - 2 * b, panel.fill);
	cairo_restore(cr);
}

void paint_fill(cairo_t *cr, double x, double y, double w, double h,
		const Paint &paint) {
	if (const auto *s = std::get_if<SolidPaint>(&paint)) {
		paint_rect(cr, x, y, w, h, s->color);
	} else if (const auto *g = std::get_if<GradientPaint>(&paint)) {
		paint_texture(cr, x, y, w, h,
				Texture{TextureType::Gradient, g->from, g->to});
	} else if (const auto *img = std::get_if<ImagePaint>(&paint)) {
		/* CPU renderer can't load images yet: use the safe fallback colour. */
		paint_rect(cr, x, y, w, h, img->fallback);
	} else if (const auto *sh = std::get_if<ShaderPaint>(&paint)) {
		/* Shaders need a GPU backend; draw the safe fallback colour. */
		paint_rect(cr, x, y, w, h, sh->fallback);
	}
}

void paint_text(cairo_t *cr, double x, double y, std::string_view text,
		const Color &color, const FontSpec &font, int max_width) {
	PangoLayout *layout = make_layout(cr, text, font);
	if (max_width > 0) {
		pango_layout_set_width(layout, max_width * PANGO_SCALE);
		pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
	}
	set_source(cr, color);
	cairo_move_to(cr, x, y);
	pango_cairo_show_layout(cr, layout);
	g_object_unref(layout);
}

}  // namespace wb
