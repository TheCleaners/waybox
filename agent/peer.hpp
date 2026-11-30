#ifndef WB_AGENT_PEER_HPP
#define WB_AGENT_PEER_HPP

/*
 * Who's on the other end of a local socket, from the socket itself: its
 * user and process, and a process's program. Plain C++ (the shim has no
 * GLib), for the hub (its agents, shown and audited) and the shim (the
 * hub's program, checked before the token goes).
 */
#include <sys/types.h>

#include <optional>
#include <functional>
#include <string>
#include <vector>

namespace wb::agent {

struct Peer {
	uid_t uid = 0;
	pid_t pid = 0;  /* 0: the system doesn't say */
};

/* The peer's credentials; nothing if they can't be had. */
std::optional<Peer> peer_of(int fd);

/* The process's parent; 0 if unknown (or init). */
pid_t parent_of(pid_t pid);

/* The program a process runs, as an absolute path; "" if unknown. On
 * Linux one replaced on disk since it started (an install over it) still
 * names its path; FreeBSD can't name it (see replaced_program_name). */
std::string executable_of(pid_t pid);
/* A process's working folder ("" if unreadable). */
std::string working_dir_of(pid_t pid);
/* A process's arguments (argv, as it started; empty if unreadable). */
std::vector<std::string> arguments_of(pid_t pid);

/* Where the system can't name a program replaced on disk since it
 * started (FreeBSD), the process's own name (as the system keeps it);
 * "" elsewhere, or if unknown. Weaker than the path: a fallback only. */
std::string replaced_program_name(pid_t pid);

}  // namespace wb::agent

#endif
