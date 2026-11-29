/*
 * One window drawn into a PNG (agent_capture.hpp).
 */
#include "waybox/agent_capture.hpp"

#include <cairo.h>
#include <drm_fourcc.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <cstdint>
#include <vector>

#include "waybox/cairo_surface.hpp"
#include "waybox/platform.hpp"
#include "waybox/server.h"
#include "waybox/wlroots.hpp"
#include "waybox/xdg_shell.h"

namespace wb {

namespace {

/* Each surface of the window's tree, drawn where it sits. */
struct Drawing {
	cairo_t *cr;
	struct wlr_box geometry;
	bool any = false;
};

void draw_surface(struct wlr_surface *surface, int sx, int sy, void *data) {
	auto *d = static_cast<Drawing *>(data);
	struct wlr_texture *tex = wlr_surface_get_texture(surface);
	int w = surface->current.width, h = surface->current.height;
	if (tex == nullptr || w <= 0 || h <= 0)
		return;
	const int tw = static_cast<int>(tex->width), th = static_cast<int>(tex->height);
	std::vector<uint32_t> pixels(static_cast<size_t>(tw) * th);
	const struct wlr_texture_read_pixels_options opts = {
		.data = pixels.data(), .format = DRM_FORMAT_ARGB8888,
		.stride = static_cast<uint32_t>(tw * 4), .dst_x = 0, .dst_y = 0,
		.src_box = {0, 0, tw, th},
	};
	if (!wlr_texture_read_pixels(tex, &opts))
		return;
	auto image = CairoSurface::adopt(cairo_image_surface_create_for_data(
			reinterpret_cast<unsigned char *>(pixels.data()), CAIRO_FORMAT_ARGB32, tw, th, tw * 4));
	if (cairo_surface_status(image.get()) != CAIRO_STATUS_SUCCESS)
		return;
	/* (the buffer into the surface's own size: its scale, a viewport's
	 * destination) */
	cairo_save(d->cr);
	cairo_translate(d->cr, sx - d->geometry.x, sy - d->geometry.y);
	cairo_scale(d->cr, static_cast<double>(w) / tw, static_cast<double>(h) / th);
	cairo_set_source_surface(d->cr, image.get(), 0, 0);
	cairo_pattern_set_filter(cairo_get_source(d->cr), CAIRO_FILTER_GOOD);
	cairo_paint(d->cr);
	cairo_restore(d->cr);
	cairo_surface_flush(image.get());
	d->any = true;
}

cairo_status_t write_fd(void *closure, const unsigned char *data, unsigned int length) {
	int fd = *static_cast<int *>(closure);
	while (length > 0) {
		ssize_t n = write(fd, data, length);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return CAIRO_STATUS_WRITE_ERROR;
		data += n;
		length -= static_cast<unsigned int>(n);
	}
	return CAIRO_STATUS_SUCCESS;
}

/* A memfd the reader can trust won't change: sealed against writes,
 * growing and shrinking. */
UniqueFd sealed_memfd() {
#if defined(__linux__) || defined(__FreeBSD__)
	return UniqueFd(memfd_create("waybox-capture", MFD_CLOEXEC | MFD_ALLOW_SEALING));
#else
	WB_PLATFORM_FALLBACK("a sealed memfd for captures (none: Capture refused)");
	return UniqueFd();
#endif
}

}  // namespace

std::optional<CaptureImage> capture_window(struct wb_toplevel *t, unsigned max_size,
		std::string *why) {
	struct wlr_surface *surface = t != nullptr ? view_surface(t) : nullptr;
	if (surface == nullptr) {
		*why = "the window has nothing to draw";
		return std::nullopt;
	}
	struct wlr_box geo = view_geometry(t);
	if (geo.width <= 0 || geo.height <= 0)
		geo = {0, 0, surface->current.width, surface->current.height};
	if (geo.width <= 0 || geo.height <= 0) {
		*why = "the window has nothing to draw";
		return std::nullopt;
	}
	double scale = std::min(1.0, static_cast<double>(std::max(max_size, 16u)) /
			std::max(geo.width, geo.height));
	int w = std::max(1, static_cast<int>(std::lround(geo.width * scale)));
	int h = std::max(1, static_cast<int>(std::lround(geo.height * scale)));
	auto canvas = CairoSurface::adopt(cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h));
	cairo_t *cr = cairo_create(canvas.get());
	cairo_scale(cr, scale, scale);
	Drawing d{cr, geo};
	wlr_surface_for_each_surface(surface, draw_surface, &d);
	cairo_destroy(cr);
	if (!d.any) {
		*why = "the window hasn't drawn anything yet";
		return std::nullopt;
	}
	UniqueFd fd = sealed_memfd();
	if (!fd) {
		*why = std::string("no memfd: ") + strerror(errno);
		return std::nullopt;
	}
	int raw = fd.get();
	if (cairo_surface_write_to_png_stream(canvas.get(), write_fd, &raw) != CAIRO_STATUS_SUCCESS) {
		*why = "the image couldn't be written";
		return std::nullopt;
	}
	off_t size = lseek(raw, 0, SEEK_CUR);
	if (size <= 0 || lseek(raw, 0, SEEK_SET) != 0 ||
			fcntl(raw, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL) != 0) {
		*why = std::string("the image couldn't be sealed: ") + strerror(errno);
		return std::nullopt;
	}
	return CaptureImage{std::move(fd), w, h, static_cast<size_t>(size)};
}

}  // namespace wb
