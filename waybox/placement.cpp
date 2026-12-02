/*
 * Pure window-placement policies. Depends only on the C++ standard library and
 * the geometry primitives, so it links into the standalone unit test.
 */
#include "waybox/placement.hpp"

#include <algorithm>
#include <cstdlib>
#include <vector>

namespace wb {

namespace {

/* Area of the overlap between two rects (0 if disjoint). Uses long to avoid
 * overflow when summing over many large windows. */
long overlap_area(const Rect &a, const Rect &b) {
	const int ix = std::max(a.x, b.x);
	const int iy = std::max(a.y, b.y);
	const int ax = std::min(a.x + a.width, b.x + b.width);
	const int ay = std::min(a.y + a.height, b.y + b.height);
	const int w = ax - ix;
	const int h = ay - iy;
	if (w <= 0 || h <= 0)
		return 0;
	return static_cast<long>(w) * static_cast<long>(h);
}

bool fits(const Rect &area, int x, int y, int width, int height) {
	return x >= area.x && y >= area.y &&
			x + width <= area.x + area.width &&
			y + height <= area.y + area.height;
}

std::vector<int> sorted_unique(std::vector<int> values) {
	std::ranges::sort(values);
	values.erase(std::unique(values.begin(), values.end()), values.end());
	return values;
}

}  // namespace

Rect place_smart(const Rect &area, int width, int height,
		std::span<const Rect> windows) {
	/* Candidate origins: the area's top-left, and the points just past each
	 * existing window's right and bottom edges (so windows pack next to each
	 * other). */
	std::vector<int> xs{area.x};
	std::vector<int> ys{area.y};
	for (const Rect &w : windows) {
		xs.push_back(w.x + w.width);
		ys.push_back(w.y + w.height);
	}
	xs = sorted_unique(std::move(xs));
	ys = sorted_unique(std::move(ys));

	bool found = false;
	Rect best{area.x, area.y, width, height};
	long best_overlap = 0;

	/* Iterating y then x ascending gives a top-left bias: ties keep the first
	 * (upper-left-most) candidate because we only replace on strictly lower
	 * overlap. */
	for (int y : ys) {
		for (int x : xs) {
			if (!fits(area, x, y, width, height))
				continue;
			Rect candidate{x, y, width, height};
			long overlap = 0;
			for (const Rect &w : windows)
				overlap += overlap_area(candidate, w);
			if (!found || overlap < best_overlap) {
				found = true;
				best = candidate;
				best_overlap = overlap;
				if (overlap == 0)
					return best;  /* a perfect, non-overlapping spot */
			}
		}
	}

	/* No non-overlapping spot exists (the windows are too large to tile).
	 * Rather than stack every window at the same min-overlap point, cascade
	 * them by a fixed step keyed on the number of existing windows, wrapped to
	 * stay within the area. */
	constexpr int kCascadeStep = 32;
	const int x_span = std::max(1, area.width - width + 1);
	const int y_span = std::max(1, area.height - height + 1);
	const int k = static_cast<int>(windows.size());
	return Rect{
		area.x + (k * kCascadeStep) % x_span,
		area.y + (k * kCascadeStep) % y_span,
		width,
		height,
	};
}

Rect place_center(const Rect &area, int width, int height) {
	return Rect{
		area.x + (area.width - width) / 2,
		area.y + (area.height - height) / 2,
		width,
		height,
	};
}

Rect place_beside(const Rect &area, const std::optional<Rect> &focused, int width, int height,
		int gap) {
	if (!focused)
		return place_center(area, width, height);
	const Rect &f = *focused;
	int right = area.x + area.width, bottom = area.y + area.height;
	auto clamp_y = [&] { return std::clamp(f.y, area.y, std::max(area.y, bottom - height)); };
	auto clamp_x = [&] { return std::clamp(f.x, area.x, std::max(area.x, right - width)); };
	if (int x = f.x + f.width + gap; x + width <= right)
		return Rect{x, clamp_y(), width, height};
	if (int x = f.x - gap - width; x >= area.x)
		return Rect{x, clamp_y(), width, height};
	if (int y = f.y + f.height + gap; y + height <= bottom)
		return Rect{clamp_x(), y, width, height};
	if (int y = f.y - gap - height; y >= area.y)
		return Rect{clamp_x(), y, width, height};
	/* (no room beside it: the corner farthest from its centre) */
	int cx = f.x + f.width / 2, cy = f.y + f.height / 2;
	int x = cx < area.x + area.width / 2 ? right - width : area.x;
	int y = cy < area.y + area.height / 2 ? bottom - height : area.y;
	return Rect{std::max(area.x, x), std::max(area.y, y), width, height};
}

Rect place_under_mouse(const Rect &area, int width, int height,
		int cursor_x, int cursor_y) {
	int x = cursor_x - width / 2;
	int y = cursor_y - height / 2;
	/* Clamp into the area, but never below its origin even if the window is
	 * larger than the area (which would invert the clamp range). */
	const int max_x = std::max(area.x, area.x + area.width - width);
	const int max_y = std::max(area.y, area.y + area.height - height);
	x = std::clamp(x, area.x, max_x);
	y = std::clamp(y, area.y, max_y);
	return Rect{x, y, width, height};
}

Rect snap_move(Rect window, const Rect &area, std::span<const Rect> windows,
		int distance) {
	if (distance <= 0)
		return window;

	/* X axis: snap the left/right edge to the area edges, and to any window we
	 * vertically overlap. */
	{
		int best = window.x;
		int best_d = distance + 1;
		auto consider = [&](int candidate) {
			const int d = std::abs(candidate - window.x);
			if (d <= distance && d < best_d) {
				best_d = d;
				best = candidate;
			}
		};
		consider(area.x);                                /* left -> area left */
		consider(area.x + area.width - window.width);    /* right -> area right */
		for (const Rect &w : windows) {
			const bool v_overlap = window.y < w.y + w.height &&
					w.y < window.y + window.height;
			if (!v_overlap)
				continue;
			consider(w.x + w.width);                     /* left -> w right */
			consider(w.x - window.width);                /* right -> w left */
			consider(w.x);                               /* align left edges */
			consider(w.x + w.width - window.width);      /* align right edges */
		}
		window.x = best;
	}

	/* Y axis: mirror of the above. */
	{
		int best = window.y;
		int best_d = distance + 1;
		auto consider = [&](int candidate) {
			const int d = std::abs(candidate - window.y);
			if (d <= distance && d < best_d) {
				best_d = d;
				best = candidate;
			}
		};
		consider(area.y);                                /* top -> area top */
		consider(area.y + area.height - window.height);  /* bottom -> area bottom */
		for (const Rect &w : windows) {
			const bool h_overlap = window.x < w.x + w.width &&
					w.x < window.x + window.width;
			if (!h_overlap)
				continue;
			consider(w.y + w.height);                    /* top -> w bottom */
			consider(w.y - window.height);               /* bottom -> w top */
			consider(w.y);                               /* align top edges */
			consider(w.y + w.height - window.height);    /* align bottom edges */
		}
		window.y = best;
	}

	return window;
}

}  // namespace wb
