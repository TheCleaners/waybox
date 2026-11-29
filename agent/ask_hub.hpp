#ifndef WB_AGENT_ASK_HUB_HPP
#define WB_AGENT_ASK_HUB_HPP

/*
 * "Ask AI about this window", the hub's part (doc/agent-tools.md, "Asking
 * about a window"): the asks offered to the compositor's window menu
 * (SetOffers, with window_menu), kept current as the settings, bindings and
 * agents' descriptions change; the user's click (AskAbout) started: a
 * command with a one-time ticket in its environment, a URL, or for a shared
 * assistant a window grant to its binding's connections; the ticket
 * redeemed at its handshake. On the hub's GLib main loop.
 */
#include <optional>
#include <string>
#include <vector>

#include "asks.hpp"
#include "audit.hpp"
#include "tunables.hpp"

namespace wb::agent {

void ask_hub_start(const Tunables &t, Audit *audit, bool window_menu);
void ask_hub_stop();

/* The settings' asks, read again (the system's and the user's files). */
void ask_hub_settings(AskSettings settings);
/* Bindings or descriptions may have changed: resolved again, the
 * compositor told if what it shows changed. */
void ask_hub_refresh();

/* The user's click: the window (its id), the ask's id, its app id (the
 * window's own, untrusted: it names the window in the question). */
void ask_hub_about(const std::string &window, const std::string &ask, const std::string &app_id);

/* An assistant's ticket, at its handshake, for its binding: what it was
 * started for, once. */
std::optional<AskTickets::Pending> ask_hub_redeem(const std::string &ticket,
		const std::string &binding_id);

/* The stop key: tickets not used yet are dropped. */
void ask_hub_stopped();

/* For surfaces: why each AskWith= name isn't offered. */
const std::vector<std::string> &ask_hub_not_offered();

}  // namespace wb::agent

#endif /* WB_AGENT_ASK_HUB_HPP */
