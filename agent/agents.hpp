#ifndef WB_AGENT_AGENTS_HPP
#define WB_AGENT_AGENTS_HPP

/*
 * The hub's agent socket ($XDG_RUNTIME_DIR/agents/tools/agent): shims
 * connect, send the handshake, then speak MCP (mcp_agent.hpp). On the
 * hub's GLib main loop. For now every agent is at "safe": bindings and
 * their tokens come with the settings (doc/agent-tools.md, step 3).
 *
 * Per connection: the agent's credentials from the socket (only this
 * user's), the handshake within HandshakeWait, messages of at most
 * MaxFrame; the agent done sending (its side half-closed), the hub answers
 * what's left, then closes.
 */
#include <string>
#include <vector>

#include "tool_list.hpp"
#include "tunables.hpp"
#include "waybox/json.hpp"

namespace wb::agent {

/* Listens at `path` (a stale socket there is replaced), with the hub's
 * tunables (MaxFrame, MaxQueued, MaxAgents, MaxListens, HandshakeWait). */
bool agents_listen(const std::string &path, const std::string &hub_version,
		const Tunables &t);
/* A sandboxed agent's socket from the Agent portal (the hub's end, `fd`,
 * taken): no handshake (the portal verified its app id; its profile is
 * the one its Start gave), otherwise as any agent. Its connection's id, or
 * 0 if it can't be taken now (MaxAgents, not listening: `fd` closed). */
struct PortalAgent {
	std::string app_id, profile;
	std::string binding;  /* its app's remembered answer ("": none) */
};
unsigned agents_adopt(int fd, const PortalAgent &a);
/* Whether a connection is still open. */
bool agents_open(unsigned conn);
/* Closed by the hub (its portal session ended): its calls end with it. */
void agents_close(unsigned conn, const char *why);
/* Closes every agent's connection and the socket. */
void agents_stop();
/* The screen is locked (or not): calls are refused meanwhile (the
 * WhileLocked guard). */
void agents_set_locked(bool locked);
/* Where connections are recorded (the hub's audit). */
void agents_set_audit(class Audit *audit);
/* The profile an agent without a binding gets (the settings' preset). */
std::string agents_default_profile();
/* The levels the settings give tools. */
void agents_set_levels(const class LevelSettings &levels);
/* A binding removed: the connections it bound closed (they come back with
 * the default levels). */
void agents_drop_binding(const std::string &binding);
/* What mutes a connection's windows (agent UI): its binding's key,
 * else only that connection's; "" if it isn't one (not connected yet).
 * `label`: the name to show it by. */
std::string agents_mute_key(unsigned conn, std::string *label);
/* The connections that key mutes. */
std::vector<unsigned> agents_with_mute_key(const std::string &key);
/* What the hub knows of a connection's program (its executable, for a
 * binding's confirmation: shown, not trusted). */
std::string agents_shown(unsigned conn);
/* The connected agents, for surfaces (AgentHub1's Agents). */
json::Array agents_state();
/* What's offered changed (a provider, the levels): each agent is told. */
void agents_tools_changed();
/* What each profile's agents are listed ([Profile NAME] List=); agents
 * told if theirs changed. */
void agents_set_list(ListSettings lists);

}  // namespace wb::agent

#endif /* WB_AGENT_AGENTS_HPP */
