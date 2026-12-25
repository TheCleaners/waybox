#include "wb_test.hpp"

#include <cairo.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include <deque>
#include <functional>
#include <string>

#include "waybox/icon_loader.hpp"

namespace {

/* A scheduler run by hand: what's posted waits until run (or is dropped
 * with the scheduler). */
struct Stepped : wb::Scheduler {
	std::deque<std::function<void()>> q;
	void post(std::function<void()> work) override { q.push_back(std::move(work)); }
	size_t run() {
		size_t n = 0;
		while (!q.empty()) {
			auto f = std::move(q.front());
			q.pop_front();
			f();
			++n;
		}
		return n;
	}
};

/* An icon theme with one PNG icon, as XDG_DATA_HOME. */
struct Theme {
	std::string root;
	Theme() {
		char tmpl[] = "/tmp/wb-iconcache-XXXXXX";
		root = mkdtemp(tmpl);
		std::string dir = root;
		for (const char *part : {"/icons", "/hicolor", "/48x48", "/apps"}) {
			dir += part;
			mkdir(dir.c_str(), 0700);
		}
		cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 48, 48);
		cairo_t *cr = cairo_create(s);
		cairo_set_source_rgb(cr, 0.2, 0.4, 0.8);
		cairo_paint(cr);
		cairo_destroy(cr);
		cairo_surface_write_to_png(s, (dir + "/wb-test-icon.png").c_str());
		cairo_surface_destroy(s);
		setenv("XDG_DATA_HOME", root.c_str(), 1);
		setenv("XDG_DATA_DIRS", (root + "/none").c_str(), 1);
	}
	~Theme() {
		std::string cmd = "rm -rf '" + root + "'";
		if (system(cmd.c_str()) != 0) {}
	}
};

}  // namespace

/* Loaded on the pool, kept back on the main thread. */
WB_TEST(icon_preload_keeps_the_icon) {
	Theme theme;
	Stepped pool, main;
	wb::IconCache cache;
	size_t done = 99;
	cache.preload({"wb-test-icon"}, "hicolor", 48, pool, main, [&](size_t n) { done = n; });
	WB_CHECK(pool.run() == 1);  /* decoded */
	WB_CHECK(main.run() >= 1);  /* kept */
	WB_CHECK(done == 1);
	wb::CairoSurface got = cache.find("wb-test-icon", "hicolor", 48).value_or(wb::CairoSurface());
	WB_CHECK(got);
	/* The cache's reference and the caller's: clear() leaves the caller's. */
	WB_CHECK(cairo_surface_get_reference_count(got.get()) == 2);
	cache.clear();
	WB_CHECK(cairo_surface_get_reference_count(got.get()) == 1);
}

/* The handle: a copy is a reference, a move hands it over, the last frees. */
WB_TEST(cairo_surface_references) {
	auto a = wb::CairoSurface::adopt(cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 4, 4));
	cairo_surface_t *raw = a.get();
	WB_CHECK(cairo_surface_get_reference_count(raw) == 1);
	{
		wb::CairoSurface b = a;
		WB_CHECK(cairo_surface_get_reference_count(raw) == 2 && b == a);
		wb::CairoSurface c = std::move(b);
		WB_CHECK(!b && c.get() == raw && cairo_surface_get_reference_count(raw) == 2);
		c = a;  /* (itself, through another handle: still two) */
		WB_CHECK(cairo_surface_get_reference_count(raw) == 2);
	}
	WB_CHECK(cairo_surface_get_reference_count(raw) == 1);
	wb::CairoSurface kept = wb::CairoSurface::ref(raw);
	WB_CHECK(cairo_surface_get_reference_count(raw) == 2);
	a.reset();
	WB_CHECK(!a && cairo_surface_get_reference_count(raw) == 1);
	cairo_surface_t *out = kept.release();
	WB_CHECK(!kept && cairo_surface_get_reference_count(out) == 1);
	cairo_surface_destroy(out);
	WB_CHECK(!wb::CairoSurface::ref(nullptr));
}

/* Cleared after the decode, before the main thread takes it: the decoded
 * surface is freed with the dropped task (LeakSanitizer says if not), and
 * nothing is kept. */
WB_TEST(icon_preload_cleared_after_decode) {
	Theme theme;
	Stepped pool, main;
	wb::IconCache cache;
	bool done = false;
	cache.preload({"wb-test-icon"}, "hicolor", 48, pool, main, [&](size_t) { done = true; });
	WB_CHECK(pool.run() == 1);
	cache.clear();
	main.run();
	WB_CHECK(!done);
	WB_CHECK(main.q.empty());
}

/* The same, with the resumption never run at all (dropped with its
 * scheduler, as at shutdown). */
WB_TEST(icon_preload_dropped_unrun) {
	Theme theme;
	wb::IconCache cache;
	{
		Stepped pool, main;
		cache.preload({"wb-test-icon"}, "hicolor", 48, pool, main, {});
		WB_CHECK(pool.run() == 1);
		WB_CHECK(!main.q.empty());
	}
}

/* Not loaded yet, missing and there are three answers; an icon on its way
 * isn't asked for twice, and each one's coming is told. */
WB_TEST(icon_cache_unknown_missing_known) {
	Theme theme;
	Stepped pool, main;
	wb::IconCache cache;
	int told = 0;
	cache.on_loaded = [&] { ++told; };
	WB_CHECK(!cache.find("wb-test-icon", "hicolor", 48));
	cache.preload({"wb-test-icon", "wb-none"}, "hicolor", 48, pool, main, {});
	cache.preload({"wb-test-icon", "wb-none"}, "hicolor", 48, pool, main, {});
	WB_CHECK(pool.run() == 2);
	WB_CHECK(!cache.find("wb-test-icon", "hicolor", 48));
	main.run();
	WB_CHECK(told == 2);
	auto there = cache.find("wb-test-icon", "hicolor", 48);
	auto none = cache.find("wb-none", "hicolor", 48);
	WB_CHECK(there && *there);
	WB_CHECK(none && !*none);
	cache.preload({"wb-test-icon", "wb-none"}, "hicolor", 48, pool, main, {});
	WB_CHECK(pool.q.empty());
	/* Cleared with one on its way: it can be asked for again. */
	cache.clear();
	cache.preload({"wb-test-icon"}, "hicolor", 48, pool, main, {});
	cache.clear();
	cache.preload({"wb-test-icon"}, "hicolor", 48, pool, main, {});
	pool.run();
	main.run();
	WB_CHECK(cache.find("wb-test-icon", "hicolor", 48).has_value());
}

namespace {
wb::IconRequest request(std::vector<std::string> names) {
	return {std::move(names), "hicolor", 48};
}
}  // namespace

/* A window's icon: the first name there is; an answer is kept, "none" too,
 * until cleared. */
WB_TEST(icon_requests_first_name_there_is) {
	Theme theme;
	Stepped pool, main;
	int found = 0;
	wb::IconRequests icons(pool, main, [&] { ++found; });
	auto some = request({"wb-none", "wb-test-icon"}), none = request({"wb-none"});
	WB_CHECK(!icons.get(some));
	WB_CHECK(!icons.get(some));  /* (one lookup) */
	WB_CHECK(!icons.get(none));
	WB_CHECK(icons.under_way() == 2);
	WB_CHECK(pool.run() == 2);
	main.run();
	WB_CHECK(found == 2);
	auto a = icons.get(some), b = icons.get(none);
	WB_CHECK(a && *a);
	WB_CHECK(b && !*b);
	WB_CHECK(pool.q.empty());
	icons.clear();
	WB_CHECK(!icons.get(some));
	WB_CHECK(pool.q.size() == 1);
	/* Cleared under way: its answer is dropped. */
	icons.clear();
	pool.run();
	main.run();
	WB_CHECK(found == 2 && icons.kept() == 0 && icons.under_way() == 0);
}

/* A program naming ever other icons: few lookups at a time, few answers
 * kept, but never one still in use dropped. */
WB_TEST(icon_requests_are_limited) {
	Theme theme;
	Stepped pool, main;
	wb::IconRequests icons(pool, main, [] {});
	icons.get(request({"wb-test-icon"}));
	pool.run();
	main.run();
	wb::CairoSurface used = *icons.get(request({"wb-test-icon"}));
	for (int i = 0; i < 1000; ++i)
		icons.get(request({"wb-flood-" + std::to_string(i)}));
	WB_CHECK(icons.under_way() == wb::IconRequests::kAtOnce);
	WB_CHECK(pool.q.size() == wb::IconRequests::kAtOnce);
	for (int i = 0; i < 1000; ++i) {
		icons.get(request({"wb-flood-" + std::to_string(i)}));
		pool.run();
		main.run();
	}
	WB_CHECK(icons.kept() <= wb::IconRequests::kKept);
	auto again = icons.get(request({"wb-test-icon"}));
	WB_CHECK(again && again->get() == used.get());
}
