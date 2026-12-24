#ifndef WB_AGENT_PORTAL_HPP
#define WB_AGENT_PORTAL_HPP

/*
 * The Agent portal's interim frontend (doc/agent-tools.md, "The Agent
 * portal: sandboxed agents and providers"; "Names"): the interface
 * org.freedesktop.portal.Agent at /org/freedesktop/portal/desktop, owned
 * as org.waybox.portal.Agent until xdg-desktop-portal carries it.
 *
 * - **A bus connection of its own,** opened for it alone, owning only that
 *   name and exporting only that interface (and its sessions' and
 *   requests' objects), so a sandbox's one --talk-name reaches nothing
 *   else of the hub's. It talks to the rest of the hub in-process.
 * - **Identity from the bus:** every call's sender is looked up
 *   (GetConnectionCredentials: its pidfd, its security label), its app id
 *   known for certain (portal_identity.hpp) or the call refused; host
 *   programs are refused (they use the shim).
 * - **Sessions** bound to the app id and the sender's connection, one role
 *   each, fixed by the first Start (portal_sessions.hpp). Start asks the
 *   user through the compositor (Confirm, kind "portal"), unless the app
 *   presents a restore token its remembered answer gave it.
 * - **Restore tokens** bound to the app id and role (bindings.hpp): one
 *   use each, a new one with each Start; another app's refused and logged.
 * - **Sockets end with their session:** closed when it's closed, when the
 *   sender's connection goes, or when its remembered answer is revoked.
 *
 * Role "agent" so far: ConnectAgent hands out a socket that speaks MCP to
 * the hub, as a shim's does, without a handshake. Role "provider"
 * (RegisterProvider) isn't offered yet: Start refuses it.
 */
#include <cstdint>
#include <string>

#include "tunables.hpp"

namespace wb::agent {

class Audit;

/* Connects to the session bus on a connection of its own and takes the
 * name (no session bus, or the name someone else's: said, and no portal). */
void portal_start(Audit *audit, const Tunables &t);
void portal_stop();
/* The compositor's answer to a confirmation: true if it was a portal
 * Start's (then handled). */
bool portal_confirmed(uint32_t id, bool yes, const std::string &closed);
/* A binding revoked: the sessions it started end, their sockets closed. */
void portal_binding_revoked(const std::string &binding);

}  // namespace wb::agent

#endif /* WB_AGENT_PORTAL_HPP */
