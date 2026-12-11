#ifndef WB_DESKTOP_POPUP_HPP
#define WB_DESKTOP_POPUP_HPP

#include <optional>
#include <memory>
#include <string>
#include <vector>

#include "waybox/wlroots.hpp"

#include "waybox/cairo_surface.hpp"

#include "waybox/scene_buffer.h"
#include "waybox/style.hpp"
#include "waybox/desktops.hpp"

struct wb_server;

namespace wb {

/*
 * The desktop name shown for a moment after switching desktops (Openbox's
 * desktop popup, rc.xml <desktops><popupTime>). On the monitor under the
 * pointer, above windows and panels, placed and styled as the on-screen
 * displays are (wb_osd_style: the theme's osd.* keys, rc.xml's <osd>), as
 * the window switcher. Showing it again while it is up replaces the text
 * and restarts the timer.
 */
class DesktopPopup {
public:
	DesktopPopup(struct wb_server *server, const SwitcherStyle &style);
	~DesktopPopup();

	DesktopPopup(const DesktopPopup &) = delete;
	DesktopPopup &operator=(const DesktopPopup &) = delete;

	/* On the monitor under the pointer; show_on: on `output`; show_on_each:
	 * on each of `outputs` at once (a desktop switch, shared: as Openbox,
	 * on every monitor). */
	void show(const std::string &label, int duration_ms);
	void show_on(struct wlr_output *output, const std::string &label, int duration_ms);
	/* With `pager`: a square per desktop beside the label, the shown one
	 * highlighted (Openbox's desktop popup). */
	struct Pager {
		DesktopIndex current;
		int count = 0;
	};
	void show_on_each(const std::vector<struct wlr_output *> &outputs, const std::string &label,
			int duration_ms, std::optional<Pager> pager = std::nullopt);
	/* A level (a script's wb.osd{}: volume, brightness): `label` with an
	 * icon (a themed name or a file; "-symbolic" ones drawn in the text's
	 * color) and a bar under it, `level` of `max` (above 1: a boost, the
	 * part past 1 drawn in a warning color after a mark at 100%), its
	 * percentage at the right. As show(), on the monitor under the
	 * pointer, replacing what's shown, in place. With an `id`, while one
	 * of the same id is up: never narrower than it was (a label that
	 * changes, "Volume" to "Muted", doesn't make it jump). Either of the
	 * label and the level may be left out. */
	struct Level {
		std::string label;
		std::optional<double> level;
		double max = 1.0;
		std::string icon;
		std::string id;
	};
	void show_level(const Level &l, int duration_ms);
	void hide();

private:
	struct wb_server *server_;
	SwitcherStyle style_;
	struct wlr_scene_tree *tree_ = nullptr;
	std::vector<std::unique_ptr<SceneCanvas>> canvases_;  /* one a monitor */
	bool add_on(struct wlr_output *output, const std::string &label,
			const std::optional<Pager> &pager);
	bool add_level_on(struct wlr_output *output, const Level &l);
	/* The last icon loaded, kept for the next key press's OSD. */
	std::string icon_name_;
	/* The level shown's id and width (none: "", what's shown isn't one). */
	std::string level_id_;
	int level_w_ = 0;
	int icon_px_ = 0;
	CairoSurface icon_;
	struct wl_event_source *timer_ = nullptr;
};

}  // namespace wb

#endif /* WB_DESKTOP_POPUP_HPP */
