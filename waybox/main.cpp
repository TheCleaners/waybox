#include <signal.h>
#include <stdio.h>
#include <unistd.h>

#include <vector>

#include "script.h"
#include "waybox/agent_compositor.hpp"
#include "waybox/server.h"
#include "version.h"
#include "idle.h"
#include "startup_supervisor.h"
#include "ipc.h"
#include "waybox/menu_widget.hpp"
#include "waybox/switcher_widget.hpp"
#include "waybox/about_card.hpp"
#include "waybox/confirm_card.hpp"
#include "waybox/command_feedback.hpp"
#include "waybox/desktop_popup.hpp"
#include "waybox/notifier.hpp"

bool show_help(char *name) {
	printf(_("Syntax: %s [options]\n"), name);
	printf(_("\nOptions:\n"));
	printf(_("  --help              Display this help and exit\n"));
	printf(_("  --version           Display the version and exit\n"));
	/* TRANSLATORS: If you translate FILE, be sure the text remains aligned. */
	printf(_("  --config-file FILE  Specify the path to the config file to use\n"));
	printf(_("  --sm-disable        Accepted for Openbox compatibility; does nothing\n"));
	printf(_("  --startup CMD       Run CMD after starting\n"));
	printf(_("  --debug             Display debugging output\n"));
	printf(_("\nOther Openbox options aren't accepted, "
				"mostly due to them being nonsensical on Wayland.\n"));

	return true;
}

struct wb_server server = {};
/* Signals are delivered through the Wayland event loop (signalfd), so the
 * handlers run between events rather than interrupting arbitrary code: a
 * reconfigure frees and rebuilds the config, which is not safe mid-render. */
static int handle_signal(int sig, void *data) {
	auto *srv = static_cast<struct wb_server *>(data);
	switch (sig) {
		case SIGINT:
		case SIGTERM:
			wl_display_terminate(srv->wl_display);
			break;
		case SIGUSR1:
			/* Openbox uses SIGUSR1 to restart and SIGUSR2 to reconfigure;
			 * a Wayland compositor cannot restart under its clients, so both
			 * reconfigure. */
		case SIGUSR2:
			wb_reconfigure(srv);
			break;
		case SIGCHLD:
			startup_reap(srv);
			scripts_reap(srv);
			agent_compositor_reap(srv);
			if (srv->command_feedback != nullptr)
				srv->command_feedback->reap();
			break;
	}
	return 0;
}

int main(int argc, char **argv) {
#ifdef USE_NLS
	setlocale(LC_ALL, "");
	bindtextdomain(GETTEXT_PACKAGE, LOCALEDIR);
	textdomain(GETTEXT_PACKAGE);
#endif

	/* Each --startup's: the session script passes its own (the autostart
	 * scripts) before the user's. */
	std::vector<const char *> startup_cmds;
	enum wlr_log_importance debuglevel = WLR_ERROR;
	if (argc > 1) {
		for (int i = 1; i < argc; i++) {
			if (strcmp("--debug", argv[i]) == 0 || strcmp("-v", argv[i]) == 0) {
				debuglevel = WLR_INFO;
			} else if (strcmp("--startup", argv[i]) == 0 || strcmp("-s", argv[i]) == 0) {
				if (i < argc - 1) {
					startup_cmds.push_back(argv[++i]);
				} else {
					fprintf(stderr, _("%s requires an argument\n"), argv[i]);
				}
			} else if (strcmp("--version", argv[i]) == 0 || strcmp("-V", argv[i]) == 0) {
				printf(PACKAGE_NAME " " WB_BUILD_VERSION "\n");
				return 0;
			} else if (strcmp("--help", argv[i]) == 0 || strcmp("-h", argv[i]) == 0) {
				show_help(argv[0]);
				return 0;
			} else if (strcmp("--config-file", argv[i]) == 0) {
				if (i < argc - 1) {
					server.config_file = argv[++i];
				} else {
					fprintf(stderr, _("%s requires an argument\n"), argv[i]);
				}
			} else if (strcmp("--sm-disable", argv[i]) == 0) {
				/* Openbox's; there's no session manager to leave out. */
			} else if (argv[i][0] == '-') {
				show_help(argv[0]);
				return 1;
			}
		}
	}

	wlr_log_init(debuglevel, nullptr);

	if (wb_create_backend(&server)) {
		wlr_log(WLR_INFO, "%s", _("Successfully created backend"));
	} else {
		wlr_log(WLR_ERROR, "%s", _("Failed to create backend"));
		exit(EXIT_FAILURE);
	}

	wlr_log(WLR_INFO, "%s %s", PACKAGE_NAME, WB_BUILD_VERSION);
	/* Programs Waybox starts (wbconf, scripts) can tell which build runs. */
	setenv("WAYBOX_VERSION", WB_BUILD_VERSION, true);
	/* Before the server starts: by then programs (and tests) see its log and
	 * its socket, and a signal not listened for yet would end it. What comes
	 * while it starts, a script's program ending too, is handled once the
	 * loop runs. */
	struct wl_event_source *signal_sources[5];
	int n_signal_sources = 0;
	for (int sig : {SIGINT, SIGTERM, SIGUSR1, SIGUSR2, SIGCHLD}) {
		signal_sources[n_signal_sources++] = wl_event_loop_add_signal(
				server.wl_event_loop, sig, handle_signal, &server);
	}
	/* (event sources are not freed with the loop: before it goes) */
	auto stop_listening = [&] {
		for (int i = 0; i < n_signal_sources; i++) {
			if (signal_sources[i] != nullptr)
				wl_event_source_remove(signal_sources[i]);
		}
	};
	if (wb_start_server(&server)) {
		wlr_log(WLR_INFO, "%s", _("Successfully started server"));
	} else {
		wlr_log(WLR_ERROR, "%s", _("Failed to start server"));
		stop_listening();
		wb_terminate(&server);
		exit(EXIT_FAILURE);
	}

	/* The input method's variables first: the autostart script, and what
	 * it starts and hands to D-Bus, need them too. */
	startup_apply_env(&server);
	for (const char *cmd : startup_cmds)
		wb_spawn(cmd);  /* the scripting socket open: it gets WAYBOX_SOCK */
	startup_apply(&server);
	idle_reconfigured(&server);  /* start counting for <idle screenOff> */

	wl_display_run(server.wl_display);

	stop_listening();
	wb_terminate(&server);

	return 0;
}
