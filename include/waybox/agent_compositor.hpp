#ifndef WB_AGENT_COMPOSITOR_HPP
#define WB_AGENT_COMPOSITOR_HPP

/*
 * The compositor's side of org.freedesktop.AgentCompositor1, the interface
 * between the agent hub and the compositor that starts it
 * (doc/agent-tools.md, doc/dbus/org.freedesktop.AgentCompositor1.xml).
 *
 * Peer-to-peer D-Bus on a socket Waybox hands the hub at launch (fd 3,
 * named by AGENT_COMPOSITOR_FD): no bus daemon, no bus name. Served on the
 * shared GLib thread (glib_thread.hpp), never one of its own: calls that
 * need the compositor go through the main thread's queue; properties are
 * answered from a snapshot the main thread keeps current, so the GLib
 * thread never waits on the main one.
 *
 * So far: Hello, and the Locked, Away and AssistantsStopped properties
 * with their changes; the other members answer "not supported" until the
 * steps that bring them.
 *
 * The hub (waybox-agent-hub; WAYBOX_AGENT_HUB names a stand-in) runs while
 * agent tools are on (Enabled=true in agents/tools/settings.ini), and is
 * supervised: restarted after a growing delay when it exits, not asked
 * to, until it has crashed HubRestarts times within a minute; then not
 * again until agent tools are reconfigured. The state it reads (the
 * stopped state above all) is the compositor's, kept through restarts.
 */

#include <sys/types.h>

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

struct wb_server;

/* Whether a window from this toplevel's process is agent UI now: a UI
 * provider with a request open (UiRequest). `pause_ms`: its input pause. */
bool agent_compositor_ui_window(struct wb_server *server, struct wb_toplevel *toplevel,
		double *pause_ms);
/* Starts the hub, if agent tools are on. */
void agent_compositor_init(struct wb_server *server);
/* The providers scripts offer changed (loaded or reloaded): the hub lists
 * them again (ProvidersChanged); their sockets are closed. */
void agent_compositor_providers_changed(struct wb_server *server);
/* Ends the hub (its connection first: it sees its socket close). */
void agent_compositor_finish(struct wb_server *server);
/* Waybox exiting, after agent_compositor_finish: the commands run for
 * agents ended, waited for a bounded moment (the only wait for them). */
void agent_compositor_exit(struct wb_server *server);
/* Settings may have changed: agent tools turned on or off; a hub given up
 * on gets another go. */
void agent_compositor_reconfigure(struct wb_server *server);
/* The lock, away or stopped state may have changed: the hub hears of what
 * did (PropertiesChanged). */
void agent_compositor_state_changed(struct wb_server *server);
/* SIGCHLD: the hub, if it exited. */
void agent_compositor_reap(struct wb_server *server);
/* A question's answer (Answered): "deny", "once", "session" or "timed"
 * (`timed_for` seconds); `closed`: the compositor closed it (why), as denied. */
void agent_compositor_answered(struct wb_server *server, uint32_t id, const std::string &answer,
		uint32_t timed_for, const char *closed, int64_t keep_for = -1);
/* A confirmation's answer (Confirmed): yes or no; `closed`: the compositor
 * closed it (why), as no. */
void agent_compositor_confirmed(struct wb_server *server, uint32_t id, bool yes, const char *closed,
		int64_t mute_for = 0);
/* The stop key (StopKey in the agent tools settings, Super+Escape by
 * default), seen before anything else: true if it was (taken). Stops the
 * assistants; pressed while they're stopped, asks whether to resume.
 * Only while agent tools are on. */
bool agent_compositor_stop_key(struct wb_server *server, uint32_t modifiers, uint32_t keysym);
/* Assistants stopped (the stop key, or StopAssistants from the hub):
 * AssistantsStopped set, the hub's questions closed with no answer,
 * Stopped sent, the user told. Idempotent. */
void agent_compositor_stop(struct wb_server *server);
/* A command run for an agent (run_command, run_action's Execute), by
 * /bin/sh -c as Execute runs it, but in a process group of its own that
 * the stop key ends: its pid, or -1 (no agent tools, stopped, or the fork
 * failed). */
pid_t agent_compositor_run_command(struct wb_server *server, const std::string &command);
/* A press on the agent tools' indicator: true if it was (taken); while
 * stopped, it asks whether to resume. */
bool agent_compositor_indicator_press(struct wb_server *server, double x, double y);
/* A surface proposed resuming (Confirm, kind "resume"): the resume card,
 * if stopped. */
void agent_compositor_propose_resume(struct wb_server *server);
/* "Ask AI about this window": the asks the hub offers (SetOffers), as
 * (id, label); none while assistants are stopped or there's no hub. */
std::vector<std::pair<std::string, std::string>> agent_compositor_asks(struct wb_server *server);
/* The user chose one, on `toplevel` (a physical click): AskAbout to the hub. */
void agent_compositor_ask_about(struct wb_server *server, struct wb_toplevel *toplevel,
		const std::string &ask);
/* Monitors added, removed or moved, or a panel's space changed: the
 * indicator follows. */
void agent_compositor_outputs_changed(struct wb_server *server);
/* A confirmation the compositor asked itself (kind "resume") answered. */
/* A card of the compositor's own answered: its kind, and the answer
 * ("yes", "deny"; for asking about a private window "once", "session",
 * "timed": share, and not ask again for this app, or any). */
void agent_compositor_local_answer(struct wb_server *server, const std::string &kind,
		const std::string &answer);
/* The user became busy, or stopped being (the Busy property). */
void agent_compositor_busy_changed(struct wb_server *server, bool busy);
/* A deliberate act from a physical device (a click, a tap, Space or Enter)
 * given to a client, with its event's serial: an xdg-activation token the
 * client makes from that serial is the user's act (RedeemActivation). */
struct wl_client;
void agent_compositor_physical_act(struct wb_server *server, uint32_t serial, struct wl_client *client);

#endif /* WB_AGENT_COMPOSITOR_HPP */
