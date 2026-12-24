#ifndef WB_AGENT_PORTAL_SESSIONS_HPP
#define WB_AGENT_PORTAL_SESSIONS_HPP

/*
 * The Agent portal's sessions (doc/agent-tools.md, "The Agent portal"),
 * apart from the bus: plain C++, tested on its own.
 *
 * - A session belongs to the verified app id and to the sender (its unique
 *   bus name: one bus connection) that made it; any other sender's call on
 *   it is refused.
 * - One role, fixed by its first Start ("agent" or "provider"): started
 *   again, or asked for the other role's socket, it refuses. A Start the
 *   user refused (or that was withdrawn) leaves it unusable.
 * - A socket only once started, for its own role, one open at a time; the
 *   sockets end with it (the caller closes them, given what's closed).
 */
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace wb::agent {

enum class PortalRole { None, Agent, Provider };

/* "agent" or "provider"; none for anything else. */
std::optional<PortalRole> portal_role(std::string_view name);
const char *portal_role_name(PortalRole role);

/* A request's or session's object path, as portals make them:
 * /org/freedesktop/portal/desktop/KIND/SENDER/TOKEN, SENDER the unique name
 * without its ':' and with '.' as '_'. None if the sender isn't a unique
 * name or the token isn't [A-Za-z0-9_] (1 to 64). */
std::optional<std::string> portal_object_path(std::string_view kind, std::string_view sender,
		std::string_view token);

struct PortalSession {
	std::string handle, sender, app_id;
	PortalRole role = PortalRole::None;
	enum class State { Created, Starting, Started, Ended } state = State::Created;
	std::string profile;   /* once started */
	std::string binding;   /* its app's remembered answer, if any ("" if none) */
	unsigned conn = 0;     /* its open socket's connection, of its role's (0: none) */
	bool answered = false;  /* started by the user's yes now, not a remembered one */
	bool reviewed = false;  /* a provider's: its tools' card was shown for it */
};

class PortalSessions {
public:
	explicit PortalSessions(size_t per_sender) : per_sender_(per_sender) {}

	/* A new session for a verified app; none and why (that path taken, or
	 * the sender has `per_sender` open already). */
	PortalSession *create(const std::string &handle, const std::string &sender,
			const std::string &app_id, std::string *why);
	/* The session at `handle` if `sender` made it; none and why (there's
	 * none, or it's another connection's). */
	PortalSession *owned(const std::string &handle, const std::string &sender, std::string *why);
	/* Starting it as `role`: only once, the role fixed from now on. */
	bool begin_start(PortalSession &s, PortalRole role, std::string *why);
	/* Its Start answered: yes (the profile it got, its binding if any), or
	 * no (unusable from now on). */
	static void started(PortalSession &s, const std::string &profile, const std::string &binding);
	static void refused(PortalSession &s);
	/* Whether a socket of `role` may be handed out on it now (`conn_open`:
	 * whether its last one is still open). */
	static bool may_connect(const PortalSession &s, PortalRole role, bool conn_open, std::string *why);
	/* Whether the user may be asked about `app_id` now (`now_us`, a
	 * monotonic time): at most `per_minute` questions a minute each app,
	 * this one counted if so. */
	bool may_ask(const std::string &app_id, int64_t now_us, size_t per_minute);

	/* Whether a provider's tools may be shown to the user now without the
	 * user asking to see them: once a session, only after the user's own yes
	 * to its Start, or for a manifest they approved already (`approved`); a
	 * question of its app's (may_ask). Counted if so. */
	bool may_review(PortalSession &s, bool approved, int64_t now_us, size_t per_minute);

	/* Ended, taken out: the session at `handle`; every session of a
	 * sender's (its connection gone); every session a binding started (its
	 * remembered answer revoked). */
	std::optional<PortalSession> end(const std::string &handle);
	std::vector<PortalSession> end_sender(const std::string &sender);
	std::vector<PortalSession> end_binding(const std::string &binding);

	PortalSession *find(const std::string &handle);
	size_t size() const { return by_handle_.size(); }
	std::vector<const PortalSession *> all() const;

private:
	size_t per_sender_;
	std::unordered_map<std::string, PortalSession> by_handle_;
	std::unordered_map<std::string, std::deque<int64_t>> asked_;  /* app id → its questions' times */
};

}  // namespace wb::agent

#endif /* WB_AGENT_PORTAL_SESSIONS_HPP */
