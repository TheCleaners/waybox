#pragma once

/* A reference to a Cairo surface that releases itself: a copy takes another
 * reference (cairo_surface_reference), a move hands this one over, and the
 * last one to go frees the surface.
 *
 *   auto icon = wb::CairoSurface::adopt(cairo_image_surface_create(...));
 *   wb::CairoSurface kept = icon;        // two references now
 *   paint(cr, icon.get());               // borrowed for the call
 *
 * adopt() takes the reference the caller holds (what a _create function
 * returns); ref() adds one to a surface someone else keeps. */

#include <cairo.h>

#include <utility>

namespace wb {

class CairoSurface {
public:
	CairoSurface() = default;
	static CairoSurface adopt(cairo_surface_t *s) { return CairoSurface(s); }
	static CairoSurface ref(cairo_surface_t *s) {
		return CairoSurface(s != nullptr ? cairo_surface_reference(s) : nullptr);
	}

	CairoSurface(const CairoSurface &o) : s_(o.s_ != nullptr ? cairo_surface_reference(o.s_) : nullptr) {}
	CairoSurface(CairoSurface &&o) noexcept : s_(std::exchange(o.s_, nullptr)) {}
	CairoSurface &operator=(CairoSurface o) noexcept {  /* (copy or move, then swap) */
		std::swap(s_, o.s_);
		return *this;
	}
	~CairoSurface() { reset(); }

	cairo_surface_t *get() const { return s_; }
	explicit operator bool() const { return s_ != nullptr; }
	void reset() {
		if (s_ != nullptr)
			cairo_surface_destroy(std::exchange(s_, nullptr));
	}
	/* The reference, handed to the caller (who releases it). */
	cairo_surface_t *release() { return std::exchange(s_, nullptr); }

	friend bool operator==(const CairoSurface &a, const CairoSurface &b) { return a.s_ == b.s_; }

private:
	explicit CairoSurface(cairo_surface_t *s) : s_(s) {}
	cairo_surface_t *s_ = nullptr;
};

}  // namespace wb
