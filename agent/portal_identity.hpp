#ifndef WB_AGENT_PORTAL_IDENTITY_HPP
#define WB_AGENT_PORTAL_IDENTITY_HPP

/*
 * Who calls the Agent portal (doc/agent-tools.md, "How the caller's app id
 * is known"): a sandboxed app's id, from the bus's credentials for the
 * sender, never from what the caller says. Plain C++, so it's tested on
 * its own.
 *
 * - The process as a pidfd (the bus's ProcessFD), not a PID, which can be
 *   reused: without one, no app id (the portal offers nothing there).
 * - Flatpak: the process's /.flatpak-info, read through /proc/PID/root as
 *   xdg-desktop-portal reads it (the app can't write it), the pidfd
 *   checked again afterwards (the same process, still running).
 * - Snap: the process's AppArmor label from the bus (snap.NAME.APP,
 *   enforced), as "snap.NAME", xdg-desktop-portal's form.
 * - Anything else isn't sandboxed: refused (a host agent uses the shim).
 */
#include <sys/types.h>

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace wb::agent {

/* What the bus says of a sender (GetConnectionCredentials). */
struct BusCreds {
	std::optional<uint32_t> uid;  /* UnixUserID */
	int pidfd = -1;               /* ProcessFD (borrowed), -1 if the bus gave none */
	std::optional<std::string> label;  /* LinuxSecurityLabel, if the bus gave one */
};

struct AppIdentity {
	std::string app_id;
	enum class Kind { Flatpak, Snap } kind = Kind::Flatpak;
};

/* An app id as Flatpak names apps (reverse-DNS: at least three parts of
 * [A-Za-z0-9_-], none starting with a digit, at most 255): so never the
 * "snap.INSTANCE" a Snap is known by. */
bool portal_valid_app_id(std::string_view id);

/* The app a /.flatpak-info names: its [Application] name; none for a
 * runtime run on its own ([Runtime]) or a name that isn't an app id. */
std::optional<std::string> flatpak_app_id(std::string_view info);

/* The app an AppArmor label names, "snap.INSTANCE" ("snap.INSTANCE.APP
 * (enforce)", or a hook's "snap.INSTANCE.hook.NAME (enforce)"); none for
 * any other label, or a profile that isn't enforced (a devmode snap's,
 * which could take another's). A trailing NUL (the bus's ay) is allowed. */
std::optional<std::string> snap_app_id(std::string_view label);

/* The process a pidfd holds, as this system numbers it: 0 if it isn't a
 * pidfd, -1 if that process has ended. */
pid_t pid_of_pidfd(int pidfd);

/* The sender's app, for certain, or why not (`why`). `me`: this user,
 * the only one whose apps are served. */
std::optional<AppIdentity> app_of(const BusCreds &creds, uid_t me, std::string *why);
/* The same, /.flatpak-info read by `read_info` (process, `host` set when
 * it has none, `why`): for tests. */
using FlatpakInfoReader = std::function<std::optional<std::string>(pid_t pid, bool *host, std::string *why)>;
std::optional<AppIdentity> app_of(const BusCreds &creds, uid_t me, std::string *why,
		const FlatpakInfoReader &read_info);

}  // namespace wb::agent

#endif /* WB_AGENT_PORTAL_IDENTITY_HPP */
