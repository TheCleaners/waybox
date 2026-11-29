#ifndef WB_AGENT_ASKS_HPP
#define WB_AGENT_ASKS_HPP

/*
 * "Ask AI about this window" (doc/agent-tools.md, "Asking about a
 * window"), the parts without I/O: the settings' AskWith= and [Ask NAME]
 * sections, each ask resolved against the bindings and the agents'
 * descriptions, the question an ask starts with, and the one-time tickets
 * of assistants started for a question. Pure; unit-tested.
 */
#include <chrono>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "waybox/agent_clients.hpp"

namespace wb::agent {

/* One [Ask NAME] section: each part only if it gives it. */
struct AskSection {
	std::optional<std::string> label, binding, ask;
	std::optional<bool> shared;
};

/* The settings' asks: the system's file first, then the user's over it
 * (AskWith= replaced whole; each section's keys one by one). */
struct AskSettings {
	std::vector<std::string> ask_with;
	std::map<std::string, AskSection> sections;
	void apply(std::string_view ini_text, std::vector<std::string> &notes);
};

/* A binding, as asks need it. */
struct AskBinding {
	std::string id, label, integration;
};

/* An ask resolved: what the menu shows, and how it starts. */
struct Ask {
	std::string id;             /* its AskWith= name */
	std::string label;          /* the menu's */
	std::string binding_id, binding_label;
	std::string ask;            /* a command (%q) or a URL (%u) */
	bool shared = false;
	/* The description the command came from, when it did (a sandboxed
	 * app's runs in its sandbox); none for the user's own Ask=. */
	std::optional<wb::AgentClient> from;
	bool is_url() const;
};

/* At most this many asks are offered (the compositor's own limit). */
inline constexpr size_t kMaxAsks = 32;

/* The asks offered, in AskWith= order; why each other one isn't, in
 * `not_offered` ("NAME: why"). */
std::vector<Ask> resolve_asks(const AskSettings &settings, const std::vector<AskBinding> &bindings,
		const std::vector<wb::AgentClient> &clients, std::vector<std::string> &not_offered);

/* The question an ask starts with: the window by its id and app id (the
 * app id is its own: quoted as such), never its title. */
std::string ask_question(std::string_view window, std::string_view app_id);

/* A window grant's reach (calls.cpp holds them): for one window, held by
 * one connection (a started assistant's) or by a binding's connections (a
 * shared one's), until a time. */
struct WindowGrantScope {
	std::string window, binding;  /* binding: a shared one's ("" else) */
	unsigned conn = 0;            /* a started one's (0 else) */
	std::chrono::steady_clock::time_point until;
};
/* Whether it covers a call on `window` by connection `conn` (of binding
 * `binding`, "" if unbound) at `now`. */
bool window_grant_covers(const WindowGrantScope &g, std::string_view window, unsigned conn,
		std::string_view binding, std::chrono::steady_clock::time_point now);

/* One-time tickets for assistants started for a question (AGENT_TOOLS_ASK). */
class AskTickets {
public:
	struct Pending {
		std::string binding_id, window, ask;
		std::chrono::steady_clock::time_point made;
		std::string app_id;  /* the window's own (shown with the grant) */
	};
	/* A new ticket (128 random bits, hex) for that binding and window;
	 * "" if no randomness could be had. */
	std::string mint(Pending p);
	/* The ticket's, once: only within `ttl`, only for the binding it was
	 * made for; used or not, it's gone. */
	std::optional<Pending> redeem(const std::string &ticket, const std::string &binding_id,
			std::chrono::steady_clock::time_point now, std::chrono::milliseconds ttl);
	/* Tickets past `ttl` dropped; all of them (the stop key). */
	void expire(std::chrono::steady_clock::time_point now, std::chrono::milliseconds ttl);
	void clear() { by_ticket_.clear(); }
	size_t size() const { return by_ticket_.size(); }

private:
	std::unordered_map<std::string, Pending> by_ticket_;
};

}  // namespace wb::agent

#endif /* WB_AGENT_ASKS_HPP */
