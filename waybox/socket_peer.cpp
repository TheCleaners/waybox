/*
 * Which process is at the other end of a server's connection
 * (socket_peer.hpp).
 */
#include "waybox/socket_peer.hpp"

#include "waybox/platform.hpp"

#include <algorithm>

#if defined(__FreeBSD__)
#include <sys/param.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <unistd.h>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <iterator>
#elif defined(__linux__)
/* (not needed: the X server tells there, with XRes) */
#else
WB_PLATFORM_FALLBACK("the program of an X11 connection (End Program can't end a paused one)")
#endif

namespace wb {

std::optional<SocketEnd> cut_connection(std::span<const SocketEnd> before,
		std::span<const SocketEnd> after) {
	std::optional<SocketEnd> cut;
	for (const SocketEnd &b : before) {
		/* (its peer too: a new connection can get a closed one's descriptor
		 * and address, but not its peer's while a program still has that) */
		if (std::ranges::any_of(after, [&b](const SocketEnd &a) {
				return a.fd == b.fd && a.self == b.self && a.peer == b.peer; }))
			continue;
		if (cut)
			return std::nullopt;
		cut = b;
	}
	return cut;
}

std::optional<pid_t> sole_holder(std::span<const SocketEnd> ends, const SocketEnd &conn) {
	if (conn.self == 0 || conn.peer == 0)
		return std::nullopt;
	pid_t pid = 0;
	int seen = 0, refs = 0;
	for (const SocketEnd &e : ends) {
		if (e.self != conn.peer)
			continue;
		if (e.peer != conn.self || (pid != 0 && e.pid != pid))
			return std::nullopt;
		pid = e.pid;
		++seen;
		refs = std::max(refs, e.refs);
	}
	if (pid == 0 || seen != refs)
		return std::nullopt;
	return pid;
}

std::optional<pid_t> server_holder(std::span<const SocketEnd> ends,
		std::span<const SocketProcess> processes, const SocketEnd &conn) {
	if (conn.self == 0 || conn.peer == 0)
		return std::nullopt;
	std::vector<pid_t> holders;
	int seen = 0, refs = 0;
	for (const SocketEnd &e : ends) {
		if (e.self != conn.peer)
			continue;
		if (e.peer != conn.self)
			return std::nullopt;
		++seen;
		refs = std::max(refs, e.refs);
		if (std::ranges::find(holders, e.pid) == holders.end())
			holders.push_back(e.pid);
	}
	if (seen != refs)
		return std::nullopt;
	/* (one whose parent isn't among them: the others all come from it) */
	std::optional<pid_t> server;
	for (pid_t pid : holders) {
		auto p = std::ranges::find(processes, pid, &SocketProcess::pid);
		if (p == processes.end())
			return std::nullopt;
		if (std::ranges::find(holders, p->parent) != holders.end())
			continue;
		if (server)
			return std::nullopt;
		server = pid;
	}
	return server;
}

bool holds_cut_end(std::span<const SocketEnd> ends, const SocketEnd &conn) {
	if (conn.self == 0 || conn.peer == 0)
		return false;
	int seen = 0, refs = 0;
	for (const SocketEnd &e : ends) {
		if (e.self != conn.peer)
			continue;
		if (e.peer != 0 && e.peer != conn.self)
			return false;
		++seen;
		refs = std::max(refs, e.refs);
	}
	return seen > 0 && seen == refs;
}

#if defined(__FreeBSD__)

namespace {

/* A sysctl's list, whole: one that could've been cut short for room is
 * asked for again (a descriptor missing from it would look closed). */
std::optional<std::vector<std::byte>> sysctl_list(std::span<const int> mib, size_t record) {
	std::vector<std::byte> buf;
	for (int attempt = 0; attempt < 8; ++attempt) {
		size_t len = 0;
		if (sysctl(mib.data(), static_cast<u_int>(mib.size()), nullptr, &len, nullptr, 0) != 0)
			return std::nullopt;
		buf.resize(len + len / 4 + 8 * record);
		len = buf.size();
		if (sysctl(mib.data(), static_cast<u_int>(mib.size()), buf.data(), &len, nullptr, 0) != 0) {
			if (errno == ENOMEM)
				continue;
			return std::nullopt;
		}
		if (len + record > buf.size())
			continue;
		buf.resize(len);
		return buf;
	}
	return std::nullopt;
}

/* `pid`'s sockets; none if they can't be read. */
std::optional<std::vector<SocketEnd>> sockets_of(pid_t pid) {
	const std::array<int, 4> mib{CTL_KERN, KERN_PROC, KERN_PROC_FILEDESC, static_cast<int>(pid)};
	auto buf = sysctl_list(mib, sizeof(struct kinfo_file));
	if (!buf)
		return std::nullopt;
	std::vector<SocketEnd> out;
	/* (records of varying length: each says its own, its path cut short) */
	constexpr size_t least = offsetof(struct kinfo_file, kf_path);
	for (size_t off = 0; off + least <= buf->size();) {
		struct kinfo_file kf {};
		std::memcpy(&kf, buf->data() + off, least);
		if (kf.kf_structsize <= 0)
			break;
		off += static_cast<size_t>(kf.kf_structsize);
		if (kf.kf_type != KF_TYPE_SOCKET || kf.kf_fd < 0)
			continue;
		const auto &so = kf.kf_un.kf_sock;
		out.push_back({.pid = pid, .fd = kf.kf_fd, .self = so.kf_sock_pcb,
				.peer = so.kf_sock_domain0 == AF_UNIX ? so.kf_sock_unpconn : 0,
				.refs = kf.kf_ref_count});
	}
	return out;
}

double start_of(const struct kinfo_proc &kp) {
	return static_cast<double>(kp.ki_start.tv_sec) + static_cast<double>(kp.ki_start.tv_usec) / 1e6;
}

}  // namespace

std::optional<ServerConnections> server_connections(int fd) {
	const std::array<int, 4> mib{CTL_KERN, KERN_PROC, KERN_PROC_UID, static_cast<int>(getuid())};
	/* (again if a process came or went meanwhile: what's seen then doesn't
	 * add up) */
	for (int attempt = 0; attempt < 5; ++attempt) {
		auto own = sockets_of(getpid());
		if (!own)
			return std::nullopt;
		auto mine = std::ranges::find(*own, fd, &SocketEnd::fd);
		if (mine == own->end() || mine->peer == 0)
			return std::nullopt;
		auto procs = sysctl_list(mib, sizeof(struct kinfo_proc));
		if (!procs)
			return std::nullopt;
		ServerConnections out;
		for (size_t off = 0; off + sizeof(struct kinfo_proc) <= procs->size(); off += sizeof(struct kinfo_proc)) {
			struct kinfo_proc kp;
			std::memcpy(&kp, procs->data() + off, sizeof(kp));
			/* (one that can't be read is passed over: a socket of its own
			 * then has references that aren't accounted for) */
			auto socks = sockets_of(kp.ki_pid);
			if (!socks)
				continue;
			out.processes.push_back({.pid = kp.ki_pid, .parent = kp.ki_ppid, .started = start_of(kp)});
			out.ends.insert(out.ends.end(), socks->begin(), socks->end());
		}
		auto server = server_holder(out.ends, out.processes, *mine);
		if (!server)
			continue;
		if (*server == getpid())
			return std::nullopt;
		out.server = *server;
		std::ranges::copy_if(out.ends, std::back_inserter(out.conns),
				[&out](const SocketEnd &e) { return e.pid == out.server; });
		return out;
	}
	return std::nullopt;
}

CutClient cut_client(const ServerConnections &before) {
	auto now = sockets_of(before.server);
	if (!now)
		return {.why = "the X server's connections can't be read"};
	auto cut = cut_connection(before.conns, *now);
	if (!cut)
		return {.why = "not one connection went"};
	auto pid = sole_holder(before.ends, *cut);
	if (!pid)
		return {.why = "no one process had its connection"};
	auto p = std::ranges::find(before.processes, *pid, &SocketProcess::pid);
	if (p == before.processes.end())
		return {.why = "no one process had its connection"};
	return {.holder = SocketHolder{.pid = *pid, .started = p->started, .conn = *cut}};
}

bool cut_client_paused(const SocketHolder &client, double when) {
	if (client.pid <= 1 || client.pid == getpid())
		return false;
	auto socks = sockets_of(client.pid);
	if (!socks || !holds_cut_end(*socks, client.conn))
		return false;
	/* (last, so the least time passes between it and the signal) */
	std::array<int, 4> mib{CTL_KERN, KERN_PROC, KERN_PROC_PID, static_cast<int>(client.pid)};
	struct kinfo_proc kp {};
	size_t len = sizeof(kp);
	return sysctl(mib.data(), static_cast<u_int>(mib.size()), &kp, &len, nullptr, 0) == 0 &&
			len == sizeof(kp) && kp.ki_pid == client.pid && kp.ki_stat == SSTOP &&
			start_of(kp) == client.started && client.started <= when;
}

#endif

#if !defined(__FreeBSD__)
std::optional<ServerConnections> server_connections(int) { return std::nullopt; }
CutClient cut_client(const ServerConnections &) { return {.why = "not known on this system"}; }
bool cut_client_paused(const SocketHolder &, double) { return false; }

#endif

}  // namespace wb
