/*
 * What a process is doing (proc_info.hpp).
 */
#include "waybox/proc_info.hpp"

#include "waybox/platform.hpp"

#include <cstdlib>
#include <cstring>
#include <ctime>

#if defined(__linux__)
#include <sys/syscall.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <fstream>
#include <sstream>
#elif defined(__FreeBSD__) || defined(__DragonFly__)
#include <sys/param.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <cerrno>
#endif

namespace wb {

namespace {

#if defined(__linux__)

std::string read_file(const std::string &path) {
	std::ifstream f(path);
	std::stringstream ss;
	ss << f.rdbuf();
	return ss.str();
}

std::string state_of(char c) {
	switch (c) {
	case 'R': return "running";
	case 'S': return "sleeping";
	case 'D': return "waiting";
	case 'T': case 't': return "stopped";
	case 'Z': return "zombie";
	case 'I': return "idle";
	default: return "unknown";
	}
}

/* /proc/PID/stat: past the name (which may hold spaces and parentheses),
 * the fields from the state on. */
bool stat_fields(pid_t pid, std::string &name, std::vector<std::string> &fields) {
	std::string s = read_file("/proc/" + std::to_string(pid) + "/stat");
	size_t open = s.find('('), close = s.rfind(')');
	if (open == std::string::npos || close == std::string::npos || close < open)
		return false;
	name = s.substr(open + 1, close - open - 1);
	std::istringstream rest(s.substr(close + 1));
	for (std::string f; rest >> f;)
		fields.push_back(f);
	return fields.size() > 19;
}

#elif defined(__FreeBSD__) || defined(__DragonFly__)

std::string state_of(int s) {
	switch (s) {
	case SRUN: return "running";
	case SSLEEP: return "sleeping";
	case SLOCK: return "waiting";
	case SWAIT: return "idle";
	case SSTOP: return "stopped";
	case SZOMB: return "zombie";
	case SIDL: return "idle";
	default: return "unknown";
	}
}

#endif

}  // namespace

double proc_clock() {
	struct timespec ts {};
#if defined(__linux__)
	clock_gettime(CLOCK_BOOTTIME, &ts);  /* (a process's start: since boot) */
#elif defined(__FreeBSD__) || defined(__DragonFly__)
	clock_gettime(CLOCK_REALTIME, &ts);  /* (ki_start: the wall clock) */
#else
	WB_PLATFORM_FALLBACK("a process's start time (End Program's paused kill: none)");
	clock_gettime(CLOCK_REALTIME, &ts);
#endif
	return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) / 1e9;
}

bool proc_started_by(const ProcInfo &p, double when) {
	return p.found && p.started > 0 && p.started <= when;
}

UniqueFd proc_handle(pid_t pid) {
#if defined(__linux__) && defined(SYS_pidfd_open)
	if (pid > 0)
		return UniqueFd{static_cast<int>(syscall(SYS_pidfd_open, pid, 0))};
#else
	WB_PLATFORM_FALLBACK("a handle on a process (signals by its pid, checked by its start)");
	(void) pid;
#endif
	return UniqueFd{};
}

bool proc_handle_kill(int handle, int sig) {
#if defined(__linux__) && defined(SYS_pidfd_send_signal)
	return handle >= 0 && syscall(SYS_pidfd_send_signal, handle, sig, nullptr, 0) == 0;
#else
	WB_PLATFORM_FALLBACK("a signal through a process's handle");
	(void) handle;
	(void) sig;
	return false;
#endif
}

ProcInfo proc_info(pid_t pid) {
	ProcInfo info;
	info.pid = pid;
	if (pid <= 0)
		return info;
#if defined(__linux__)
	std::vector<std::string> f;
	if (!stat_fields(pid, info.name, f))
		return info;
	info.found = true;
	if (struct stat st {}; stat(("/proc/" + std::to_string(pid)).c_str(), &st) == 0)
		info.uid = st.st_uid;
	/* (fields from the state: [0] state, [1] ppid, … [11] utime, [12] stime,
	 * [17] threads) */
	info.state = state_of(f[0].empty() ? '?' : f[0][0]);
	long ticks = sysconf(_SC_CLK_TCK);
	if (ticks > 0)
		info.cpu_seconds = (std::strtod(f[11].c_str(), nullptr) + std::strtod(f[12].c_str(), nullptr)) /
				static_cast<double>(ticks);
	info.threads = std::strtol(f[17].c_str(), nullptr, 10);
	/* ([19] its start, in ticks since boot) */
	if (ticks > 0)
		info.started = std::strtod(f[19].c_str(), nullptr) / static_cast<double>(ticks);
	std::string wchan = read_file("/proc/" + std::to_string(pid) + "/wchan");
	if (!wchan.empty() && wchan != "0")
		info.waiting_on = wchan;
	DIR *d = opendir("/proc");
	if (d != nullptr) {
		while (struct dirent *e = readdir(d)) {
			char *end = nullptr;
			long child = std::strtol(e->d_name, &end, 10);
			if (end == e->d_name || *end != '\0' || child <= 0 || child == pid)
				continue;
			std::string name;
			std::vector<std::string> cf;
			if (stat_fields(static_cast<pid_t>(child), name, cf) &&
					std::strtol(cf[1].c_str(), nullptr, 10) == pid)
				info.children.push_back({static_cast<pid_t>(child), name, state_of(cf[0][0])});
		}
		closedir(d);
	}
#elif defined(__FreeBSD__) || defined(__DragonFly__)
	int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, static_cast<int>(pid)};
	struct kinfo_proc kp {};
	size_t len = sizeof(kp);
	if (sysctl(mib, 4, &kp, &len, nullptr, 0) != 0 || len < sizeof(kp))
		return info;
	info.found = true;
	info.uid = kp.ki_uid;
	info.name = kp.ki_comm;
	info.state = state_of(kp.ki_stat);
	if (kp.ki_wmesg[0] != '\0' && kp.ki_stat == SSLEEP)
		info.waiting_on = kp.ki_wmesg;
	info.cpu_seconds = static_cast<double>(kp.ki_runtime) / 1e6;
	info.threads = kp.ki_numthreads;
	info.started = static_cast<double>(kp.ki_start.tv_sec) + static_cast<double>(kp.ki_start.tv_usec) / 1e6;
	/* Its children: every process, by parent. */
	int all[3] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC};
	std::vector<char> buf;
	size_t blen = 0;
	for (int attempt = 0; attempt < 8; ++attempt) {
		if (sysctl(all, 3, nullptr, &blen, nullptr, 0) != 0)
			return info;
		blen += blen / 4 + 4 * sizeof(struct kinfo_proc);
		buf.resize(blen);
		if (sysctl(all, 3, buf.data(), &blen, nullptr, 0) == 0)
			break;
		if (errno != ENOMEM)
			return info;
		blen = 0;
	}
	for (size_t off = 0; off + sizeof(struct kinfo_proc) <= blen; off += sizeof(struct kinfo_proc)) {
		const auto *c = reinterpret_cast<const struct kinfo_proc *>(buf.data() + off);
		if (c->ki_ppid == pid && c->ki_pid != pid)
			info.children.push_back({c->ki_pid, c->ki_comm, state_of(c->ki_stat)});
	}
#else
	WB_PLATFORM_FALLBACK("what a window's process is doing (window_process)");
#endif
	return info;
}

}  // namespace wb
