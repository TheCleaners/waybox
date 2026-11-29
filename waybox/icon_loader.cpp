/*
 * Loading icons into Cairo surfaces (see icon_loader.hpp).
 */
#include "waybox/icon_loader.hpp"

#include <mutex>
#include "waybox/stall.hpp"
#include "waybox/atomic_file.hpp"

#include <algorithm>
#include <filesystem>
#include <optional>
#include <ranges>
#include <unordered_map>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <sys/stat.h>
#include <unistd.h>

namespace {
constexpr off_t kMaxIconFileBytes = 8 * 1024 * 1024;
}

#ifdef HAVE_RSVG
#include <librsvg/rsvg.h>
#endif

#include "waybox/icon.hpp"
#include "waybox/glib_ptr.hpp"
#include <glib.h>
#include "waybox/contains.hpp"

namespace wb {

namespace {

bool ends_with(const std::string &s, const char *suf) {
	size_t n = std::char_traits<char>::length(suf);
	return s.size() >= n && s.compare(s.size() - n, n, suf) == 0;
}

#ifdef HAVE_RSVG
/* Render an SVG file to a square ARGB surface of `size` px via librsvg. */
CairoSurface render_svg(const char *path, int size) {
	GError *err = nullptr;
	RsvgHandle *h = rsvg_handle_new_from_file(path, &err);
	if (h == nullptr) {
		if (err)
			g_error_free(err);
		return {};
	}
	auto s = CairoSurface::adopt(cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size, size));
	cairo_t *cr = cairo_create(s.get());
	RsvgRectangle vp = {0.0, 0.0, static_cast<double>(size),
			static_cast<double>(size)};
	gboolean ok = rsvg_handle_render_document(h, cr, &vp, &err);
	cairo_destroy(cr);
	g_object_unref(h);
	if (!ok) {
		if (err)
			g_error_free(err);
		return {};
	}
	cairo_surface_flush(s.get());
	return s;
}
#endif


}  // namespace

/* The user's selected icon theme: $WB_ICON_THEME, else the GTK setting
 * (gtk-icon-theme-name in gtk-4.0/gtk-3.0 settings.ini), else empty (the
 * resolver then uses hicolor). hicolor is always searched as the fallback. */
std::string detect_icon_theme() {
	if (const char *t = getenv("WB_ICON_THEME"); t && t[0] != '\0')
		return t;
	const char *home = getenv("HOME");
	const char *xdg = getenv("XDG_CONFIG_HOME");
	std::string cfg = (xdg && xdg[0]) ? std::string(xdg)
			: (home ? std::string(home) + "/.config" : std::string());
	if (cfg.empty())
		return {};
	for (const char *rel : {"/gtk-4.0/settings.ini", "/gtk-3.0/settings.ini"}) {
		std::ifstream f(cfg + rel);
		std::string line;
		while (std::getline(f, line)) {
			auto eq = line.find('=');
			if (eq == std::string::npos)
				continue;
			std::string key = line.substr(0, eq);
			while (!key.empty() && key.back() == ' ')
				key.pop_back();
			if (key == "gtk-icon-theme-name") {
				std::string val = line.substr(eq + 1);
				size_t a = val.find_first_not_of(" \t");
				size_t b = val.find_last_not_of(" \t\r");
				if (a != std::string::npos)
					return val.substr(a, b - a + 1);
			}
		}
	}
	return {};
}

/* A theme's parsed index.theme, read from the first base dir that has one
 * (null if none). Cached for the process: themes rarely change while running. */
static const IconThemeIndex *theme_index(const std::vector<std::string> &bases,
		std::string_view theme) {
	/* Shared by the main thread and the workers preloading icons. (Entries
	 * are never removed, so a pointer handed out stays valid.) */
	static std::mutex mutex;
	static std::map<std::string, std::unique_ptr<IconThemeIndex>, std::less<>> cache;
	std::lock_guard lock(mutex);
	if (auto it = cache.find(theme); it != cache.end())
		return it->second.get();
	std::unique_ptr<IconThemeIndex> index;
	for (const std::string &base : bases) {
		std::ifstream in(base + "/" + std::string(theme) + "/index.theme");
		if (!in)
			continue;
		std::string contents((std::istreambuf_iterator<char>(in)),
				std::istreambuf_iterator<char>());
		index = std::make_unique<IconThemeIndex>(parse_icon_theme_index(contents));
		break;
	}
	const IconThemeIndex *result = index.get();
	cache.emplace(std::string(theme), std::move(index));
	return result;
}

std::vector<std::string> icon_search_dirs() {
	const char *home = getenv("HOME");
	const char *xdh = getenv("XDG_DATA_HOME");
	const char *xdd = getenv("XDG_DATA_DIRS");
	return icon_base_dirs(home ? home : "", xdh ? xdh : "", xdd ? xdd : "");
}

CairoSurface load_themed_icon(const std::string &name, const std::string &theme,
		int size) {
	return load_themed_icon(name, theme, size, icon_search_dirs());
}

CairoSurface load_themed_icon(const std::string &name, const std::string &theme,
		int size, const std::vector<std::string> &bases) {
	if (name.empty() || size <= 0)
		return {};
	auto index_of = [&bases](std::string_view t) { return theme_index(bases, t); };
	for (const std::string &path : icon_search_paths(name, theme, size, bases, index_of)) {
		/* Most candidates don't exist: check cheaply before loading. Only
		 * regular files of sane size: reading a FIFO would block the
		 * compositor, a huge file would eat memory. */
		struct stat st;
		if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode) ||
				st.st_size > kMaxIconFileBytes || access(path.c_str(), R_OK) != 0)
			continue;
		if (ends_with(path, ".png")) {
			auto s = CairoSurface::adopt(cairo_image_surface_create_from_png(path.c_str()));
			if (cairo_surface_status(s.get()) == CAIRO_STATUS_SUCCESS)
				return s;
		}
#ifdef HAVE_RSVG
		else if (ends_with(path, ".svg")) {
			if (CairoSurface s = render_svg(path.c_str(), size))
				return s;
		}
#endif
	}
	return {};
}

namespace {

/* The XDG data folders, the user's first. */
std::vector<std::string> data_dirs() {
	std::vector<std::string> dirs;
	const char *home = getenv("HOME");
	const char *xdh = getenv("XDG_DATA_HOME");
	dirs.push_back((xdh && xdh[0]) ? std::string(xdh)
			: (home ? std::string(home) + "/.local/share" : std::string()));
	const char *xdd = getenv("XDG_DATA_DIRS");
	std::string list = (xdd && xdd[0]) ? xdd : "/usr/local/share:/usr/share";
	for (auto part : list | std::views::split(':'))
		if (std::string dir(part.begin(), part.end()); !dir.empty())
			dirs.push_back(std::move(dir));
	std::erase(dirs, std::string());
	return dirs;
}

std::string lowered(std::string_view s) {
	std::string out(s);
	std::ranges::transform(out, out.begin(), [](unsigned char c) { return std::tolower(c); });
	return out;
}

/* StartupWMClass (lowercased) → its desktop file's path: the first folder's. */
std::optional<std::unordered_map<std::string, std::string>> &wm_class_index() {
	static std::optional<std::unordered_map<std::string, std::string>> index;
	return index;
}

}  // namespace

std::optional<std::string> desktop_file_text(std::string_view name) {
	if (name.empty() || wb::contains(name, '/') || name.starts_with('.'))
		return std::nullopt;
	const std::vector<std::string> dirs = data_dirs();
	for (const std::string &n : {std::string(name), lowered(name)})
		for (const std::string &dir : dirs)
			/* (the window's choice: a regular file only, a FIFO there would
			 * block the compositor, and not a huge one) */
			if (auto text = read_regular_file(dir + "/applications/" + n + ".desktop", 256 * 1024))
				return text;
	return std::nullopt;
}

std::optional<std::string> desktop_file_by_wm_class(std::string_view app_id) {
	if (app_id.empty())
		return std::nullopt;
	auto &index = wm_class_index();
	if (!index) {
		index.emplace();
		namespace fs = std::filesystem;
		for (const std::string &dir : data_dirs()) {
			std::error_code ec;
			for (const fs::directory_entry &e : fs::directory_iterator(dir + "/applications", ec)) {
				if (e.path().extension() != ".desktop" || !e.is_regular_file(ec))
					continue;
				auto text = read_regular_file(e.path().string(), 256 * 1024);
				if (!text)
					continue;
				GKeyFile *kf = g_key_file_new();
				if (g_key_file_load_from_data(kf, text->data(), text->size(), G_KEY_FILE_NONE, nullptr))
					if (wb::GCharPtr c{g_key_file_get_string(kf, G_KEY_FILE_DESKTOP_GROUP,
							"StartupWMClass", nullptr)})
						index->try_emplace(lowered(c.get()), e.path().string());
				g_key_file_free(kf);
			}
		}
	}
	auto it = index->find(lowered(app_id));
	return it != index->end() ? read_regular_file(it->second, 256 * 1024) : std::nullopt;
}

void desktop_files_forget() {
	wm_class_index().reset();
}

std::string desktop_file_icon(std::string_view app_id) {
	if (app_id.empty() || wb::contains(app_id, '/'))
		return {};
	const std::vector<std::string> dirs = data_dirs();
	for (const std::string &name : {std::string(app_id), lowered(app_id)})
		for (const std::string &dir : dirs)
			/* (the name is the window's choice: a regular file only, and not
			 * a huge one) */
			if (auto contents = read_regular_file(dir + "/applications/" + name + ".desktop", 256 * 1024))
				if (std::string icon = desktop_entry_icon(*contents); !icon.empty())
					return icon;
	return {};
}

IconCache::~IconCache() {
	clear();
}

std::string IconCache::key(const std::string &name, const std::string &theme, int size) {
	return theme + '\n' + std::to_string(size) + '\n' + name;
}

CairoSurface IconCache::get(const std::string &name, const std::string &theme, int size) {
	std::string key = IconCache::key(name, theme, size);
	auto it = icons_.find(key);
	if (it == icons_.end()) {
		wb::StallScope timing("menu-icon");
		it = icons_.emplace(key, load_themed_icon(name, theme, size)).first;
	}
	return it->second;  /* (a copy: a reference of the caller's own) */
}

void IconCache::clear() {
	scope_ = std::make_unique<TaskScope>();  /* loads under way: dropped */
	icons_.clear();
}

Task<void> IconCache::load_one(std::string name, std::string theme, int size,
		std::shared_ptr<const std::vector<std::string>> dirs, Scheduler &pool, Scheduler &main,
		std::shared_ptr<size_t> left, size_t total, std::function<void(size_t)> done) {
	co_await on(pool);
	/* On a worker: only this task's own data. Owned until the cache takes
	 * it: a task dropped while it waits for the main thread (the cache
	 * cleared, Waybox ending) frees it with its frame. */
	CairoSurface loaded = load_themed_icon(name, theme, size, *dirs);
	co_await on(main);
	/* Back on the main thread, the cache alive (or this task was dropped). */
	icons_.try_emplace(key(name, theme, size), std::move(loaded));
	if (--*left == 0 && done)
		done(total);
}

void IconCache::preload(const std::vector<std::string> &names, const std::string &theme,
		int size, Scheduler &pool, Scheduler &main, std::function<void(size_t)> done) {
	std::vector<std::string> todo;
	for (const std::string &n : names)
		if (!n.empty() && !icons_.contains(key(n, theme, size)) &&
				std::ranges::find(todo, n) == todo.end())
			todo.push_back(n);
	if (todo.empty()) {
		if (done)
			done(0);
		return;
	}
	/* The search folders read here, on the main thread; tasks get data. */
	auto dirs = std::make_shared<const std::vector<std::string>>(icon_search_dirs());
	auto left = std::make_shared<size_t>(todo.size());
	for (const std::string &n : todo)
		scope_->spawn(load_one(n, theme, size, dirs, pool, main, left, todo.size(), done));
}

}  // namespace wb
