#ifndef WB_AGENT_HUB_STATE_HPP
#define WB_AGENT_HUB_STATE_HPP

/*
 * The hub's state for surfaces (doc/agent-tools.md, "State for surfaces";
 * doc/dbus/org.waybox.AgentHub1.xml): org.waybox.AgentHub1 on the session
 * bus, for panels and settings to show, and to take away from (revoke,
 * stop), never to give.
 *
 * Properties come from the hub's parts (agents, providers, calls,
 * settings), each its own as JSON; a change anywhere is coalesced (an idle
 * callback) and sent as PropertiesChanged for the properties that did
 * change. Calls are signalled as they start and end, metadata only: never
 * arguments, never a provider's own text (CallEnded's message is the
 * hub's). No session bus: nothing published, said in the log.
 *
 * So far: Version, Deprecated, Agents, Providers, Grants, Active, Pending,
 * Unconfirmed, Watching (Bindings empty until bindings come); CallStarted,
 * CallEnded; RecentCalls, Revoke, RevokeAll, Stop; Propose for "level"
 * (the waiting raises asked again) and "resume" (the compositor's card),
 * at most 3 a minute. Propose's other kinds and RefuseProvider answer "not
 * supported" until the steps that bring them.
 */
#include <cstdint>

#include "waybox/json.hpp"

namespace wb::agent {

class Audit;

/* Owns the bus name, once connected; `audit` records what surfaces do. */
void hub_state_start(Audit *audit, size_t recent_max);
void hub_state_stop();
/* Something shown may have changed: properties looked at again (soon,
 * once). */
void hub_state_changed();
/* A provider's tools, shown to the user to approve (the compositor's
 * confirmation): its arguments, as assistants will read them. `by_app`:
 * a sandboxed app's own doing (the card says a program asked). */
void hub_state_review_provider(const std::string &id, bool by_app = false);
/* The assistants stopped: the compositor's cards for the hub dropped. */
void hub_state_stopped();
/* The user's "don't ask again" on a program's card: its Propose refused
 * until then. `key` is its bus connection (unique name): the mute goes
 * when that program quits. */
void hub_state_mute(const std::string &key, int64_t until);
/* The window mutes kept at `path` (and kept there from now on): through
 * restarts. */
void hub_state_load_mutes(const std::string &path);
/* Until when the user muted the windows (agent UI) of the agents with this
 * mute key (agents_mute_key); 0: not muted. */
int64_t hub_state_windows_muted(const std::string &key);
/* An agent left: a mute of its connection alone goes with it. */
void hub_state_agent_left(unsigned conn);
/* ProposeRate (the tunables'). */
void hub_state_set_propose_rate(size_t per_minute);
/* A call about to run, and one that ended (as the audit has them: no
 * arguments are taken from these). */
void hub_state_call_started(const json::Object &call);
void hub_state_call_ended(const json::Object &call);
/* The compositor's answer to a binding's confirmation: yes, the binding
 * made (exactly the profile and label shown). */
void hub_state_confirmed(uint32_t id, bool yes);
/* CallEnded's message: the hub's own words for an outcome. */
std::string hub_state_message(const std::string &outcome, const std::string &why);

}  // namespace wb::agent

#endif /* WB_AGENT_HUB_STATE_HPP */
