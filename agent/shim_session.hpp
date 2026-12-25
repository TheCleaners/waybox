#ifndef WB_AGENT_SHIM_SESSION_HPP
#define WB_AGENT_SHIM_SESSION_HPP

/*
 * What the shim keeps of an agent's MCP session, so it can pick up where
 * the agent was when the hub restarts (doc/agent-tools.md, "The hub's
 * lifetime"), without I/O:
 * - the agent's initialize (older revisions), or its open
 *   subscriptions/listen requests (2026-07-28), replayed to the new hub,
 *   their replies there swallowed (the agent has them already);
 * - the requests still unanswered when the hub went: each tools/call ends
 *   as outcome unknown ("may or may not have taken effect"), never "try
 *   again"; anything else (a list, a ping: nothing done) gets an error
 *   saying to ask again;
 * - then the agent is told the tools may have changed.
 * Pure; unit-tested.
 */
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace wb::agent {

class ShimSession {
public:
	/* A line from the agent, on its way to the hub. */
	void from_agent(std::string_view line);
	/* A line from the hub: whether it goes on to the agent (a reply to a
	 * replay doesn't). */
	bool from_hub(std::string_view line);

	/* The hub went away: what the agent is owed now (but for an
	 * initialize not answered yet: the new hub answers that one). */
	std::vector<std::string> lost();
	/* The lines that pick up the session on a new hub (after the
	 * handshake). */
	std::vector<std::string> replay();
	/* Once replayed: what the agent is told (its tools may have changed). */
	std::vector<std::string> after_replay() const;

	size_t unanswered() const { return pending_.size(); }

private:
	/* The agent still waits for its initialize's answer: the next hub's. */
	bool initializing() const;
	struct Pending {
		std::string method;
		std::string id_json;  /* the id, as sent */
		bool stateless = false;
	};
	std::unordered_map<std::string, Pending> pending_;  /* by the id's JSON */
	std::string initialize_, initialized_;    /* the older era's lines */
	std::unordered_map<std::string, std::string> listens_;  /* open listens: id JSON → line */
	std::unordered_set<std::string> tool_listens_;      /* those asking for tool changes */
	std::unordered_set<std::string> swallow_replies_;   /* ids of replayed requests */
	std::unordered_set<std::string> swallow_acks_;      /* listens whose new ack is swallowed */
};

/* What an agent gets for a call cut short by a hub restart. */
inline constexpr const char *kHubRestartedText =
		"The desktop's hub restarted while this ran: it may or may not have taken effect. "
		"Check before doing it again.";

}  // namespace wb::agent

#endif /* WB_AGENT_SHIM_SESSION_HPP */
