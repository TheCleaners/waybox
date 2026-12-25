#ifndef _WB_SERVER_H
#define _WB_SERVER_H

#include <unordered_set>
#include <string>
#include "waybox/wlroots.hpp"

#define MAX(a, b) (((a) > (b)) ? (a) : (b))
#define MIN(a, b) (((a) < (b)) ? (a) : (b))
#define WLR_CHECK_VERSION(major, minor, micro) (WLR_VERSION_NUM >= ((major << 16) | (minor << 8) | (micro)))

#include <stdlib.h>
#include <cstdint>
#include <memory>
#include <set>
#include "waybox/threads.hpp"
#include "waybox/async.hpp"
#include "waybox/glib_thread.hpp"
#include "waybox/icon_loader.hpp"
#include <vector>

#ifdef USE_NLS
#	include <libintl.h>
#	include <locale.h>
#	define _ gettext
#else
#	define _(s) (s)
#endif

#include "config.h"
#include "waybox/app_menu.hpp"
#include "waybox/cursor.h"
#include "waybox/keychain.hpp"
#include "waybox/mousebind.hpp"
#include "decoration.h"
#include "layer_shell.h"
#include "waybox/xdg_shell.h"
#include "waybox/seat.h"

namespace wb { class MenuWidget; class SwitcherWidget; class DesktopPopup; class AboutCard; class ConfirmCard; class Notifier; class CommandFeedback; }
struct wb_session_lock_state;
struct wb_startup_state;
struct wb_shortcuts_inhibit_state;
struct wb_ipc_state;
struct wb_workspace_state;

struct wb_input_method_relay;
/* (deleters for the two above, defined where they're complete) */
struct wb_shortcuts_inhibit_state_free {
	void operator()(wb_shortcuts_inhibit_state *s) const;
};
struct wb_input_method_relay_free {
	void operator()(wb_input_method_relay *r) const;
};

struct wb_server {
	struct wl_display *wl_display;
	struct wl_event_loop *wl_event_loop;

	struct wlr_allocator *allocator;
	struct wlr_backend *backend;
	struct wlr_compositor *compositor;
	struct wlr_gamma_control_manager_v1 *gamma_control_manager;
	struct wlr_output_power_manager_v1 *output_power_manager;
	/* drm-lease-v1: VR runtimes take a headset's connector (DRM backend
	 * only; nullptr otherwise). */
	struct wlr_drm_lease_v1_manager *drm_lease_manager = nullptr;
	/* tearing-control-v1: games ask for unsynchronised flips. */
	struct wlr_tearing_control_manager_v1 *tearing_control = nullptr;
	/* keyboard-shortcuts-inhibit-v1 (shortcuts_inhibit.cpp) */
	struct wlr_keyboard_shortcuts_inhibit_manager_v1 *shortcuts_inhibit = nullptr;
	std::unique_ptr<wb_shortcuts_inhibit_state, wb_shortcuts_inhibit_state_free> shortcuts_inhibit_state;
	wb::Listener new_shortcuts_inhibitor;
	wb::Listener keyboard_focus_change;
	struct wb_ipc_state *ipc = nullptr;  /* the scripting socket (ipc.cpp) */
	wb::Listener drm_lease_request;
	wb::Listener output_power_set_mode;
	struct wlr_idle_inhibit_manager_v1 *idle_inhibit_manager;
	struct wlr_idle_notifier_v1 *idle_notifier;
	struct wlr_output_layout *output_layout;
	struct wlr_xdg_output_manager_v1 *output_manager;
	struct wlr_renderer *renderer;
	/* Renderers (and their allocators) a GPU reset replaced, kept while a
	 * monitor that couldn't take the new one still points at them (it's
	 * off; turned on again, it takes the current one). Freed at exit. */
	std::vector<std::pair<struct wlr_renderer *, struct wlr_allocator *>> old_renderers;
	/* text-input-v3 / input-method-v2 (see input_method.h). */
	std::unique_ptr<wb_input_method_relay, wb_input_method_relay_free> input_method_relay;
	/* Whether the input being handled now came from a virtual device, or
	 * from none (IPC, a script, a timer): only a physical one may consent,
	 * as a click on "Ask AI about this window" does. Set for each button,
	 * key and touch while it's handled; true otherwise. */
	bool input_virtual = true;
	/* xdg-toplevel-icon: icons clients set for their windows. */
	struct wlr_xdg_toplevel_icon_manager_v1 *toplevel_icon_manager = nullptr;
	wb::Listener set_toplevel_icon;
	/* xdg-toplevel-tag (wlroots 0.20+). */
	wb::Listener set_toplevel_tag, set_toplevel_tag_description, toplevel_tag_destroy;
	/* security-context-v1: marks sandboxed clients (see sandbox.h). */
	struct wlr_security_context_manager_v1 *security_context_manager = nullptr;
	/* color-management-v1, when the renderer supports it (else null). */
	struct wlr_color_manager_v1 *color_manager = nullptr;
	struct wlr_scene *scene;
	/* The session: everything on screen but the lock screen (windows, panels,
	 * menus, cards). Disabled while locked, so nothing of it can be drawn
	 * or pointed at, whatever happens to the outputs meanwhile: what the
	 * lock screen doesn't cover is black. */
	struct wlr_scene_tree *session_tree = nullptr;
	/* Container for all xdg toplevels, kept at a fixed z between the lower
	 * (background, bottom) and upper (top, overlay) layer-shell trees so panels
	 * like Waybar correctly render above ordinary windows. */
	struct wlr_scene_tree *toplevel_tree;
	/* Inside it, bottom to top: the always-below, normal and always-on-top
	 * windows (Openbox's layers). */
	struct wlr_scene_tree *toplevel_layers[3];
	/* X11 override-redirect windows (menus, tooltips), above toplevels. */
	struct wlr_scene_tree *unmanaged_tree = nullptr;
	/* The icon of a drag-and-drop in progress, at the pointer, on top. */
	struct wlr_scene_tree *drag_icon_tree = nullptr;
	/* xwayland-keyboard-grab (shortcuts_inhibit.cpp): for Xwayland only. */
	struct wl_global *xwayland_keyboard_grab = nullptr;
	struct wlr_scene_output_layout *scene_layout;
	struct wlr_session *session;
	struct wlr_subcompositor *subcompositor;
	struct wlr_output_manager_v1 *wlr_output_manager;

	struct wb_config *config;
	char *config_file;

	std::unique_ptr<wb_cursor> cursor;
	std::unique_ptr<wb_seat> seat;

	struct wb_toplevel *grabbed_toplevel;
	/* While a mouse binding's actions run: the window it was bound to.
	 * Actions act on it rather than on the focused window, which may be a
	 * modal dialog in front of it. */
	struct wb_toplevel *action_window = nullptr;
	struct wlr_box grab_geo_box;
	double grab_x, grab_y;
	/* Where the pointer was when a move started (dragging a tiled window
	 * restores it only after the pointer has really moved). */
	double move_start_x = 0, move_start_y = 0;
	/* Press/Click/DoubleClick/Drag/Release detection for mouse bindings. */
	wb::ClickTracker click_tracker;
	/* Edge tiling during a move: the zone under the pointer and its
	 * translucent preview. */
	struct wlr_scene_rect *tile_preview = nullptr;
	int pending_tile = 0;  /* wb::TileZone */
	struct wlr_output *pending_tile_output = nullptr;
	uint32_t resize_edges;
	struct wlr_ext_foreign_toplevel_list_v1 *foreign_toplevel_list;
	struct wlr_foreign_toplevel_manager_v1 *foreign_toplevel_manager;
	struct wl_list toplevels;   /* wb_toplevel::link — stacking (z-)order, head = top */
	struct wl_list focus_order; /* wb_toplevel::focus_link — MRU focus order, head = active */

	struct wlr_layer_shell_v1 *layer_shell;
	struct wlr_xdg_shell *xdg_shell;

	wb::Listener new_layer_surface;
	wb::Listener new_xdg_decoration;
	wb::Listener new_xdg_popup;
	wb::Listener new_xdg_toplevel;

	wb::Listener destroy_inhibit_manager;
	wb::Listener new_inhibitor;

	wb::Listener new_input;
	wb::Listener new_output;
	/* The GPU was reset: the renderer is recreated (server.cpp). */
	wb::Listener renderer_lost;
	wb::Listener output_layout_change;
	wb::Listener output_configuration_applied;
	wb::Listener output_configuration_tested;
	struct wl_list outputs; /* wb_output::link */

	struct wlr_virtual_keyboard_manager_v1 *virtual_keyboard_manager;
	struct wlr_virtual_pointer_manager_v1 *virtual_pointer_manager;
	wb::Listener new_virtual_keyboard;
	wb::Listener new_virtual_pointer;

	struct wlr_xdg_activation_v1 *xdg_activation;
	wb::Listener request_activate;

	/* Current node in the key-binding tree while resolving a key chain
	 * (nullptr = at the root, awaiting the first chord). */
	const wb::KeyBinding *active_keychain = nullptr;

	/* A menu shown as a preview (IPC preview_menu, wbconf's menu editor):
	 * its own copy, its entries' actions left out. Before `menu`, which
	 * may refer to it, so it goes after it. */
	std::unique_ptr<wb::MenuFile> preview_menu;
	/* The open root/context menu (a compositor-drawn input grab), or null. */
	std::unique_ptr<wb::MenuWidget> menu;
	/* The window menu's contents (built each time it opens; the widget
	 * refers to them) and the window it was opened for, which its entries
	 * act on. */
	std::unique_ptr<wb::MenuFile> client_menu;
	std::unique_ptr<wb::MenuFile> script_menu;  /* the one wb.show_menu opened */
	std::unique_ptr<wb::ApplicationsMenu> applications_menu;  /* <menu type="applications"> */
	struct wb_session_state *sessions = nullptr;  /* xdg-session-management */
	struct wb_toplevel *menu_target = nullptr;

	/* The toplevel whose titlebar button is currently held down (for the
	 * pressed visual + activate-on-release), or null. */
	struct wb_toplevel *frame_pressed = nullptr;

	/* Interactive Alt+Tab task switcher (a keyboard grab) while a trigger
	 * modifier is held, or null. `switcher_windows` is the stable cyclable
	 * list parallel to the OSD entries; `switcher_mods` is the modifier mask
	 * whose release commits the selection. `last_key_modifiers` carries the
	 * modifiers of the key event currently firing an action into run_action. */
	std::unique_ptr<wb::SwitcherWidget> switcher;
	/* The About card (ShowAbout), until a click or a key. */
	std::unique_ptr<wb::AboutCard> about_card;
	/* A question asked (Exit's prompt, End Program?): it has the keyboard
	 * and pointer. */
	std::unique_ptr<wb::ConfirmCard> confirm;
	/* ClickToKill's hint, while it waits for a click. */
	std::unique_ptr<wb::DesktopPopup> pick_hint;
	/* ToggleShowDesktop is on (its windows: hidden_by_show_desktop). */
	bool showing_desktop = false;
	bool show_desktop_busy = false;  /* while it minimizes and restores */
	/* Kill: the process last sent SIGTERM, and when (ms): asked again for
	 * it within 3 s, SIGKILL. */
	pid_t kill_pid = -1;
	int64_t kill_ms = 0;
	/* The desktop count AddDesktop/RemoveDesktop left (0: none), and
	 * rc.xml's number then: kept across reloads while that's unchanged. */
	int runtime_desktops = 0;
	int runtime_desktops_from = 0;
	/* The desktop name shown after switching (<desktops><popupTime>). */
	std::unique_ptr<wb::DesktopPopup> desktop_popup;
	/* Work off the compositor's thread, and its results coming back
	 * (threads.hpp): run on the event loop when main_queue's fd is
	 * readable. */
	std::shared_ptr<wb::MainQueue> main_queue;
	/* Icons kept across menu openings (cleared on reconfigure). */
	std::unique_ptr<wb::IconCache> icon_cache;
	/* Windows' icons, looked for in the background (likewise). */
	std::unique_ptr<wb::IconRequests> window_icons;
	std::unique_ptr<wb::Workers> workers;
	/* Where async work runs (async.hpp): the compositor's thread (with
	 * timers on its event loop), the worker pool, the shared GLib thread. */
	std::unique_ptr<wb::MainScheduler> main_sched;
	std::unique_ptr<wb::WorkerScheduler> worker_sched;
	std::unique_ptr<wb::GLibThread> glib;
	/* The notification daemon's client (notifier.hpp), made when first
	 * used; it goes before the GLib thread. */
	std::unique_ptr<wb::Notifier> notifier;
	/* The commands the user's actions run, and the notice when one fails
	 * (command_feedback.hpp), made when first used. */
	std::unique_ptr<wb::CommandFeedback> command_feedback;
	/* What the user did, as a notice names it ("Super+E", a menu item's
	 * label), while its actions run (wb::UserAction); empty otherwise (a
	 * script, a program or an agent runs them). */
	std::string user_action;
	/* main_sched's timers not fired yet (freed at shutdown). */
	std::unordered_set<struct wb_main_timer *> main_timers;
	struct wl_event_source *main_queue_source = nullptr;
	/* wbconf's Test for the on-screen display: settings not saved yet. */
	std::unique_ptr<wb::DesktopPopup> osd_preview;
	/* "identify" (IPC): each monitor's name, large, on it, for a moment. */
	std::vector<std::unique_ptr<wb::DesktopPopup>> identify_popups;
	std::vector<struct wb_toplevel *> switcher_windows;
	/* NextWindow/PreviousWindow's <monitor> (#367): the monitor whose
	 * windows the cycle goes through (by name), or empty for all. */
	std::string cycle_monitor;
	uint32_t switcher_mods = 0;
	uint32_t last_key_modifiers = 0;

	/* Virtual desktops: the one shown, and the one shown before it
	 * (GoToDesktop's "last"). */
	wb::DesktopIndex current_desktop;
	wb::DesktopIndex last_desktop;

	/* ext-session-lock-v1 state (see session_lock.h), or null. */
	struct wb_session_lock_state *session_lock = nullptr;
	struct wb_startup_state *startup = nullptr;
	/* <idle screenOff>: */
	struct wl_event_source *idle_timer = nullptr;
	int64_t idle_last_activity_ms = 0;  /* <startup> programs */
	/* A key or a pointer button last pressed (wb::ask_now_ms's clock): the
	 * user typing or clicking, as the agent tools' focus guard sees it. */
	double pressed_ms = -1e12;
	/* While a window's ping is out: when to look for its answer. */
	struct wl_event_source *ping_poll = nullptr;

	/* Window capture requests (see init_window_capture). */
	wb::Listener new_window_capture;

	/* Pointer constraints and relative motion (see pointer_constraints.h). */
	struct wlr_pointer_constraints_v1 *pointer_constraints = nullptr;
	struct wlr_relative_pointer_manager_v1 *relative_pointer_manager = nullptr;
	struct wlr_pointer_constraint_v1 *active_constraint = nullptr;
	wb::Listener new_pointer_constraint;
	wb::Listener constraint_keyboard_focus;
	wb::Listener constraint_pointer_focus;

	/* Xwayland (see xwayland.h), or null when off or unavailable. */
	struct wlr_xwayland *xwayland = nullptr;
	wb::Listener new_xwayland_surface;
	wb::Listener xwayland_ready;

	/* ext-workspace-v1 state (see workspace.h), or null. */
	struct wb_workspace_state *workspaces = nullptr;
};

bool wb_create_backend(struct wb_server *server);
bool wb_start_server(struct wb_server *server);
bool wb_terminate(struct wb_server *server);
/* Run the actions of a chosen menu entry, on the window the menu was
 * opened for when it was the window menu. `label`: the entry's. */
void wb_run_menu_actions(struct wb_server *server, std::vector<wb::Action> actions,
		const std::string &label);
/* Open the window menu for the focused window (at the pointer when it is
 * over the window, else at the window's corner). */
void wb_show_client_menu(struct wb_server *server);
void wb_spawn(const char *cmd);
/* An action's command: wb_spawn, and when the user started the action
 * (server->user_action), a notice if it fails (command_feedback.hpp). */
void wb_run_command(struct wb_server *server, const std::string &command);
/* Something the user should know, as a notification (or on the screen,
 * without a daemon for those). */
void wb_tell_user(struct wb_server *server, const std::string &title, const std::string &body);
/* The notification daemon's client; there's none without the GLib thread. */
wb::Notifier *wb_notifier(struct wb_server *server);
/* Tests only (WAYBOX_TEST_GPU_RESET=1): as if the GPU was reset. */
bool wb_test_renderer_lost(struct wb_server *server);
/* Tests only (WAYBOX_TEST_OUTPUTS=1, the headless backend): a monitor
 * plugged in ("add": its name in *name) or unplugged ("remove" *name).
 * False if not. */
bool wb_test_output(struct wb_server *server, const std::string &what, std::string *name);
/* Reload rc.xml/menu.xml/theme and restyle existing window frames. */
/* Read rc.xml again and apply it. False (with why, if asked) when it
 * can't be read: the current settings are kept. */
bool wb_reconfigure(struct wb_server *server, std::string *problem = nullptr);
/* main_sched's timers (async.hpp's sleep_for on the main scheduler). */
void wb_main_timer_add(struct wb_server *server, std::chrono::milliseconds delay,
		std::function<void()> work);
void wb_main_timer_free(struct wb_server *server, struct wb_main_timer *t);

#endif /* server.h */
