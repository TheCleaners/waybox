/* Which backend xdg-desktop-portal uses for an interface (portals.conf(5)). */
#include "portal_backend.hpp"

#include <glib.h>

#include <algorithm>
#include <map>
#include <optional>

#include "waybox/glib_ptr.hpp"

namespace wb::agent {

namespace {

struct Portal {
	std::string dbus_name;
	std::vector<std::string> interfaces, use_in;
};

std::vector<std::string> split(const std::string &s, char sep) {
	std::vector<std::string> out;
	size_t at = 0;
	while (at <= s.size()) {
		size_t end = s.find(sep, at);
		if (end == std::string::npos)
			end = s.size();
		std::string one = s.substr(at, end - at);
		size_t b = one.find_first_not_of(" \t"), e = one.find_last_not_of(" \t");
		if (b != std::string::npos)
			out.push_back(one.substr(b, e - b + 1));
		at = end + 1;
	}
	return out;
}

std::string lower(std::string s) {
	std::ranges::transform(s, s.begin(), [](unsigned char c) { return static_cast<char>(g_ascii_tolower(c)); });
	return s;
}

/* NAME → its .portal file (the first folder's, for each name). */
std::map<std::string, Portal> portals(const std::vector<std::string> &dirs) {
	std::map<std::string, Portal> out;
	for (const std::string &dir : dirs) {
		GDir *d = g_dir_open(dir.c_str(), 0, nullptr);
		if (d == nullptr)
			continue;
		while (const char *f = g_dir_read_name(d)) {
			std::string file = f;
			if (!file.ends_with(".portal") || file.size() <= 7)
				continue;
			std::string name = file.substr(0, file.size() - 7);
			if (out.contains(name))
				continue;
			wb::GKeyFilePtr kf(g_key_file_new());
			if (!g_key_file_load_from_file(kf.get(), (dir + "/" + file).c_str(), G_KEY_FILE_NONE, nullptr))
				continue;
			wb::GCharPtr bus(g_key_file_get_string(kf.get(), "portal", "DBusName", nullptr));
			wb::GCharPtr ifaces(g_key_file_get_string(kf.get(), "portal", "Interfaces", nullptr));
			wb::GCharPtr use_in(g_key_file_get_string(kf.get(), "portal", "UseIn", nullptr));
			if (!bus)
				continue;
			Portal p;
			p.dbus_name = bus.get();
			if (ifaces)
				p.interfaces = split(ifaces.get(), ';');
			if (use_in)
				for (const std::string &u : split(use_in.get(), ';'))
					p.use_in.push_back(lower(u));
			out.emplace(name, std::move(p));
		}
		g_dir_close(d);
	}
	return out;
}

bool implements(const Portal &p, const std::string &iface) {
	return std::ranges::find(p.interfaces, iface) != p.interfaces.end();
}

/* The configuration's list for `iface` (nullopt: no configuration file,
 * or it says nothing for it). */
std::optional<std::vector<std::string>> configured(const PortalSearch &s, const std::string &iface) {
	for (const std::string &dir : s.config_dirs) {
		std::vector<std::string> names;
		for (const std::string &d : s.desktops)
			names.push_back(d + "-portals.conf");
		names.push_back("portals.conf");
		for (const std::string &name : names) {
			std::string path = dir + "/xdg-desktop-portal/" + name;
			wb::GKeyFilePtr kf(g_key_file_new());
			if (!g_key_file_load_from_file(kf.get(), path.c_str(), G_KEY_FILE_NONE, nullptr))
				continue;
			wb::GCharPtr v(g_key_file_get_string(kf.get(), "preferred", iface.c_str(), nullptr));
			if (!v)
				v.reset(g_key_file_get_string(kf.get(), "preferred", "default", nullptr));
			if (!v)
				return std::nullopt;
			return split(v.get(), ';');
		}
	}
	return std::nullopt;
}

void add_list(std::vector<std::string> &to, const char *env, const char *fallback) {
	const char *v = g_getenv(env);
	std::string list = v != nullptr && *v != '\0' ? v : fallback;
	for (const std::string &d : split(list, ':'))
		if (std::ranges::find(to, d) == to.end())
			to.push_back(d);
}

void add_one(std::vector<std::string> &to, const std::string &d) {
	if (!d.empty() && std::ranges::find(to, d) == to.end())
		to.push_back(d);
}

}  // namespace

PortalSearch portal_search_from_env() {
	PortalSearch s;
	add_one(s.config_dirs, g_get_user_config_dir());
	add_list(s.config_dirs, "XDG_CONFIG_DIRS", "/etc/xdg");
	add_one(s.config_dirs, "/etc");
	add_one(s.config_dirs, g_get_user_data_dir());
	std::vector<std::string> data;
	add_list(data, "XDG_DATA_DIRS", "/usr/local/share:/usr/share");
	for (const std::string &d : data)
		add_one(s.config_dirs, d);
	add_one(s.config_dirs, "/usr/share");
	/* (xdg-desktop-portal's own override, else where packages put them) */
	if (const char *dir = g_getenv("XDG_DESKTOP_PORTAL_DIR"); dir != nullptr && *dir != '\0') {
		s.portal_dirs.emplace_back(dir);
	} else {
		add_one(s.portal_dirs, "/usr/share/xdg-desktop-portal/portals");
		for (const std::string &d : data)
			add_one(s.portal_dirs, d + "/xdg-desktop-portal/portals");
	}
	if (const char *desk = g_getenv("XDG_CURRENT_DESKTOP"))
		for (const std::string &d : split(desk, ':'))
			s.desktops.push_back(lower(d));
	return s;
}

std::string portal_backend(const PortalSearch &search, const std::string &iface) {
	auto all = portals(search.portal_dirs);
	if (auto list = configured(search, iface)) {
		for (const std::string &name : *list) {
			if (name == "none")
				return {};
			if (name == "*") {
				for (const auto &[n, p] : all)  /* (by name) */
					if (implements(p, iface))
						return p.dbus_name;
				continue;
			}
			auto it = all.find(name);
			if (it != all.end() && implements(it->second, iface))
				return it->second.dbus_name;
		}
	}
	for (const auto &[n, p] : all)
		if (implements(p, iface) && std::ranges::any_of(p.use_in, [&](const std::string &u) {
			return std::ranges::find(search.desktops, u) != search.desktops.end();
		}))
			return p.dbus_name;
	return {};
}

}  // namespace wb::agent
