#ifndef WB_DESKTOP_POPUP_HPP
#define WB_DESKTOP_POPUP_HPP

#include <optional>
#include <memory>
#include <string>
#include <vector>

#include "waybox/wlroots.hpp"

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
	void hide();

private:
	struct wb_server *server_;
	SwitcherStyle style_;
	struct wlr_scene_tree *tree_ = nullptr;
	std::vector<std::unique_ptr<SceneCanvas>> canvases_;  /* one a monitor */
	bool add_on(struct wlr_output *output, const std::string &label,
			const std::optional<Pager> &pager);
	struct wl_event_source *timer_ = nullptr;
};

}  // namespace wb

#endif /* WB_DESKTOP_POPUP_HPP */
