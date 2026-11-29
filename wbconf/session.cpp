#include "wbconf_ui.hpp"
#include "waybox/contains.hpp"

#if defined(__FreeBSD__) || defined(__DragonFly__)
#include <sys/param.h>
#include <sys/ucred.h>
#endif

namespace wbconf {

/* A blank rc.xml used only when the user has no config and none is installed. */
const char *kSkeletonRc =
		"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
		"<openbox_config xmlns=\"http://openbox.org/3.4/rc\">\n"
		"</openbox_config>\n";

std::string home_dir() {
	if (const char *h = getenv("HOME"); h && h[0])
		return h;
	return {};
}

/* Where wbconf writes: $XDG_CONFIG_HOME/waybox/rc.xml, else ~/.config/...  */
std::string user_rc_path() {
	if (const char *xdg = getenv("XDG_CONFIG_HOME"); xdg && xdg[0])
		return (fs::path(xdg) / "waybox" / "rc.xml").string();
	std::string h = home_dir();
	if (!h.empty())
		return (fs::path(h) / ".config" / "waybox" / "rc.xml").string();
	return {};
}

/* The system default, used to seed a brand-new user config. */
std::string system_rc_path() {
	/* Tests: the defaults from the source tree. */
	if (const char *t = getenv("WBCONF_DEFAULT_RC"); t != nullptr && *t)
		return t;
#ifdef WB_SYSCONFDIR
	return (fs::path(WB_SYSCONFDIR) / "xdg" / "waybox" / "rc.xml").string();
#else
	return {};
#endif
}

/* Load the document to edit: the user's file if present, else the system
 * default (so the user inherits its settings), else a blank skeleton. A user
 * file with an error is NOT replaced by the default: nullopt, with the error,
 * so nothing is saved over it. */
std::optional<wb::RcDocument> load_document(std::string *problem) {
	std::error_code ec;
	std::string up = user_rc_path();
	if (!up.empty() && fs::exists(up, ec)) {
		wb::LoadError err;
		if (auto d = wb::RcDocument::load_file(up, &err))
			return d;
		if (problem != nullptr) {
			char *msg = g_strdup_printf(_("%s, line %d: %s. Fix it (wbconf won't save "
					"over it), then reopen wbconf."), up.c_str(), err.line,
					err.message.c_str());
			*problem = msg;
			g_free(msg);
		}
		return std::nullopt;
	}
	std::string sp = system_rc_path();
	if (!sp.empty() && fs::exists(sp, ec))
		if (auto d = wb::RcDocument::load_file(sp))
			return d;
	return wb::RcDocument::from_string(kSkeletonRc);
}

/* The process at the other end of this session's Wayland socket: the
 * compositor wbconf is running in. 0 if there is none. */
pid_t session_compositor() {
	const char *display = getenv("WAYLAND_DISPLAY");
	const char *runtime = getenv("XDG_RUNTIME_DIR");
	if (display == nullptr || display[0] == '\0')
		return 0;
	std::string path = display[0] == '/' ? display
			: (runtime ? std::string(runtime) + "/" + display : std::string());
	struct sockaddr_un addr = {};
	addr.sun_family = AF_UNIX;
	if (path.empty() || path.size() >= sizeof(addr.sun_path))
		return 0;
	std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return 0;
	pid_t pid = 0;
	if (connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) == 0) {
#ifdef SO_PEERCRED
		struct ucred cred = {};
		socklen_t len = sizeof(cred);
		if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) == 0)
			pid = cred.pid;
#elif defined(LOCAL_PEERCRED)
		struct xucred cred = {};
		socklen_t len = sizeof(cred);
		if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERCRED, &cred, &len) == 0 &&
				cred.cr_version == XUCRED_VERSION)
			pid = cred.cr_pid;
#endif
	}
	close(fd);
	return pid;
}

bool is_waybox(long pid) {
	return process_name(static_cast<pid_t>(pid)) == "waybox";
}

/* Ask Waybox to reconfigure (SIGUSR2, the signal Openbox uses): the one
 * wbconf runs in; outside a Waybox session, every Waybox this user runs.
 * Returns the number signalled. */
int signal_waybox_reload(bool *several) {
	/* The Waybox that started us (it exports its pid), then the one
	 * serving our Wayland display, and only then any of ours. */
	if (const char *env = getenv("WAYBOX_PID")) {
		long pid = strtol(env, nullptr, 10);
		if (pid > 1 && is_waybox(pid))
			if (std::optional<ProcessInfo> p = process_info(static_cast<pid_t>(pid)))
				return signal_process(*p, SIGUSR2) ? 1 : 0;
	}
	if (pid_t pid = session_compositor(); pid > 0 && is_waybox(pid))
		if (std::optional<ProcessInfo> p = process_info(pid))
			return signal_process(*p, SIGUSR2) ? 1 : 0;
	/* Outside a session: the user's Waybox if there's only one (with
	 * several, which is meant can't be told: none rather than all). */
	uid_t me = getuid();
	std::vector<ProcessInfo> ours;
	for (const ProcessInfo &p : list_processes())
		if (p.name == "waybox" && p.uid == me)
			ours.push_back(p);
	if (ours.size() > 1) {
		if (several != nullptr)
			*several = true;
		return 0;
	}
	return !ours.empty() && signal_process(ours[0], SIGUSR2) ? 1 : 0;
}

ReloadResult reload_waybox() {
	ReloadResult r;
	if (JsonObject *o = waybox_request("{\"request\":\"reconfigure\"}", 10)) {
		bool applied = json_object_get_boolean_member_with_default(o, "applied", false);
		bool answered = json_object_has_member(o, "applied");  /* an older one doesn't */
		r.error = json_object_get_string_member_with_default(o, "error", "");
		json_object_unref(o);
		if (answered) {
			r.kind = applied ? ReloadResult::Applied : ReloadResult::Refused;
			return r;
		}
		r.error.clear();
	}
	bool several = false;
	int n = signal_waybox_reload(&several);
	r.kind = n > 0 ? ReloadResult::Signalled
			: several ? ReloadResult::Several : ReloadResult::NoWaybox;
	return r;
}

/* One request to the running Waybox's scripting socket (on unless <ipc
 * enabled="no"/>): its reply's JSON object, or nullptr (no socket, no
 * answer within a second). Free with json_object_unref. */
JsonObject *waybox_request(const std::string &request, int timeout_s) {
	std::string path;
	if (const char *s = getenv("WAYBOX_SOCK"); s && *s) {
		path = s;
	} else {
		const char *runtime = getenv("XDG_RUNTIME_DIR");
		const char *display = getenv("WAYLAND_DISPLAY");
		if (runtime && display)
			path = std::string(runtime) + "/waybox-" + display + ".sock";
	}
	struct sockaddr_un addr = {};
	addr.sun_family = AF_UNIX;
	if (path.empty() || path.size() >= sizeof(addr.sun_path))
		return nullptr;
	memcpy(addr.sun_path, path.c_str(), path.size() + 1);
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return nullptr;
	std::string reply;
	/* Never hang the window on it (a long wait goes on another thread). */
	struct timeval tv = {std::clamp(timeout_s, 1, 120), 0};
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	std::string line = request + "\n";
	if (connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) == 0 &&
			write(fd, line.data(), line.size()) == static_cast<ssize_t>(line.size())) {
		char buf[512];
		ssize_t n;
		while (!wb::contains(reply, '\n') && reply.size() < (1 << 20) &&
				(n = read(fd, buf, sizeof(buf))) > 0)
			reply.append(buf, static_cast<size_t>(n));
	}
	close(fd);
	JsonObject *out = nullptr;
	JsonParser *parser = json_parser_new();
	if (!reply.empty() && json_parser_load_from_data(parser, reply.c_str(), -1, nullptr)) {
		JsonNode *root = json_parser_get_root(parser);
		if (root && JSON_NODE_HOLDS_OBJECT(root))
			out = json_object_ref(json_node_get_object(root));
	}
	g_object_unref(parser);
	return out;
}

/* The running Waybox's version: from the environment it gave us, else
 * asked over its scripting socket; "" if neither. */
std::string running_waybox_version() {
	if (const char *v = getenv("WAYBOX_VERSION"); v && *v)
		return v;
	std::string version;
	if (JsonObject *o = waybox_request("{\"request\":\"get_version\"}")) {
		version = json_object_get_string_member_with_default(o, "version", "");
		json_object_unref(o);
	}
	return version;
}

}  // namespace wbconf
