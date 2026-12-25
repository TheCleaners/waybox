/*
 * waybox-mcp: the shim an agent starts as its MCP server (stdio), which
 * connects to the desktop's agent hub and passes MCP both ways
 * (doc/agent-tools.md, "Transport").
 *
 *   waybox-mcp [--token-file PATH] [--label NAME] [--lower KEY=LEVEL]...
 *
 * - The hub: $AGENT_TOOLS_SOCKET, else $XDG_RUNTIME_DIR/agents/tools/agent.
 * - The handshake first: one line each way. The token (read from its file,
 *   which must be only the user's) is sent only over this socket, never on
 *   a command line; --lower narrows levels for this connection;
 *   $AGENT_TOOLS_ASK is an ask ticket, if the hub started this agent to
 *   ask about a window.
 * - Then MCP, line by line, untouched. The agent done sending (stdin
 *   ends): the shim half-closes the socket and passes on what's still to
 *   come, until the hub closes.
 * - The hub restarting (its socket closes while the agent's still there):
 *   the shim reconnects, a growing delay apart, and picks up the session
 *   (shim_session.hpp): calls that were running end as outcome unknown,
 *   the agent's initialize or listen streams are replayed, and the agent
 *   is told its tools may have changed.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <time.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "waybox/unique_fd.hpp"
#include "peer.hpp"
#include "shim_session.hpp"
#include "waybox/json.hpp"

namespace {

constexpr int kAnswerWaitMs = 10000;
/* Reconnecting: from 100 ms, doubling to 2 s, for at most a minute. */
constexpr int kRetryFirstMs = 100, kRetryMaxMs = 2000, kRetryForMs = 60000;
/* A line longer than this from either side: not MCP. */
constexpr size_t kMaxLine = 64 * 1024 * 1024;

[[noreturn]] void fail(const std::string &why) {
	fprintf(stderr, "waybox-mcp: %s\n", why.c_str());
	exit(1);
}

void usage(FILE *to) {
	fprintf(to, "usage: waybox-mcp [--token-file PATH] [--label NAME] [--lower KEY=LEVEL]...\n"
			"The desktop's tools for an assistant, as an MCP server on stdio.\n");
}

std::string socket_path() {
	if (const char *p = getenv("AGENT_TOOLS_SOCKET"); p != nullptr && *p != '\0')
		return p;
	const char *run = getenv("XDG_RUNTIME_DIR");
	if (run == nullptr || *run != '/')
		fail("XDG_RUNTIME_DIR isn't set: no session to reach");
	return std::string(run) + "/agents/tools/agent";
}

/* The token, from a file only the user can read. */
std::string read_token(const char *path) {
	wb::UniqueFd fd(open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
	if (!fd)
		fail(std::string(path) + ": " + strerror(errno));
	struct stat st;
	if (fstat(fd.get(), &st) != 0 || !S_ISREG(st.st_mode))
		fail(std::string(path) + ": not a file");
	if (st.st_uid != getuid() || (st.st_mode & 077) != 0)
		fail(std::string(path) + ": others can read it (it should be only yours: chmod 600)");
	std::string token;
	char buf[512];
	for (ssize_t n; (n = read(fd.get(), buf, sizeof(buf))) != 0;) {
		if (n < 0) {
			if (errno == EINTR)
				continue;
			fail(std::string(path) + ": " + strerror(errno));
		}
		token.append(buf, static_cast<size_t>(n));
		if (token.size() > 4096)
			fail(std::string(path) + ": too long for a token");
	}
	fd.reset();
	while (!token.empty() && (token.back() == '\n' || token.back() == '\r' || token.back() == ' '))
		token.pop_back();
	if (token.empty())
		fail(std::string(path) + ": empty");
	return token;
}

bool write_all(int fd, const char *p, size_t n) {
	while (n > 0) {
		ssize_t w = write(fd, p, n);
		if (w < 0) {
			if (errno == EINTR)
				continue;
			return false;
		}
		p += w;
		n -= static_cast<size_t>(w);
	}
	return true;
}

/* The hub's programs this shim accepts: the one its build installs, and
 * the one beside it (a build tree's). */
std::vector<std::filesystem::path> hub_programs() {
	namespace fs = std::filesystem;
	std::vector<fs::path> out = {fs::path(WB_AGENT_HUB)};
	fs::path beside = fs::path(wb::agent::executable_of(getpid())).parent_path() / "waybox-agent-hub";
	if (beside.is_absolute() && beside != out.front())
		out.push_back(std::move(beside));
	return out;
}

/* Whether `program` is one of them, each as the system names it. */
bool is_the_hub(const std::string &program) {
	namespace fs = std::filesystem;
	std::error_code ec;
	for (const fs::path &p : hub_programs()) {
		if (p.is_relative())
			continue;
		if (fs::path real = fs::canonical(p, ec); !ec && real == program)
			return true;
		/* (replaced since it started: by its path as it was) */
		if (p == program)
			return true;
	}
	return false;
}

/* The socket's other end is the desktop's hub: this user's, running the
 * hub's program (doc/agent-tools.md, "No well-known names in the trust
 * path"). Checked before the token goes. "" if so, else why not. */
std::string check_hub(int fd) {
	auto peer = wb::agent::peer_of(fd);
	if (!peer)
		return std::string("no credentials on its socket: ") + strerror(errno);
	if (peer->uid != getuid())
		return "it's another user's";
	if (peer->pid == 0)
		return {};  /* (the system doesn't say: the user, checked, is all) */
	std::string program = wb::agent::executable_of(peer->pid);
	if (program.empty()) {
		/* (FreeBSD can't name a program installed over since it started:
		 * by its name, then, the weaker check) */
		if (wb::agent::replaced_program_name(peer->pid) == "waybox-agent-hub")
			return {};
		return "its program can't be known";
	}
	if (!is_the_hub(program)) {
		/* (most often a shim from another build than the running desktop's:
		 * the assistant's setting names the wrong waybox-mcp) */
		std::string accepted;
		for (const auto &p : hub_programs())
			accepted += (accepted.empty() ? "" : " or ") + p.string();
		return "its program is " + program + "; this waybox-mcp accepts " + accepted +
				": use the waybox-mcp installed with the desktop you run";
	}
	return {};
}

/* Connected and through the handshake: the socket, and what came after
 * the hub's answer (MCP already), or -1 and why not. */
int open_session(const std::string &path, const std::string &handshake, std::string &rest,
		std::string &why, bool quiet) {
	struct sockaddr_un addr {};
	addr.sun_family = AF_UNIX;
	if (path.size() >= sizeof(addr.sun_path))
		fail(path + ": too long a path");
	memcpy(addr.sun_path, path.c_str(), path.size() + 1);
	wb::UniqueFd sock(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));  /* (closed by each failure) */
	if (!sock)
		fail(std::string("socket: ") + strerror(errno));
	if (connect(sock.get(), reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
		why = "the desktop's agent hub isn't running (" + path + ": " + strerror(errno) +
				"): agent tools may be off in the desktop's settings";
		return -1;
	}
	if (std::string not_hub = check_hub(sock.get()); !not_hub.empty())
		fail(path + " isn't the desktop's agent hub (" + not_hub + "): nothing sent to it");
	if (!write_all(sock.get(), handshake.data(), handshake.size())) {
		why = "the hub closed the connection";
		return -1;
	}
	/* Its answer: one line (anything after it is MCP already). */
	std::string got;
	size_t nl;
	while ((nl = got.find('\n')) == std::string::npos) {
		struct pollfd p = {sock.get(), POLLIN, 0};
		int r = poll(&p, 1, kAnswerWaitMs);
		if (r < 0 && errno == EINTR)
			continue;
		char buf[4096];
		ssize_t n = r > 0 ? read(sock.get(), buf, sizeof(buf)) : 0;
		if (n < 0 && errno == EINTR)
			continue;
		if (r <= 0 || n <= 0 || got.size() > 65536) {
			why = r <= 0 ? "the hub didn't answer the handshake"
					: "the hub closed the connection during the handshake";
			return -1;
		}
		got.append(buf, static_cast<size_t>(n));
	}
	auto answer = wb::json::parse(std::string_view(got).substr(0, nl));
	if (!answer || answer->get("ok") == nullptr || answer->get("ok")->boolean() == nullptr)
		fail("the hub's answer isn't one this shim understands");
	if (!*answer->get("ok")->boolean())
		fail("the hub refused: " + answer->str("error", "no reason given"));
	if (!quiet)
		fprintf(stderr, "waybox-mcp: connected to %s, profile %s\n",
				answer->str("hub", "the hub").c_str(), answer->str("profile", "?").c_str());
	rest = got.substr(nl + 1);
	return sock.release();  /* (the caller's now) */
}

/* Whole lines out of `buf`, in turn. */
template <typename F>
void each_line(std::string &buf, F f) {
	size_t start = 0;
	for (size_t nl; (nl = buf.find('\n', start)) != std::string::npos; start = nl + 1)
		f(std::string_view(buf).substr(start, nl - start));
	buf.erase(0, start);
	if (buf.size() > kMaxLine)
		fail("a line too long to be MCP");
}

void sleep_ms(int ms) {
	struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
	while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {}
}

}  // namespace

int main(int argc, char **argv) {
	signal(SIGPIPE, SIG_IGN);
	wb::json::Object hs{{"agent-tools", 1.0}};
	wb::json::Object lower;
	for (int i = 1; i < argc; ++i) {
		std::string a = argv[i];
		auto value = [&]() -> const char * {
			if (i + 1 >= argc) {
				usage(stderr);
				exit(2);
			}
			return argv[++i];
		};
		if (a == "--token-file") {
			hs["token"] = read_token(value());
		} else if (a == "--label") {
			hs["label"] = std::string(value());
		} else if (a == "--lower") {
			std::string kv = value();
			size_t eq = kv.find('=');
			if (eq == std::string::npos || eq == 0 || eq + 1 == kv.size())
				fail("--lower " + kv + ": expected KEY=LEVEL");
			lower[kv.substr(0, eq)] = kv.substr(eq + 1);
		} else if (a == "--version") {
			printf("waybox-mcp %s\n", WB_SHIM_VERSION);
			return 0;
		} else if (a == "--help" || a == "-h") {
			usage(stdout);
			return 0;
		} else {
			usage(stderr);
			return 2;
		}
	}
	if (!lower.empty())
		hs["lower"] = lower;
	if (const char *ask = getenv("AGENT_TOOLS_ASK"); ask != nullptr && *ask != '\0')
		hs["ask"] = std::string(ask);
	unsetenv("AGENT_TOOLS_ASK");  /* (one use) */

	const std::string path = socket_path();
	const std::string handshake = wb::json::dump(hs) + "\n";
	std::string why, from_hub;
	int sock = open_session(path, handshake, from_hub, why, false);
	if (sock < 0)
		fail(why);

	wb::agent::ShimSession session;
	/* What's for the hub, sent as it takes it and never waited on: it
	 * stops reading an agent whose answers queue up (MaxQueued), and those
	 * answers come through here. The agent isn't read meanwhile. */
	std::string from_agent, to_hub;
	bool stdin_open = true;
	/* False: the hub is gone. */
	auto send_to_hub = [&] {
		size_t sent = 0;
		while (sent < to_hub.size()) {
			ssize_t n = send(sock, to_hub.data() + sent, to_hub.size() - sent, MSG_DONTWAIT);
			if (n < 0 && errno == EINTR)
				continue;
			if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
				break;
			if (n <= 0)
				return false;
			sent += static_cast<size_t>(n);
		}
		to_hub.erase(0, sent);
		return true;
	};
	auto to_agent = [](std::string_view line) {
		std::string l(line);
		l += '\n';
		if (!write_all(STDOUT_FILENO, l.data(), l.size()))
			exit(0);  /* the agent stopped reading: it's gone */
	};
	auto hub_lines = [&] {
		each_line(from_hub, [&](std::string_view line) {
			if (!line.empty() && session.from_hub(line))
				to_agent(line);
		});
	};
	hub_lines();
	char buf[65536];
	for (;;) {
		struct pollfd p[2] = {
			{sock, static_cast<short>(to_hub.empty() ? POLLIN : POLLIN | POLLOUT), 0},
			{stdin_open && to_hub.empty() ? STDIN_FILENO : -1, POLLIN, 0},
		};
		if (poll(p, 2, -1) < 0) {
			if (errno == EINTR)
				continue;
			fail(std::string("poll: ") + strerror(errno));
		}
		bool hub_gone = false;
		if (p[1].revents != 0) {
			ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
			if (n < 0 && errno == EINTR)
				continue;
			if (n <= 0) {
				/* The agent is done sending: the hub answers what's left. */
				stdin_open = false;
				shutdown(sock, SHUT_WR);
			} else {
				from_agent.append(buf, static_cast<size_t>(n));
				each_line(from_agent, [&](std::string_view line) {
					if (line.empty())
						return;
					session.from_agent(line);
					to_hub += line;
					to_hub += '\n';
				});
			}
		}
		if (!to_hub.empty() && !send_to_hub())
			hub_gone = true;
		if (!hub_gone && (p[0].revents & ~POLLOUT) != 0) {
			ssize_t n = read(sock, buf, sizeof(buf));
			if (n < 0 && errno == EINTR)
				continue;
			if (n > 0) {
				from_hub.append(buf, static_cast<size_t>(n));
				hub_lines();
				continue;
			}
			if (!stdin_open)
				return 0;  /* (done: every answer passed on) */
			hub_gone = true;
		}
		if (!hub_gone)
			continue;
		/* The hub went with the agent still there: what it's owed now,
		 * then the session picked up on the hub that comes back. */
		for (const std::string &line : session.lost())
			to_agent(line);
		close(sock);
		from_hub.clear();
		to_hub.clear();
		fprintf(stderr, "waybox-mcp: the desktop's hub went away; reconnecting\n");
		sock = -1;
		for (int waited = 0, delay = kRetryFirstMs; sock < 0 && waited < kRetryForMs;
				waited += delay, delay = std::min(delay * 2, kRetryMaxMs)) {
			sleep_ms(delay);
			sock = open_session(path, handshake, from_hub, why, true);
		}
		if (sock < 0)
			fail("the desktop's hub didn't come back: " + why);
		fprintf(stderr, "waybox-mcp: reconnected\n");
		for (const std::string &line : session.replay())
			to_hub += line + "\n";
		hub_lines();
		for (const std::string &line : session.after_replay())
			to_agent(line);
	}
}
