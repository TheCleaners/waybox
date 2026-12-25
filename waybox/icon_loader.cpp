/*
 * Loading icons into Cairo surfaces (see icon_loader.hpp).
 */
#include "waybox/icon_loader.hpp"

#include <mutex>
#include "waybox/atomic_file.hpp"

#include <algorithm>
#include <chrono>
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

namespace {
std::string &configured_icon_theme() {
	static std::string theme;  /* (the main thread's) */
	return theme;
}
}  // namespace

/* hicolor is always searched as the fallback. */
std::string icon_theme() {
	if (const char *t = getenv("WB_ICON_THEME"); t && t[0] != '\0')
		return t;
	return configured_icon_theme();
}

void set_icon_theme(std::string theme) {
	configured_icon_theme() = std::move(theme);
}

namespace {

/*
 * What's known of the themes' folders: each theme's parsed index.theme, and
 * which of the folders a lookup would go through exist (a theme lists many
 * that don't, in each place themes live: most of a lookup's file checks).
 * Shared by the main thread and the workers loading icons.
 */
class IconFolders {
public:
	std::shared_ptr<const std::vector<std::string>> of(const std::string &theme, int size,
			const std::vector<std::string> &bases) {
		std::string key = theme + '\n' + std::to_string(size);
		for (const std::string &base : bases)
			key += '\n' + base;
		std::lock_guard lock(mutex_);
		auto &[known, looked] = folders_[key];
		auto now = std::chrono::steady_clock::now();
		if (known == nullptr || now - looked > kLookAgain) {
			looked = now;
			auto folders = icon_search_folders(theme, size, bases,
					[&](std::string_view t) { return index(bases, t); });
			std::erase_if(folders, [](const std::string &f) {
				struct stat st;
				return stat(f.c_str(), &st) != 0 || !S_ISDIR(st.st_mode);
			});
			known = std::make_shared<const std::vector<std::string>>(std::move(folders));
		}
		return known;
	}

private:
	/* Read from the first base dir that has one (null if none). */
	const IconThemeIndex *index(const std::vector<std::string> &bases, std::string_view theme) {
		if (auto it = indexes_.find(theme); it != indexes_.end())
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
		return indexes_.emplace(std::string(theme), std::move(index)).first->second.get();
	}

	std::mutex mutex_;
	std::map<std::string, std::unique_ptr<IconThemeIndex>, std::less<>> indexes_;
	struct Known {
		std::shared_ptr<const std::vector<std::string>> folders;
		std::chrono::steady_clock::time_point looked;
	};
	/* (an app installed meanwhile may have brought a folder) */
	static constexpr std::chrono::seconds kLookAgain{5};
	std::unordered_map<std::string, Known> folders_;
};

/* The present one: a load under way keeps the one it started with. */
std::mutex folders_mutex;
std::shared_ptr<IconFolders> &current_folders() {
	static auto folders = std::make_shared<IconFolders>();
	return folders;
}
std::shared_ptr<IconFolders> icon_folders() {
	std::lock_guard lock(folders_mutex);
	return current_folders();
}

}  // namespace

void icon_folders_forget() {
	std::lock_guard lock(folders_mutex);
	current_folders() = std::make_shared<IconFolders>();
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
	auto folders = name.front() == '/' ? std::make_shared<const std::vector<std::string>>()
			: icon_folders()->of(theme, size, bases);
	for (const std::string &path : icon_paths_in(name, *folders)) {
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
				wb::GKeyFilePtr kf(g_key_file_new());
				if (g_key_file_load_from_data(kf.get(), text->data(), text->size(), G_KEY_FILE_NONE, nullptr))
					if (wb::GCharPtr c{g_key_file_get_string(kf.get(), G_KEY_FILE_DESKTOP_GROUP,
							"StartupWMClass", nullptr)})
						index->try_emplace(lowered(c.get()), e.path().string());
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
	if (auto contents = desktop_file_text(app_id))
		if (std::string icon = desktop_entry_icon(*contents); !icon.empty())
			return icon;
	if (auto contents = desktop_file_by_wm_class(app_id))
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

std::optional<CairoSurface> IconCache::find(const std::string &name, const std::string &theme,
		int size) const {
	auto it = icons_.find(key(name, theme, size));
	if (it == icons_.end())
		return std::nullopt;
	return it->second;  /* (a copy: a reference of the caller's own) */
}

void IconCache::clear() {
	scope_ = std::make_unique<TaskScope>();  /* loads under way: dropped */
	icons_.clear();
	loading_.clear();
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
	std::string key = IconCache::key(name, theme, size);
	loading_.erase(key);
	icons_.try_emplace(std::move(key), std::move(loaded));
	if (on_loaded)
		on_loaded();
	if (--*left == 0 && done)
		done(total);
}

void IconCache::preload(const std::vector<std::string> &names, const std::string &theme,
		int size, Scheduler &pool, Scheduler &main, std::function<void(size_t)> done) {
	std::vector<std::string> todo;
	for (const std::string &n : names)
		if (std::string k = key(n, theme, size); !n.empty() && !icons_.contains(k) &&
				loading_.insert(std::move(k)).second)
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

std::string IconRequests::key(const IconRequest &r) {
	/* (NUL: in no name, so no two requests are the same key) */
	std::string key = r.theme + '\0' + std::to_string(r.size);
	for (const std::string &name : r.names)
		(key += '\0') += name;
	return key;
}

std::optional<CairoSurface> IconRequests::get(const IconRequest &r) {
	std::string key = IconRequests::key(r);
	if (auto it = kept_.find(key); it != kept_.end())
		return it->second;
	if (loading_.size() < kAtOnce && loading_.insert(std::move(key)).second)
		scope_->spawn(look(r, icon_search_dirs(), pool_, main_));
	return std::nullopt;
}

void IconRequests::clear() {
	scope_ = std::make_unique<TaskScope>();  /* lookups under way: dropped */
	kept_.clear();
	loading_.clear();
}

Task<void> IconRequests::look(IconRequest r, std::vector<std::string> dirs, Scheduler &pool,
		Scheduler &main) {
	co_await on(pool);
	/* On a worker: only this task's own data (*this may go meanwhile). */
	CairoSurface icon;
	for (const std::string &name : r.names)
		if (!icon)
			icon = load_themed_icon(name, r.theme, r.size, dirs);
	co_await on(main);
	/* Back on the main thread, *this alive (or the task was dropped). */
	std::string key = IconRequests::key(r);
	loading_.erase(key);
	if (kept_.size() >= kKept)
		std::erase_if(kept_, [](const auto &k) {
			return !k.second || cairo_surface_get_reference_count(k.second.get()) == 1;
		});
	kept_.insert_or_assign(std::move(key), std::move(icon));
	found_();
}

}  // namespace wb
