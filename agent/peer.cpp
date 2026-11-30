/*
 * Peer credentials and programs (peer.hpp).
 */
#include "peer.hpp"
#include "waybox/platform.hpp"

#include <sys/socket.h>
#include <unistd.h>
#if defined(__FreeBSD__) || defined(__DragonFly__)
#include <sys/param.h>
#include <sys/sysctl.h>
#include <sys/ucred.h>
#include <sys/user.h>
#include <sys/un.h>
#endif

#include <array>
#include <climits>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string_view>
#include <vector>

namespace wb::agent {

std::optional<Peer> peer_of(int fd) {
#if defined(__linux__)
	struct ucred cr {};
	socklen_t len = sizeof(cr);
	if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cr, &len) != 0)
		return std::nullopt;
	return Peer{cr.uid, cr.pid};
#elif defined(__FreeBSD__) || defined(__DragonFly__)
	struct xucred cr {};
	socklen_t len = sizeof(cr);
	if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERCRED, &cr, &len) != 0 || cr.cr_version != XUCRED_VERSION)
		return std::nullopt;
	return Peer{cr.cr_uid, cr.cr_pid};  /* (cr_pid: FreeBSD 13 and later) */
#else
	WB_PLATFORM_FALLBACK("a peer's process (its user is still checked)");
	uid_t uid;
	gid_t gid;
	if (getpeereid(fd, &uid, &gid) != 0)
		return std::nullopt;
	return Peer{uid, 0};
#endif
}

pid_t parent_of(pid_t pid) {
#if defined(__linux__)
	std::ifstream in("/proc/" + std::to_string(pid) + "/stat");
	std::string stat(std::istreambuf_iterator<char>(in), {});
	/* "pid (comm) state ppid …": comm may hold anything, so from its end. */
	size_t close = stat.rfind(')');
	if (close == std::string::npos)
		return 0;
	char state;
	int ppid = 0;
	if (sscanf(stat.c_str() + close + 1, " %c %d", &state, &ppid) != 2 || ppid <= 1)
		return 0;
	return ppid;
#elif defined(__FreeBSD__) || defined(__DragonFly__)
	int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, static_cast<int>(pid)};
	struct kinfo_proc kp {};
	size_t len = sizeof(kp);
	if (sysctl(mib, 4, &kp, &len, nullptr, 0) != 0 || len < sizeof(kp) || kp.ki_ppid <= 1)
		return 0;
	return kp.ki_ppid;
#else
	WB_PLATFORM_FALLBACK("a process's parent");
	(void) pid;
	return 0;
#endif
}

std::string working_dir_of(pid_t pid) {
	if (pid <= 0)
		return {};
#if defined(__linux__)
	std::array<char, PATH_MAX> buf;
	std::string link = "/proc/" + std::to_string(pid) + "/cwd";
	ssize_t n = readlink(link.c_str(), buf.data(), buf.size());
	if (n <= 0 || static_cast<size_t>(n) >= buf.size())
		return {};
	std::string path(buf.data(), static_cast<size_t>(n));
	return path.starts_with('/') ? path : std::string();
#elif defined(__FreeBSD__)
	int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_CWD, static_cast<int>(pid)};
	struct kinfo_file kf {};
	size_t len = sizeof(kf);
	if (sysctl(mib, 4, &kf, &len, nullptr, 0) != 0 || len == 0)
		return {};
	std::string path(kf.kf_path, strnlen(kf.kf_path, sizeof(kf.kf_path)));
	return path.starts_with('/') ? path : std::string();
#else
	WB_PLATFORM_FALLBACK("a process's folder");
	return {};
#endif
}

std::vector<std::string> arguments_of(pid_t pid) {
	std::vector<std::string> args;
	if (pid <= 0)
		return args;
	std::string raw;
#if defined(__linux__)
	std::ifstream in("/proc/" + std::to_string(pid) + "/cmdline", std::ios::binary);
	raw.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
#elif defined(__FreeBSD__) || defined(__DragonFly__)
	int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_ARGS, static_cast<int>(pid)};
	size_t len = 0;
	if (sysctl(mib, 4, nullptr, &len, nullptr, 0) != 0 || len == 0)
		return args;
	raw.resize(len);
	if (sysctl(mib, 4, raw.data(), &len, nullptr, 0) != 0)
		return args;
	raw.resize(len);
#else
	WB_PLATFORM_FALLBACK("a process's arguments");
	return args;
#endif
	/* (each ends with a NUL) */
	for (size_t at = 0; at < raw.size();) {
		size_t end = raw.find('\0', at);
		if (end == std::string::npos)
			end = raw.size();
		args.emplace_back(raw, at, end - at);
		at = end + 1;
	}
	return args;
}

std::string executable_of(pid_t pid) {
	if (pid <= 0)
		return {};
#if defined(__linux__)
	std::array<char, PATH_MAX> buf;
	std::string link = "/proc/" + std::to_string(pid) + "/exe";
	ssize_t n = readlink(link.c_str(), buf.data(), buf.size());
	if (n <= 0 || static_cast<size_t>(n) >= buf.size())
		return {};
	std::string path(buf.data(), static_cast<size_t>(n));
	/* Replaced on disk since it started: Linux marks the old one. */
	constexpr std::string_view kDeleted = " (deleted)";
	if (path.ends_with(kDeleted))
		path.erase(path.size() - kDeleted.size());
	return path.starts_with('/') ? path : std::string();
#elif defined(__FreeBSD__) || defined(__DragonFly__)
	int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PATHNAME, static_cast<int>(pid)};
	std::array<char, PATH_MAX> buf;
	size_t len = buf.size();
	if (sysctl(mib, 4, buf.data(), &len, nullptr, 0) != 0 || len == 0)
		return {};
	std::string path(buf.data(), strnlen(buf.data(), len));
	return path.starts_with('/') ? path : std::string();
#else
	WB_PLATFORM_FALLBACK("a process's program");
	return {};
#endif
}

std::string replaced_program_name(pid_t pid) {
#if defined(__linux__)
	(void) pid;  /* (Linux names a replaced program by its path) */
	return {};
#elif defined(__FreeBSD__) || defined(__DragonFly__)
	int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, static_cast<int>(pid)};
	struct kinfo_proc kp {};
	size_t len = sizeof(kp);
	if (pid <= 0 || sysctl(mib, 4, &kp, &len, nullptr, 0) != 0 || len < sizeof(kp))
		return {};
	return std::string(kp.ki_comm, strnlen(kp.ki_comm, sizeof(kp.ki_comm)));
#else
	WB_PLATFORM_FALLBACK("a replaced program's process name");
	(void) pid;
	return {};
#endif
}

}  // namespace wb::agent
