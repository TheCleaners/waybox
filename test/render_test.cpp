#include "wb_test.hpp"

#include <time.h>

#include <algorithm>
#include <iterator>
#include <string>
#include <vector>

#include <glib.h>

#include "waybox/render.hpp"

#include <cairo.h>

namespace {

/* Read a pixel from an ARGB32 cairo surface as (r,g,b,a), un-premultiplied
 * enough for solid-colour checks. */
struct Px {
	int r, g, b, a;
};

Px pixel_at(cairo_surface_t *s, int x, int y) {
	cairo_surface_flush(s);
	const unsigned char *data = cairo_image_surface_get_data(s);
	int stride = cairo_image_surface_get_stride(s);
	const uint32_t *row = reinterpret_cast<const uint32_t *>(data + y * stride);
	uint32_t p = row[x];  /* CAIRO_FORMAT_ARGB32: 0xAARRGGBB (native endian) */
	int a = (p >> 24) & 0xff;
	int r = (p >> 16) & 0xff;
	int g = (p >> 8) & 0xff;
	int b = p & 0xff;
	return Px{r, g, b, a};
}

cairo_t *make(cairo_surface_t **out, int w, int h) {
	*out = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
	return cairo_create(*out);
}

}  // namespace

WB_TEST(paint_rect_fills_solid_color) {
	cairo_surface_t *s;
	cairo_t *cr = make(&s, 20, 20);
	wb::paint_rect(cr, 0, 0, 20, 20, wb::Color{200, 100, 50, 255});
	Px p = pixel_at(s, 10, 10);
	WB_CHECK(p.r == 200 && p.g == 100 && p.b == 50 && p.a == 255);
	cairo_destroy(cr);
	cairo_surface_destroy(s);
}

WB_TEST(paint_rect_only_covers_its_area) {
	cairo_surface_t *s;
	cairo_t *cr = make(&s, 40, 40);
	wb::paint_rect(cr, 10, 10, 10, 10, wb::Color{255, 0, 0, 255});
	WB_CHECK(pixel_at(s, 15, 15).r == 255);  /* inside */
	WB_CHECK(pixel_at(s, 0, 0).a == 0);      /* outside stays transparent */
	cairo_destroy(cr);
	cairo_surface_destroy(s);
}

WB_TEST(paint_texture_gradient_varies_top_to_bottom) {
	cairo_surface_t *s;
	cairo_t *cr = make(&s, 10, 100);
	wb::Texture tex;
	tex.type = wb::TextureType::Gradient;
	tex.color = wb::Color{0, 0, 0, 255};
	tex.color_to = wb::Color{255, 255, 255, 255};
	wb::paint_texture(cr, 0, 0, 10, 100, tex);
	Px top = pixel_at(s, 5, 2);
	Px bottom = pixel_at(s, 5, 97);
	WB_CHECK(top.r < 64);        /* near black at the top */
	WB_CHECK(bottom.r > 192);    /* near white at the bottom */
	cairo_destroy(cr);
	cairo_surface_destroy(s);
}

WB_TEST(measure_text_is_positive_for_nonempty) {
	wb::TextExtents e = wb::measure_text("Waybox", wb::FontSpec{});
	WB_CHECK(e.width > 0);
	WB_CHECK(e.height > 0);
	/* a longer string is wider */
	wb::TextExtents longer = wb::measure_text("Waybox Waybox", wb::FontSpec{});
	WB_CHECK(longer.width > e.width);
}

WB_TEST(wrap_text_fits_and_keeps_every_character) {
	wb::FontSpec f;
	std::string text = "Approve to run it; its arguments are shown next, before any is offered: "
			"/home/someone/a/very/long/path/without/any/spaces/in/it/at/all/echo_provider.py";
	int width = wb::measure_text("Approve to run it; its", f).width;
	auto lines = wb::wrap_text(text, f, width);
	WB_CHECK(lines.size() > 3);
	std::string joined;
	for (const std::string &l : lines) {
		WB_CHECK(wb::measure_text(l, f).width <= width);  /* (each fits) */
		joined += l;
	}
	/* Nothing lost but the spaces it broke at. */
	std::string no_spaces;
	for (char c : text)
		if (c != ' ')
			no_spaces += c;
	std::string joined_no_spaces;
	for (char c : joined)
		if (c != ' ')
			joined_no_spaces += c;
	WB_CHECK(joined_no_spaces == no_spaces);
	/* Broken at words where it can: the first line ends a word. */
	WB_CHECK(lines[0] == "Approve to run it; its");
	/* Short text, empty text: one line. */
	WB_CHECK(wb::wrap_text("Waybox", f, 1000) == std::vector<std::string>{"Waybox"});
	WB_CHECK(wb::wrap_text("", f, 100) == std::vector<std::string>{""});
	/* Multibyte characters are never split. */
	auto accents = wb::wrap_text("\u00e9\u00e9\u00e9\u00e9\u00e9\u00e9\u00e9\u00e9", f,
			wb::measure_text("\u00e9\u00e9", f).width);
	WB_CHECK(accents.size() > 1);
	for (const std::string &l : accents)
		WB_CHECK(!l.empty() && g_utf8_validate(l.data(), static_cast<gssize>(l.size()), nullptr));
}

namespace {

std::string repeated(const std::string &s, int n) {
	std::string out;
	while (n-- > 0)
		out += s;
	return out;
}

double thread_cpu_ms() {
	struct timespec t;
	clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
	return static_cast<double>(t.tv_sec) * 1e3 + static_cast<double>(t.tv_nsec) / 1e6;
}

}  // namespace

WB_TEST(wrap_text_long_text_whole_and_quick) {
	wb::FontSpec f;
	f.family = "monospace";
	const int width = 560;
	/* Long enough to be wrapped in pieces: every character there, in order,
	 * each row fitting, and full where nothing but the width broke it. */
	const std::string texts[] = {
			repeated("QUJDRA", 2000),  /* one word */
			repeated("\u0645\u0631\u062d\u0628\u0627 \u0628\u0627\u0644\u0639\u0627\u0644\u0645 ", 300),  /* right to left */
			repeated("e\u0301a\u0308\u0323", 1500),  /* combining characters */
			repeated("\u6f22\u5b57\u304b\u306a", 800),
			repeated("rm -rf ./build && ", 400)};
	for (const std::string &text : texts) {
		auto rows = wb::wrap_text(text, f, width);
		std::string joined, spaceless;
		for (const std::string &r : rows) {
			WB_CHECK(wb::measure_text(r, f).width <= width);
			joined += r;
			/* (never a mark apart from its letter: U+0300 to U+036F) */
			WB_CHECK(r.empty() || (static_cast<unsigned char>(r[0]) != 0xCC && static_cast<unsigned char>(r[0]) != 0xCD));
		}
		std::erase(joined, ' ');
		std::ranges::copy_if(text, std::back_inserter(spaceless), [](char c) { return c != ' '; });
		WB_CHECK(joined == spaceless);
	}
	/* (at widths a letter with its mark only partly fits) */
	for (int w = 100; w < 120; ++w)
		for (const std::string &r : wb::wrap_text(repeated("e\u0301a\u0308\u0323", 50), f, w))
			WB_CHECK(static_cast<unsigned char>(r[0]) != 0xCC && static_cast<unsigned char>(r[0]) != 0xCD);
	auto word = wb::wrap_text(texts[0], f, width);
	for (size_t i = 0; i + 1 < word.size(); ++i)
		WB_CHECK(word[i].size() == word[0].size());
	/* A command's words whole: never broken after "--" or a "/". */
	const std::string options = repeated("--from=markdown+smart ./src/pages/a-b.md ", 100);
	for (const std::string &r : wb::wrap_text(options, f, width))
		WB_CHECK(r.starts_with("--from=markdown+smart") || r.starts_with("./src/pages/a-b.md"));
	/* A word too wide for a row starts one of its own, and what follows it
	 * shares its last. */
	auto mixed = wb::wrap_text("echo " + repeated("QUJD", 40) + " | sh", f, width);
	WB_CHECK(mixed.size() > 2 && mixed[0] == "echo" && mixed.back().ends_with("QUJD | sh"));
	/* Nothing but spaces, more than fit, and between two words. */
	WB_CHECK(wb::wrap_text(repeated(" ", 700), f, width) == std::vector<std::string>{""});
	WB_CHECK((wb::wrap_text("a" + repeated(" ", 700) + "b", f, width) == std::vector<std::string>{"a", "b"}));
	/* Its indentation and its line ends are the text's. */
	WB_CHECK((wb::wrap_text("  a\n\nb", f, width) == std::vector<std::string>{"  a", "", "b"}));
	/* What a question may show at most, in one word: in a time that grows
	 * with its length, not with its square (a sixteenth of it, sixteen
	 * times: about 1; the square's would be 16). */
	double t = thread_cpu_ms();
	for (int i = 0; i < 16; ++i)
		wb::wrap_text(repeated("QUJD", 1000), f, width);
	double parts = thread_cpu_ms() - t;
	t = thread_cpu_ms();
	wb::wrap_text(repeated("QUJD", 16000), f, width);
	WB_CHECK(thread_cpu_ms() - t < parts * 4);
}

WB_TEST(paint_text_puts_ink_on_the_surface) {
	cairo_surface_t *s;
	cairo_t *cr = make(&s, 120, 30);
	wb::paint_text(cr, 2, 2, "Hi", wb::Color{255, 255, 255, 255}, wb::FontSpec{});
	/* drawn glyphs leave non-zero alpha somewhere on the surface (requires a
	 * usable font to be installed; CI provisions one) */
	bool ink = false;
	for (int x = 0; x < 120 && !ink; ++x)
		for (int y = 0; y < 30 && !ink; ++y)
			if (pixel_at(s, x, y).a > 0)
				ink = true;
	WB_CHECK(ink);
	cairo_destroy(cr);
	cairo_surface_destroy(s);
}

WB_TEST(color_helpers) {
	wb::Color black{0, 0, 0, 255}, white{255, 255, 255, 255};
	wb::Color mid = wb::mix(black, white, 0.5);
	WB_CHECK(mid.r == 127 && mid.a == 255);
	WB_CHECK(wb::lightness(white) > 0.99 && wb::lightness(black) < 0.01);
	WB_CHECK(wb::color_of(wb::Paint{wb::SolidPaint{white}}).g == 255);
}
