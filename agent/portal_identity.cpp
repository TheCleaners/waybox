/*
 * Who calls the Agent portal (portal_identity.hpp).
 */
#include "portal_identity.hpp"
#include "waybox/ini_doc.hpp"
#include "waybox/platform.hpp"
#include "waybox/unique_fd.hpp"

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstring>
#include <format>
#include <fstream>
#include <ranges>

namespace wb::agent {

namespace {

constexpr size_t kMaxInfo = 64 * 1024;
constexpr std::string_view kEnforced = " (enforce)";

bool lower_alnum(char c) {
	return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
}

/* A snap's instance name: NAME (lowercase letters, digits and hyphens, a
 * letter among them, no hyphen at either end) and an optional _KEY (1 to
 * 10 lowercase letters and digits). */
bool valid_snap_instance(std::string_view s) {
	size_t us = s.find('_');
	std::string_view name = s.substr(0, us);
	if (name.empty() || name.size() > 40 || name.front() == '-' || name.back() == '-' ||
			!std::ranges::all_of(name, [](char c) { return lower_alnum(c) || c == '-'; }) ||
			!std::ranges::any_of(name, [](char c) { return c >= 'a' && c <= 'z'; }))
		return false;
	if (us == std::string_view::npos)
		return true;
	std::string_view key = s.substr(us + 1);
	return !key.empty() && key.size() <= 10 && std::ranges::all_of(key, lower_alnum);
}

#if defined(__linux__)
/* The /.flatpak-info of process `pid`'s root: its text, or none (`host`
 * set when there's no such file: not a Flatpak). */
std::optional<std::string> read_flatpak_info(pid_t pid, bool *host, std::string *why) {
	*host = false;
	std::string root_path = std::format("/proc/{}/root", pid);
	UniqueFd root{open(root_path.c_str(), O_RDONLY | O_DIRECTORY | O_NONBLOCK | O_CLOEXEC | O_NOCTTY)};
	if (!root) {
		/* (never taken for "not a Flatpak": a process gone, or not this
		 * user's to look into) */
		*why = std::format("its root can't be opened: {}", strerror(errno));
		return std::nullopt;
	}
	UniqueFd info{openat(root.get(), ".flatpak-info", O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC | O_NOCTTY)};
	if (!info) {
		if (errno == ENOENT) {
			*host = true;
			return std::nullopt;
		}
		*why = std::format("its /.flatpak-info can't be opened: {}", strerror(errno));
		return std::nullopt;
	}
	struct stat st {};
	if (fstat(info.get(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size > static_cast<off_t>(kMaxInfo)) {
		*why = "its /.flatpak-info isn't a file of the expected size";
		return std::nullopt;
	}
	std::string text;
	std::array<char, 4096> buf{};
	for (;;) {
		ssize_t n = read(info.get(), buf.data(), buf.size());
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0) {
			*why = std::format("its /.flatpak-info can't be read: {}", strerror(errno));
			return std::nullopt;
		}
		if (n == 0)
			break;
		text.append(buf.data(), static_cast<size_t>(n));
		if (text.size() > kMaxInfo) {
			*why = "its /.flatpak-info is too long";
			return std::nullopt;
		}
	}
	return text;
}
#endif

}  // namespace

bool portal_valid_app_id(std::string_view id) {
	if (id.empty() || id.size() > 255 || id.front() == '.' || id.back() == '.' ||
			id.find('.') == std::string_view::npos || id.find("..") != std::string_view::npos)
		return false;
	bool part_start = true;
	for (char c : id) {
		if (c == '.') {
			part_start = true;
			continue;
		}
		bool digit = c >= '0' && c <= '9';
		bool ok = digit || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '-';
		if (!ok || (part_start && digit))
			return false;
		part_start = false;
	}
	return true;
}

std::optional<std::string> flatpak_app_id(std::string_view info) {
	ini::Document doc = ini::Document::parse(info);
	auto sections = doc.sections();
	/* (a runtime run by itself names no app: refused) */
	if (std::ranges::find(sections, "Runtime") != sections.end())
		return std::nullopt;
	auto name = doc.get("Application", "name");
	if (!name || !portal_valid_app_id(*name))
		return std::nullopt;
	return *name;
}

std::optional<std::string> snap_app_id(std::string_view label) {
	if (!label.empty() && label.back() == '\0')
		label.remove_suffix(1);
	if (!label.ends_with(kEnforced))
		return std::nullopt;
	std::string_view profile = label.substr(0, label.size() - kEnforced.size());
	/* (one profile: no stacking, no spaces, nothing but snap.INSTANCE.REST) */
	if (!profile.starts_with("snap.") || profile.find_first_of(std::string_view(" /\t\n\0", 5)) != std::string_view::npos)
		return std::nullopt;
	std::string_view rest = profile.substr(5);
	size_t dot = rest.find('.');
	if (dot == std::string_view::npos || dot + 1 >= rest.size())
		return std::nullopt;
	std::string_view instance = rest.substr(0, dot);
	if (!valid_snap_instance(instance))
		return std::nullopt;
	return "snap." + std::string(instance);
}

pid_t pid_of_pidfd(int pidfd) {
#if defined(__linux__)
	if (pidfd < 0)
		return 0;
	std::ifstream in(std::format("/proc/self/fdinfo/{}", pidfd));
	for (std::string line; std::getline(in, line);) {
		if (!line.starts_with("Pid:"))
			continue;
		std::string_view v(line);
		v.remove_prefix(4);
		while (!v.empty() && (v.front() == ' ' || v.front() == '\t'))
			v.remove_prefix(1);
		int pid = 0;
		auto [end, ec] = std::from_chars(v.data(), v.data() + v.size(), pid);
		if (ec != std::errc() || end != v.data() + v.size())
			return 0;
		return pid > 0 ? static_cast<pid_t>(pid) : -1;
	}
	return 0;  /* (no Pid: line: not a pidfd) */
#elif defined(__FreeBSD__) || defined(__DragonFly__) || defined(__NetBSD__)
	(void)pidfd;
	return 0;  /* (no pidfds here: no sandboxed apps are known) */
#else
	WB_PLATFORM_FALLBACK("a pidfd's process (no sandboxed apps are known)");
	(void)pidfd;
	return 0;
#endif
}

std::optional<AppIdentity> app_of(const BusCreds &creds, uid_t me, std::string *why) {
#if defined(__linux__)
	return app_of(creds, me, why, read_flatpak_info);
#elif defined(__FreeBSD__) || defined(__DragonFly__) || defined(__NetBSD__)
	return app_of(creds, me, why, [](pid_t, bool *host, std::string *) {
		*host = true;
		return std::optional<std::string>();
	});
#else
	WB_PLATFORM_FALLBACK("a Flatpak's /.flatpak-info (none is read)");
	return app_of(creds, me, why, [](pid_t, bool *host, std::string *) {
		*host = true;
		return std::optional<std::string>();
	});
#endif
}

std::optional<AppIdentity> app_of(const BusCreds &creds, uid_t me, std::string *why,
		const FlatpakInfoReader &read_info) {
	if (!creds.uid || *creds.uid != me) {
		*why = creds.uid ? "another user's" : "the bus doesn't say whose";
		return std::nullopt;
	}
	if (creds.pidfd < 0) {
		*why = "the bus gives no process handle (ProcessFD): no app is known for certain here";
		return std::nullopt;
	}
	pid_t pid = pid_of_pidfd(creds.pidfd);
	if (pid <= 0) {
		*why = pid < 0 ? "its process has ended" : "the bus's ProcessFD isn't a process handle";
		return std::nullopt;
	}
#if defined(__linux__)
	bool host = false;
	auto info = read_info(pid, &host, why);
	/* (the same process still: it ran all along, so its pid named it) */
	if (pid_of_pidfd(creds.pidfd) != pid) {
		*why = "its process ended while it was looked at";
		return std::nullopt;
	}
	if (info) {
		auto id = flatpak_app_id(*info);
		if (!id) {
			*why = "its /.flatpak-info names no app";
			return std::nullopt;
		}
		return AppIdentity{*id, AppIdentity::Kind::Flatpak};
	}
	if (!host)
		return std::nullopt;  /* (why: set) */
	if (creds.label) {
		if (auto id = snap_app_id(*creds.label))
			return AppIdentity{*id, AppIdentity::Kind::Snap};
	}
	*why = "not sandboxed (neither a Flatpak nor a Snap): a host agent uses waybox-mcp";
	return std::nullopt;
#elif defined(__FreeBSD__) || defined(__DragonFly__) || defined(__NetBSD__)
	(void)read_info;
	*why = "no sandboxed apps are known on this system";
	return std::nullopt;
#else
	WB_PLATFORM_FALLBACK("a sandboxed app's id (the Agent portal refuses every caller)");
	(void)read_info;
	*why = "no sandboxed apps are known on this system";
	return std::nullopt;
#endif
}

}  // namespace wb::agent
