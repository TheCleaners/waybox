#ifndef _WB_CONFIG_H
#define _WB_CONFIG_H

#include <string>
#include <vector>

#include "waybox/bell_style.hpp"
#include "waybox/action.hpp"
#include "waybox/applications.hpp"
#include "waybox/desktops.hpp"
#include "waybox/keychain.hpp"
#include "waybox/menu.hpp"
#include "waybox/mousebind.hpp"
#include "waybox/output_rules.hpp"
#include "waybox/startup.hpp"
#include "waybox/placement.hpp"
#include "waybox/style.hpp"
#include <optional>
#include <string>

#include "waybox/theme.hpp"
#include "waybox/titlebar_draw.hpp"
#include "waybox/server.h"

struct wb_config {
	struct wb_server *server;
	/* rc.xml's text values: unset (nothing in rc.xml) or the text, empty
	 * included. */
	struct {
		std::optional<std::string> layout;
		std::optional<std::string> model;
		std::optional<std::string> options;
		std::optional<std::string> rules;
		std::optional<std::string> variant;

		bool use_config;
	} keyboard_layout;
	struct libinput_config_t {
		std::optional<std::string> accel_profile;
		std::optional<std::string> accel_speed;
		std::optional<std::string> calibration_matrix;
		std::optional<std::string> click_method;
		std::optional<std::string> dwt;
		std::optional<std::string> dwtp;
		std::optional<std::string> left_handed;
		std::optional<std::string> middle_emulation;
		std::optional<std::string> natural_scroll;
		std::optional<std::string> scroll_button;
		std::optional<std::string> scroll_button_lock;
		std::optional<std::string> scroll_method;
		std::optional<std::string> tap;
		std::optional<std::string> tap_button_map;
		std::optional<std::string> tap_drag;
		std::optional<std::string> tap_drag_lock;

		bool use_config;
	} libinput_config;
	struct {
		int bottom;
		int left;
		int right;
		int top;
	} margins;

	std::vector<wb::KeyBinding> key_bindings;
	std::vector<wb::MouseBinding> mouse_bindings;
	std::vector<wb::AppRule> app_rules;
	wb::PlacementPolicy placement_policy = wb::PlacementPolicy::Smart;
	wb::MenuFile menu;  /* parsed menu.xml (root-menu and submenus) */
	wb::MenuSource menu_source;  /* native widget or external launcher */
	wb::Theme theme;    /* resolved theme (themerc), styles all drawn chrome */
	wb::MenuBehavior menu_behavior;  /* rc.xml <waybox><menu ...> extensions */
	wb::SwitcherBehavior switcher_behavior;  /* rc.xml <waybox><switcher ...> */
	wb::DesktopConfig desktops;  /* rc.xml <desktops> */

	/* rc.xml <waybox><virtualInput allow="unlocked|always|never"/>: when input
	 * from virtual keyboards/pointers (wtype, wlrctl, on-screen keyboards,
	 * remote-desktop tools) is accepted. "unlocked" (default) drops it while
	 * the session is locked, so a client cannot type into the locker;
	 * "always" allows it (e.g. an on-screen keyboard for the lock screen);
	 * "never" ignores virtual devices entirely. */
	enum class VirtualInput { Unlocked, Always, Never };
	VirtualInput virtual_input = VirtualInput::Unlocked;

	/* rc.xml <waybox><xwayland enabled="yes|no"/>: run X11 programs
	 * through Xwayland (started on first use). */
	bool xwayland = true;

	/* rc.xml <waybox><hdr outputs="HDMI-A-1 DP-1"/>: outputs to drive in
	 * HDR10 (BT.2020 primaries, PQ), when the output and renderer can. */
	std::vector<std::string> hdr_outputs;

	/* rc.xml <theme><titleLayout>: the titlebar's items (Openbox's; N icon,
	 * L title, I iconify, M maximize, C close). */
	std::string title_layout = "NLIMC";

	/* rc.xml <theme><icons>: the icon theme for menus, titlebars and the
	 * switcher ("": hicolor only). */
	std::string icon_theme;

	/* rc.xml <waybox><outputs><output name=... mode=... scale=...
	 * position=... transform=... enabled=... adaptiveSync=.../></outputs>:
	 * per-output settings, matched by connector name or make/model/serial. */
	std::vector<wb::OutputRule> output_rules;

	/* rc.xml <waybox><startup><program name=... enabled=... restart=...>
	 * command</program></startup>: programs Waybox starts with the session
	 * (and starts again if they crash). None unless listed. */
	std::vector<wb::StartupProgram> startup;

	/* rc.xml <waybox><idle screenOff="seconds"/>: switch the screens off
	 * after that long without input (0, the default: never). */
	int idle_screen_off_s = 0;

	/* rc.xml <waybox><tearing allow="yes"/>: a fullscreen window that
	 * asks for it (a game with vsync off) is shown without waiting for
	 * the display's refresh. Off unless set. */
	bool allow_tearing = false;

	/* rc.xml <waybox><shortcutsInhibit allow="no"/>: never let a program
	 * (a VM viewer, a remote desktop) take Waybox's key bindings. */
	bool allow_shortcuts_inhibit = true;

	/* rc.xml <waybox><bell flash= color= duration= count= width=
	 * command=/>: what a program ringing the bell does. Nothing unless set
	 * (a Lua "bell" policy may decide instead, ring by ring). */
	wb::BellStyle bell_style;
	/* rc.xml <waybox><cursor theme="Adwaita" size="32"/>: the pointer's
	 * theme and size (else XCURSOR_THEME, XCURSOR_SIZE as Waybox was
	 * started, else the default theme at 24). */
	std::string cursor_theme;
	int cursor_size = 0;  /* 0: not set */
	/* rc.xml <waybox><scripts budget="10"><script>...: Lua scripts to load
	 * (after $XDG_CONFIG_HOME/waybox/init.lua); budget: milliseconds a call
	 * may run. */
	std::vector<std::string> scripts;
	int script_budget_ms = 10;
	std::string bell_command;
	/* rc.xml <waybox><osd position= opacity= cornerRadius= bg= text=
	 * border=/>: the on-screen displays' place and look over the theme's. */
	wb::OsdConfig osd;

	/* rc.xml <waybox><ipc enabled="yes"/>: the scripting socket. Off
	 * unless set. */
	bool ipc_enabled = true;  /* <ipc enabled="no"/> turns it off */
	/* <activation focus="smart|always|never"/>: a window asking to be shown
	 * (a link opened in the browser). smart: focused if it's on this desktop
	 * and you asked (a click, a key); otherwise it, and its desktop, are
	 * marked urgent. always: focused, its desktop shown. never: marked. */
	enum class Activation { Smart, Always, Never } activation = Activation::Smart;

	/* rc.xml <waybox><inputMethod command="fcitx5"><env name="XMODIFIERS"
	 * value="@im=fcitx"/></inputMethod>: the input method (IBus, Fcitx5,
	 * ...) Waybox starts and keeps running, and the variables programs
	 * need to use it. None unless set. */
	std::string input_method;
	std::vector<std::pair<std::string, std::string>> input_method_env;

	/* rc.xml <waybox><edgeTiling enabled="yes|no" range="N"/>: drag a window
	 * to a monitor edge to tile it (halves, corner quarters, maximize at the
	 * top); range is how close to the edge the pointer must be, in pixels. */
	struct {
		bool enabled = true;
		int range = 10;
	} edge_tiling;

	/* rc.xml <waybox><sessionRestore enabled="yes|no"/>: programs that ask
	 * (xdg-session-management) get their windows back where they were. */
	bool session_restore = true;

	/* rc.xml <waybox><titlebar ...>: the decorations' sizes, each unset
	 * unless rc.xml gives it (frame_metrics_for, titlebar_draw.hpp). */
	wb::TitlebarSizes titlebar;
};

/* Startup: read rc.xml into server->config. A broken user rc.xml is
 * reported and the system default used instead (or built-in defaults). */
bool init_config(struct wb_server *server);
/* Reconfigure: read rc.xml into a new config; nullptr (reported) when it is
 * broken, so the caller keeps the current one. */
struct wb_config *reload_config(struct wb_server *server, std::string *problem_out = nullptr);
void deinit_config(struct wb_config *config);
/* A proposed rc.xml, read as Reconfigure would read it, without applying
 * anything: true if it would load; else why not in `problem`. */
bool check_config_text(const std::string &text, std::string *problem);
/* The rc.xml an agent's write_config replaces: the user's own
 * ($XDG_CONFIG_HOME/waybox/rc.xml), when it's the one Waybox reads or
 * there's none yet (the session script's choice once there is); else ""
 * and why not (--config-file, or $WB_RC_XML naming another file while the
 * user's exists). */
std::string agent_rc_file(struct wb_server *server, std::string *why);
/* "W-S-Return" (rc.xml's key syntax) into a keysym and modifier mask;
 * sym 0 if it isn't one. */
void wb_parse_key_combo(const char *spec, uint32_t *sym, uint32_t *modifiers);

#endif
