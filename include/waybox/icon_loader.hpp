#ifndef WB_ICON_LOADER_HPP
#define WB_ICON_LOADER_HPP

#include <functional>
#include <memory>
#include <vector>
#include <map>

#include "waybox/cairo_surface.hpp"
#include "waybox/async.hpp"
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <string_view>

#include <cairo.h>

namespace wb {

/*
 * Loading icons into Cairo surfaces: themed icons (menus, window icons) and
 * the icon an application's desktop file names. The file lookup itself is
 * the pure icon.hpp.
 */

/* The icon theme Waybox draws with: $WB_ICON_THEME (tests), else rc.xml's
 * <theme><icons> as set_icon_theme was last given it, else empty (hicolor
 * only, the icon theme spec's fallback). Nothing guessed from another
 * desktop's settings: wbconf writes <icons> with the applications' theme. */
std::string icon_theme();
void set_icon_theme(std::string theme);

/* Icon `name` from `theme` (then hicolor and pixmaps) at about `size` px;
 * empty when there is none. PNG, and SVG
 * when built with librsvg. An absolute path is loaded as is. */
CairoSurface load_themed_icon(const std::string &name, const std::string &theme,
		int size);
/* Where icon themes are looked for ($XDG_DATA_HOME/icons, ~/.icons, each
 * $XDG_DATA_DIRS/icons, pixmaps), read from the environment: on the main
 * thread only (Waybox sets environment variables there). */
std::vector<std::string> icon_search_dirs();
/* As above with the folders given: safe on any thread. */
CairoSurface load_themed_icon(const std::string &name, const std::string &theme,
		int size, const std::vector<std::string> &dirs);

/* What lookups noted of the icon themes' folders (their indexes, which
 * folders exist) is dropped: the next ones look again. Any thread. */
void icon_folders_forget();

/* Icons loaded once and kept, for whatever draws them again (each menu
 * opening): by name, theme and size; a missing icon is remembered too, so
 * it's never looked for again. find() returns a reference of the caller's
 * own (empty for a missing icon), or nothing if it isn't loaded yet;
 * clear() (a reconfigure: maybe another theme) drops the cache's, so a
 * surface still in use stays valid until its user lets go. */
class IconCache {
public:
	IconCache() = default;
	~IconCache();
	IconCache(const IconCache &) = delete;
	IconCache &operator=(const IconCache &) = delete;

	std::optional<CairoSurface> find(const std::string &name, const std::string &theme,
			int size) const;
	void clear();
	size_t size() const { return icons_.size(); }
	/* Called on the main thread as each preloaded icon comes. */
	std::function<void()> on_loaded;
	/* Loads `names` neither cached nor on their way in the background: a task each, loading
	 * on `pool` and keeping the icon back on `main` (async.hpp). Started on
	 * the main thread; `done` (main thread) once all are back, with how
	 * many it loaded. clear() drops loads still under way. */
	void preload(const std::vector<std::string> &names, const std::string &theme, int size,
			Scheduler &pool, Scheduler &main, std::function<void(size_t)> done = {});

private:
	static std::string key(const std::string &name, const std::string &theme, int size);
	Task<void> load_one(std::string name, std::string theme, int size,
			std::shared_ptr<const std::vector<std::string>> dirs, Scheduler &pool,
			Scheduler &main, std::shared_ptr<size_t> left, size_t total,
			std::function<void(size_t)> done);
	std::unordered_map<std::string, CairoSurface> icons_;
	std::unordered_set<std::string> loading_;
	/* The preloads under way: replaced by clear(), which drops them. */
	std::unique_ptr<TaskScope> scope_ = std::make_unique<TaskScope>();
};

/* A window's icon: the first of `names` there is. */
struct IconRequest {
	std::vector<std::string> names;
	std::string theme;
	int size = 0;
	bool operator==(const IconRequest &) const = default;
};

/* Icons looked for in the background (async.hpp) by names that programs
 * choose, so with limits whatever they ask for: kAtOnce lookups under way
 * (the same request is one), and kKept answers remembered besides those in
 * use, "none" too. On the main thread. */
class IconRequests {
public:
	static constexpr size_t kAtOnce = 3, kKept = 256;
	/* `found`: a lookup's answer came. Whoever waits asks again then, for
	 * it or to have another started. */
	IconRequests(Scheduler &pool, Scheduler &main, std::function<void()> found)
		: pool_(pool), main_(main), found_(std::move(found)) {}
	IconRequests(const IconRequests &) = delete;
	IconRequests &operator=(const IconRequests &) = delete;

	/* The answer if it's known; else nothing, and it's looked for (now, or
	 * when asked again after `found`, with too many under way). */
	std::optional<CairoSurface> get(const IconRequest &r);
	/* Forgets everything, lookups under way too. */
	void clear();
	size_t under_way() const { return loading_.size(); }
	size_t kept() const { return kept_.size(); }

private:
	static std::string key(const IconRequest &r);
	Task<void> look(IconRequest r, std::vector<std::string> dirs, Scheduler &pool,
			Scheduler &main);
	Scheduler &pool_, &main_;
	std::function<void()> found_;
	std::unordered_map<std::string, CairoSurface> kept_;
	std::unordered_set<std::string> loading_;
	std::unique_ptr<TaskScope> scope_ = std::make_unique<TaskScope>();
};

/* The Icon= of the desktop file for application `app_id`: the one with it
 * as its ID (desktop_file_text), else the one whose StartupWMClass is it;
 * "" if neither has one. */
std::string desktop_file_icon(std::string_view app_id);

/* An app's desktop file, by a window's app id: "<name>.desktop" in the XDG
 * data folders' applications/ (the user's first), as given, then
 * lowercased; its text, or nothing. `name` is the window's choice: never
 * a path, and only a regular file is read. */
std::optional<std::string> desktop_file_text(std::string_view name);
/* The one whose StartupWMClass= is `app_id`, case aside (an app whose desktop file is
 * named otherwise: many older and Electron apps), from an index of the
 * folders made on first use; dropped by desktop_files_forget. */
std::optional<std::string> desktop_file_by_wm_class(std::string_view app_id);
void desktop_files_forget();

}  // namespace wb

#endif /* WB_ICON_LOADER_HPP */
