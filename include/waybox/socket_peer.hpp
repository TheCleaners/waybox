#ifndef WB_SOCKET_PEER_HPP
#define WB_SOCKET_PEER_HPP

/*
 * Which process is at the other end of a server's connection, for Kill on
 * an X11 window where the X server doesn't say (FreeBSD's: XRes gives no
 * LOCAL_CLIENT_PID there, the server asking getpeereid(3), which has no
 * process in it).
 *
 * The kernel's descriptor tables give, for each unix socket a process has
 * open, the socket, the one it's connected to, and how many references
 * its open file has. That pairs the X server's connections with their
 * programs, but not a window with its connection: X doesn't tell. Cutting
 * the window's client off does: of the connections the server had before,
 * the one it no longer has is that client's.
 *
 * A wrong answer would end an innocent program, so there's one only when
 * nothing else is possible, else none and why:
 *  - exactly one connection went (another program leaving in the same
 *    moment makes two);
 *  - one process held its other end, and every reference to it: none
 *    shared with a child, on its way through another socket, or in a
 *    process this user can't look into;
 *  - that process, the same one by its start, still has that very socket,
 *    connected to nothing else since (cut_client_paused, right before a
 *    signal).
 *
 * The server's own ends can be in its children too: Xwayland runs xkbcomp
 * for each new keymap (another keyboard's key, the one asking for Kill
 * included), and it has them all until it's done.
 */
#include <sys/types.h>

#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace wb {

/* One descriptor of a process that's a socket. */
struct SocketEnd {
	pid_t pid = 0;
	int fd = -1;
	uint64_t self = 0;  /* the socket, by its kernel address */
	uint64_t peer = 0;  /* the one it's connected to; 0: none, or not a unix socket */
	int refs = 0;       /* references to its open file, descriptors or not */
	bool operator==(const SocketEnd &) const = default;
};

struct SocketProcess {
	pid_t pid = 0;
	pid_t parent = 0;
	double started = 0;  /* on proc_clock()'s clock */
};

/* The process at a connection's other end. */
struct SocketHolder {
	pid_t pid = 0;
	double started = 0;
	SocketEnd conn{};  /* the connection, as the server had it */
};

/* The connection in `before` that's no longer in `after` (one server's
 * sockets), if it's the only one. */
std::optional<SocketEnd> cut_connection(std::span<const SocketEnd> before,
		std::span<const SocketEnd> after);
/* The one process among `ends` with the other end of `conn`, if it has
 * every reference to it. */
std::optional<pid_t> sole_holder(std::span<const SocketEnd> ends, const SocketEnd &conn);
/* The server at the other end of `conn`: the one process with it, or the
 * one whose children, and theirs, are all the others with it; every
 * reference to it theirs. */
std::optional<pid_t> server_holder(std::span<const SocketEnd> ends,
		std::span<const SocketProcess> processes, const SocketEnd &conn);
/* Whether `ends` (one process's) has the other end of `conn`, the server's
 * and cut off, and every reference to it. (Its peer's still that one while
 * a child of the server has it.) */
bool holds_cut_end(std::span<const SocketEnd> ends, const SocketEnd &conn);

/* A server's connections and who's at their other ends, at one moment. */
struct ServerConnections {
	pid_t server = 0;
	std::vector<SocketEnd> conns;  /* the server's sockets */
	std::vector<SocketEnd> ends;   /* those of all of this user's processes */
	std::vector<SocketProcess> processes;
};

/* The connections of the server this process's socket `fd` is connected
 * to. None where the system doesn't tell (Linux too, where the X server
 * does), or the server isn't known for certain. */
std::optional<ServerConnections> server_connections(int fd);

struct CutClient {
	std::optional<SocketHolder> holder{};
	std::string_view why{};  /* without one: why */
};
/* Whose connection the server cut off since `before`. Asked once the
 * server has answered that it did. */
CutClient cut_client(const ServerConnections &before);

/* Whether `client` (this user's own: no other's is ever found) is, right
 * now, the process it was, started by `when`, paused (stopped, or held by
 * a tracer), and still holds its cut-off socket. */
bool cut_client_paused(const SocketHolder &client, double when);

}  // namespace wb

#endif /* WB_SOCKET_PEER_HPP */
