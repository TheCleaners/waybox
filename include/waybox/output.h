#ifndef _WB_OUTPUT_H
#define _WB_OUTPUT_H

#include <optional>
#include <string>
#include <time.h>

#include "waybox/server.h"
#include "waybox/wlroots.hpp"

#include "waybox/listener.hpp"
#include "waybox/output_rules.hpp"

struct wb_output {
	struct wlr_output *wlr_output = nullptr;
	struct wb_server *server = nullptr;

	struct {
		struct wlr_scene_tree *shell_background;
		struct wlr_scene_tree *shell_bottom;
		struct wlr_scene_tree *shell_fullscreen;
		struct wlr_scene_tree *shell_overlay;
		struct wlr_scene_tree *shell_top;
	} layers;
	/* An output-management client (kanshi, wlr-randr) configured it since
	 * its rc.xml rule last changed: Reconfigure leaves it alone unless the
	 * rule changes again (the newest word wins). */
	bool client_configured = false;
	/* Its rc.xml rule as last read (none: no rule), to tell a changed one. */
	std::optional<wb::OutputRule> rule_seen;
	/* Switched off by a power-management client (swayidle + wlopm): the
	 * output stays in the layout, with its windows, and is still reported
	 * as enabled to output-management clients. */
	bool powered_off = false;
	/* Switched off by Waybox's own <idle screenOff>: back on with input. */
	bool idle_off = false;
	/* Flipping without waiting for refresh now (a fullscreen game asked). */
	bool tearing = false;
	bool tearing_wanted = false;  /* allowed and asked for (logged on change) */
	/* get_stalls' names for this output's frames ("frame-build:DP-4"): kept
	 * here, as StallScope keeps only a pointer. */
	std::string stall_build, stall_commit;
	struct wlr_box geometry = {};
	struct wlr_box usable_area = {};
	/* The desktop this monitor shows, and the one before (#367: desktops
	 * per monitor). With shared desktops, every monitor's are the
	 * server's (switch_desktop keeps them so). */
	wb::DesktopIndex desktop;
	wb::DesktopIndex last_desktop;

	wb::Listener destroy;
	wb::Listener frame;
	wb::Listener present;
	wb::Listener request_state;

	struct wl_list link;

	void on_frame(void *data);
	void on_request_state(void *data);
};

/* The commit a present event is about, as wlr_output's commit_seq was right
 * after it: nested in X11, wlroots 0.20 gives the number before it. */
uint32_t output_presented_seq(const struct wlr_output *output,
		const struct wlr_output_event_present *event);

void init_output(struct wb_server *server);
/* Switch an output off or on for power saving (it stays in the layout).
 * False if it wasn't (already so, disabled in the settings, or failed). */
bool output_set_power(struct wb_output *output, bool on);
/* Set HDR (or SDR) colour state on an output state before committing it. */
/* Apply rc.xml's <outputs> rule for every output that has one (on
 * Reconfigure); to one an output-management client configured, only a rule
 * that changed since. */
void apply_output_rules(struct wb_server *server);
void apply_output_color(struct wb_server *server, struct wlr_output *output,
		struct wlr_output_state *state);

/* Output management (wlr-randr, wbconf) told how the monitors are now. */
void output_manager_update_config(struct wb_server *server);

#endif /* output.h */
