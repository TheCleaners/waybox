#include "wb_test.hpp"

#include "waybox/socket_peer.hpp"

#include <array>
#include <utility>
#include <vector>

#if defined(__FreeBSD__)
#include <sys/ptrace.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <unistd.h>

#include "waybox/proc_info.hpp"
#endif

using wb::SocketEnd;

namespace {
/* The server's (pid 10) sockets: one listening, three programs'. */
const std::vector<SocketEnd> kServer{
	{.pid = 10, .fd = 3, .self = 0x100, .peer = 0, .refs = 1},
	{.pid = 10, .fd = 4, .self = 0x101, .peer = 0x201, .refs = 1},
	{.pid = 10, .fd = 5, .self = 0x102, .peer = 0x202, .refs = 1},
	{.pid = 10, .fd = 6, .self = 0x103, .peer = 0x203, .refs = 1},
};
std::vector<SocketEnd> server_without(std::initializer_list<int> fds) {
	std::vector<SocketEnd> out = kServer;
	for (int fd : fds)
		std::erase_if(out, [fd](const SocketEnd &e) { return e.fd == fd; });
	return out;
}
}  // namespace

WB_TEST(one_connection_cut) {
	WB_CHECK(wb::cut_connection(kServer, server_without({5})) == kServer[2]);
	/* None, or two at once (another program left too): not known. */
	WB_CHECK(!wb::cut_connection(kServer, kServer));
	WB_CHECK(!wb::cut_connection(kServer, server_without({4, 6})));
	WB_CHECK(!wb::cut_connection(kServer, {}));
	/* One whose program had left already counts: it can be the one cut. */
	WB_CHECK(!wb::cut_connection(kServer, server_without({3, 6})));
	/* A new connection meanwhile: no matter. */
	std::vector<SocketEnd> more = server_without({5});
	more.push_back({.pid = 10, .fd = 9, .self = 0x109, .peer = 0x209, .refs = 1});
	WB_CHECK(wb::cut_connection(kServer, more) == kServer[2]);
	/* Nor one with the cut one's descriptor and address, or either. */
	more.back() = {.pid = 10, .fd = 5, .self = 0x102, .peer = 0x209, .refs = 1};
	WB_CHECK(wb::cut_connection(kServer, more) == kServer[2]);
	more.back() = {.pid = 10, .fd = 5, .self = 0x109, .peer = 0x202, .refs = 1};
	WB_CHECK(wb::cut_connection(kServer, more) == kServer[2]);
	more.back() = {.pid = 10, .fd = 9, .self = 0x102, .peer = 0x202, .refs = 1};
	WB_CHECK(wb::cut_connection(kServer, more) == kServer[2]);
}

WB_TEST(one_holder) {
	const SocketEnd conn = kServer[2];  /* 0x102, its other end 0x202 */
	std::vector<SocketEnd> ends = kServer;
	ends.push_back({.pid = 21, .fd = 3, .self = 0x201, .peer = 0x101, .refs = 1});
	WB_CHECK(!wb::sole_holder(ends, conn));  /* (nobody seen with it) */
	ends.push_back({.pid = 22, .fd = 3, .self = 0x202, .peer = 0x102, .refs = 1});
	WB_CHECK(wb::sole_holder(ends, conn) == 22);
	/* Twice in the one process: still it. */
	ends.back().refs = 2;
	WB_CHECK(!wb::sole_holder(ends, conn));  /* (a reference not seen) */
	ends.push_back({.pid = 22, .fd = 8, .self = 0x202, .peer = 0x102, .refs = 2});
	WB_CHECK(wb::sole_holder(ends, conn) == 22);
	/* In another process too, whatever the count says. */
	ends.back().pid = 23;
	WB_CHECK(!wb::sole_holder(ends, conn));
	/* The address another socket's by now: not this connection's. */
	ends.pop_back();
	ends.back() = {.pid = 22, .fd = 3, .self = 0x202, .peer = 0x150, .refs = 1};
	WB_CHECK(!wb::sole_holder(ends, conn));
	/* Not connected: 0 is no socket. */
	ends.push_back({.pid = 24, .fd = 3, .self = 0, .peer = 0x100, .refs = 1});
	WB_CHECK(!wb::sole_holder(ends, kServer[0]));
}

WB_TEST(the_server_and_its_children) {
	/* Another process's (30) connection to it: its fd 4, 0x101. */
	const SocketEnd conn{.pid = 30, .fd = 7, .self = 0x201, .peer = 0x101, .refs = 1};
	std::vector<wb::SocketProcess> procs{{.pid = 10, .parent = 1}, {.pid = 11, .parent = 10},
		{.pid = 12, .parent = 11}, {.pid = 13, .parent = 1}};
	std::vector<SocketEnd> ends = kServer;
	WB_CHECK(wb::server_holder(ends, procs, conn) == 10);
	/* Its child has it too, and that one's. */
	ends[1].refs = 3;
	ends.push_back({.pid = 11, .fd = 4, .self = 0x101, .peer = 0x201, .refs = 3});
	WB_CHECK(!wb::server_holder(ends, procs, conn));  /* (one not seen) */
	ends.push_back({.pid = 12, .fd = 4, .self = 0x101, .peer = 0x201, .refs = 3});
	WB_CHECK(wb::server_holder(ends, procs, conn) == 10);
	/* One that doesn't come from it: which is the server isn't known. */
	ends.back().pid = 13;
	WB_CHECK(!wb::server_holder(ends, procs, conn));
	ends.back().pid = 14;  /* (nothing known of it) */
	WB_CHECK(!wb::server_holder(ends, procs, conn));
	/* The address another's by now; nobody's; not connected. */
	WB_CHECK(!wb::server_holder(kServer, procs, {.pid = 30, .fd = 7, .self = 0x209, .peer = 0x101, .refs = 1}));
	WB_CHECK(!wb::server_holder({}, procs, conn));
	ends = {{.pid = 10, .fd = 4, .self = 0, .peer = 0x201, .refs = 1}};  /* (0 is no socket) */
	WB_CHECK(!wb::server_holder(ends, procs, {.pid = 30, .fd = 7, .self = 0x201, .peer = 0, .refs = 1}));
}

WB_TEST(still_the_cut_end) {
	const SocketEnd conn = kServer[2];  /* 0x102, its other end 0x202 */
	std::vector<SocketEnd> ends{{.pid = 22, .fd = 3, .self = 0x202, .peer = 0, .refs = 1}};
	WB_CHECK(wb::holds_cut_end(ends, conn));
	WB_CHECK(!wb::holds_cut_end(ends, kServer[3]));
	WB_CHECK(!wb::holds_cut_end({}, conn));
	ends[0].refs = 2;  /* (shared since) */
	WB_CHECK(!wb::holds_cut_end(ends, conn));
	ends[0].refs = 1;
	ends[0].peer = 0x102;  /* (a child of the server's still has that end) */
	WB_CHECK(wb::holds_cut_end(ends, conn));
	ends[0].peer = 0x109;  /* (connected to another: not that socket) */
	WB_CHECK(!wb::holds_cut_end(ends, conn));
	ends[0] = {.pid = 22, .fd = 3, .self = 0, .peer = 0, .refs = 1};
	WB_CHECK(!wb::holds_cut_end(ends, kServer[0]));
}

#if defined(__FreeBSD__)

namespace {

/* This process connected to a "server" (its child), which has two
 * "programs" (children too), as Waybox, Xwayland and X11 programs are. */
struct Rig {
	enum class Hold { Once, Twice, WithChild, InFlight };
	int fd = -1;       /* this process's connection to the server */
	int orders = -1;   /* to the server: close a program's (0 or 1) */
	int done = -1;     /* from it: it did */
	pid_t server = -1;
	std::array<pid_t, 2> programs{-1, -1};
	pid_t grandchild = -1;

	explicit Rig(Hold hold, bool server_child = false) {
		int up[2], conn[2][2], order[2], ack[2], ready[2];
		bool ok = socketpair(AF_UNIX, SOCK_STREAM, 0, up) == 0 && pipe(order) == 0 &&
				pipe(ack) == 0 && pipe(ready) == 0;
		for (auto &c : conn)
			ok = ok && socketpair(AF_UNIX, SOCK_STREAM, 0, c) == 0;
		WB_CHECK(ok);
		if (!ok)
			return;
		server = fork();
		if (server == 0) {
			for (int f : {up[0], conn[0][1], conn[1][1], order[1], ack[0], ready[0]})
				close(f);
			/* (ready once the programs' ends it was forked with are closed) */
			pid_t child = 0;
			if (server_child) {
				child = fork();  /* (as Xwayland's xkbcomp: it has them all) */
				if (child == 0)
					for (;;)
						pause();
			}
			if (write(ready[1], &child, sizeof(child)) != sizeof(child))
				_exit(1);
			close(ready[1]);
			for (char which; read(order[0], &which, 1) == 1;) {
				close(conn[static_cast<int>(which)][0]);
				if (write(ack[1], "", 1) != 1)
					break;
			}
			_exit(0);
		}
		for (int i = 0; i < 2; ++i) {
			programs[i] = fork();
			if (programs[i] == 0) {
				for (int f : {up[0], up[1], conn[0][0], conn[1][0], conn[1 - i][1],
						order[0], order[1], ack[0], ack[1], ready[0]})
					close(f);
				program(conn[i][1], i == 0 ? hold : Hold::Once, ready[1]);
			}
		}
		for (int f : {up[1], conn[0][0], conn[0][1], conn[1][0], conn[1][1], order[0], ack[1], ready[1]})
			close(f);
		fd = up[0];
		orders = order[1];
		done = ack[0];
		for (int i = 0; i < 3; ++i) {
			pid_t child = 0;
			WB_CHECK(read(ready[0], &child, sizeof(child)) == sizeof(child));
			if (child > 0)
				grandchild = child;
		}
		close(ready[0]);
	}
	~Rig() {
		for (pid_t p : {grandchild, programs[0], programs[1], server})
			if (p > 1)
				kill(p, SIGKILL);
		for (pid_t p : {programs[0], programs[1], server})
			if (p > 1)
				waitpid(p, nullptr, 0);
		for (int f : {fd, orders, done})
			if (f >= 0)
				close(f);
	}
	Rig(const Rig &) = delete;
	Rig &operator=(const Rig &) = delete;

	void cut(char which) const {
		char c;
		WB_CHECK(write(orders, &which, 1) == 1 && read(done, &c, 1) == 1);
	}
	void stop(int i) const {
		int status = 0;
		WB_CHECK(programs[i] > 1 && kill(programs[i], SIGSTOP) == 0);
		WB_CHECK(waitpid(programs[i], &status, WUNTRACED) == programs[i] && WIFSTOPPED(status));
	}

private:
	[[noreturn]] static void program(int conn, Hold hold, int ready) {
		pid_t child = 0;
		int pair[2];
		if (hold == Hold::Twice && dup(conn) < 0)
			_exit(1);
		if (hold == Hold::WithChild) {
			child = fork();
			if (child == 0)
				for (;;)
					pause();
		}
		if (hold == Hold::InFlight) {
			/* (sent to itself, not received) */
			if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0)
				_exit(1);
			char byte = 0;
			struct iovec iov {.iov_base = &byte, .iov_len = 1};
			alignas(struct cmsghdr) char ctl[CMSG_SPACE(sizeof(int))] = {};
			struct msghdr msg {};
			msg.msg_iov = &iov;
			msg.msg_iovlen = 1;
			msg.msg_control = ctl;
			msg.msg_controllen = sizeof(ctl);
			struct cmsghdr *h = CMSG_FIRSTHDR(&msg);
			h->cmsg_level = SOL_SOCKET;
			h->cmsg_type = SCM_RIGHTS;
			h->cmsg_len = CMSG_LEN(sizeof(int));
			std::memcpy(CMSG_DATA(h), &conn, sizeof(int));
			if (sendmsg(pair[0], &msg, 0) != 1)
				_exit(1);
		}
		if (write(ready, &child, sizeof(child)) != sizeof(child))
			_exit(1);
		for (;;)
			pause();
	}
};

}  // namespace

WB_TEST(a_paused_program_is_found) {
	/* As it is; with its connection twice; with a child of the server's
	 * having every connection too. */
	for (auto [hold, server_child] : {std::pair{Rig::Hold::Once, false},
			std::pair{Rig::Hold::Twice, false}, std::pair{Rig::Hold::Once, true}}) {
		Rig rig(hold, server_child);
		rig.stop(0);
		rig.stop(1);
		auto before = wb::server_connections(rig.fd);
		WB_CHECK(before && before->server == rig.server);
		if (!before)
			return;
		WB_CHECK(!wb::cut_client(*before).holder);  /* (nothing cut yet) */
		rig.cut(0);
		wb::CutClient cut = wb::cut_client(*before);
		WB_CHECK(cut.holder && cut.holder->pid == rig.programs[0]);
		if (!cut.holder)
			return;
		double now = wb::proc_clock();
		WB_CHECK(wb::cut_client_paused(*cut.holder, now));
		/* Started after the window, or another process with its pid by now
		 * (another start, or without its socket): not it. */
		WB_CHECK(!wb::cut_client_paused(*cut.holder, cut.holder->started - 1));
		wb::SocketHolder other = *cut.holder;
		other.started -= 1;
		WB_CHECK(!wb::cut_client_paused(other, now));
		other = *cut.holder;
		other.pid = rig.programs[1];
		WB_CHECK(!wb::cut_client_paused(other, now));
		other = *cut.holder;
		other.conn.peer += 1;
		WB_CHECK(!wb::cut_client_paused(other, now));
		/* Running again: it ends on its own. */
		int status = 0;
		kill(rig.programs[0], SIGCONT);
		WB_CHECK(waitpid(rig.programs[0], &status, WCONTINUED) == rig.programs[0]);
		WB_CHECK(!wb::cut_client_paused(*cut.holder, now));
		/* Held by a tracer. */
		WB_CHECK(ptrace(PT_ATTACH, rig.programs[0], nullptr, 0) == 0);
		WB_CHECK(waitpid(rig.programs[0], &status, 0) == rig.programs[0] && WIFSTOPPED(status));
		WB_CHECK(wb::cut_client_paused(*cut.holder, now));
		/* (let go before it's ended: a SIGKILL waits while it's held) */
		WB_CHECK(ptrace(PT_DETACH, rig.programs[0], reinterpret_cast<caddr_t>(1), 0) == 0);
	}
}

WB_TEST(both_cut_is_neither) {
	Rig rig(Rig::Hold::Once);
	rig.stop(0);
	auto before = wb::server_connections(rig.fd);
	WB_CHECK(before.has_value());
	rig.cut(0);
	rig.cut(1);
	WB_CHECK(before && !wb::cut_client(*before).holder);
}

WB_TEST(a_shared_connection_is_nobodys) {
	/* With its child, or on its way to another process. */
	for (Rig::Hold hold : {Rig::Hold::WithChild, Rig::Hold::InFlight}) {
		Rig rig(hold);
		rig.stop(0);
		auto before = wb::server_connections(rig.fd);
		WB_CHECK(before.has_value());
		rig.cut(0);
		WB_CHECK(before && !wb::cut_client(*before).holder);
	}
}

WB_TEST(no_server_without_a_connection) {
	WB_CHECK(!wb::server_connections(-1));
	int pair[2];
	WB_CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
	WB_CHECK(!wb::server_connections(pair[0]));  /* (its other end is here) */
	close(pair[0]);
	close(pair[1]);
}

#else

/* Elsewhere it's never known (on Linux the X server tells). */
WB_TEST(not_known_here) {
	WB_CHECK(!wb::server_connections(0));
	WB_CHECK(!wb::cut_client({}).holder);
	WB_CHECK(!wb::cut_client_paused({}, 0));
}

#endif
