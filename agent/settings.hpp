#ifndef WB_AGENT_SETTINGS_HPP
#define WB_AGENT_SETTINGS_HPP

/*
 * The hub's levels from the settings, kept current (doc/agent-tools.md,
 * "How raises wait for a confirmation"), on the hub's GLib main loop:
 * - read: the distribution's settings, the confirmed values
 *   ($XDG_STATE_HOME/agents/tools/confirmed.ini), the user's file;
 * - the user's file and what they confirmed left out when the system's say
 *   UserSettings=ignore;
 * - the user's file watched: read again when it changes;
 * - lowerings applied at once, and written as confirmed;
 * - raises sent to the compositor to confirm (Confirm, kind "level"), one
 *   confirmation at a time; "yes" applies exactly the values it showed,
 *   by their digest; "no" leaves them waiting, not asked again until the
 *   file changes;
 * - agents told their tools changed (tools/list_changed);
 * - the audit records lowerings, confirmations and refusals.
 */
#include <cstdint>
#include <string>

#include "waybox/json.hpp"

namespace wb::agent {

class Audit;
struct Tunables;

/* Reads the settings and gives agents their levels; `watch`: the user's
 * file watched, and raises sent to be confirmed (once the compositor link
 * is up). */
void settings_start(const Tunables &t, Audit *audit, bool watch);
void settings_stop();
/* The compositor's answer (Confirmed). */
void settings_confirmed(uint32_t id, bool yes, const std::string &closed);
/* Read again now (the screen was unlocked: a closed confirmation asked
 * anew). */
void settings_reload();
/* Values the file raises, unconfirmed, for surfaces (AgentHub1's
 * Unconfirmed). */
json::Array settings_unconfirmed_state();
/* Why the user's file doesn't count ("": it does), as the system's files
 * are now: nothing to raise then, nothing to confirm. */
std::string settings_ignored();
/* A surface proposed it (Propose, kind "level"): the waiting raises asked
 * about again, even those kept as they were; false if none wait. */
bool settings_propose();
/* The stop key: the compositor closed its confirmation with no answer;
 * what it showed waits, not asked again until the file changes. */
void settings_stopped();

}  // namespace wb::agent

#endif /* WB_AGENT_SETTINGS_HPP */
