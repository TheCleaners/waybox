#include "wb_test.hpp"

#include <filesystem>
#include <fstream>
#include <string>

#include <stdlib.h>

#include "../agent/portal_backend.hpp"

using namespace wb::agent;
namespace fs = std::filesystem;

namespace {

constexpr const char *kFileChooser = "org.freedesktop.impl.portal.FileChooser";

/* A folder of portals and configuration folders, removed at the end. */
struct Tree {
	fs::path root;
	Tree() {
		char tmpl[] = "/tmp/wb-portalbackend-XXXXXX";
		root = mkdtemp(tmpl);
		portal("gtk", "org.freedesktop.impl.portal.desktop.gtk",
				"org.freedesktop.impl.portal.FileChooser;org.freedesktop.impl.portal.AppChooser;", "gnome");
		portal("kde", "org.freedesktop.impl.portal.desktop.kde",
				"org.freedesktop.impl.portal.FileChooser;", "KDE");
		portal("wlr", "org.freedesktop.impl.portal.desktop.wlr",
				"org.freedesktop.impl.portal.Screenshot;org.freedesktop.impl.portal.ScreenCast;", "wlroots;sway");
	}
	~Tree() {
		std::error_code ec;
		fs::remove_all(root, ec);
	}
	void portal(const char *name, const char *bus, const char *ifaces, const char *use_in) {
		fs::create_directories(root / "portals");
		std::ofstream(root / "portals" / (std::string(name) + ".portal"))
				<< "[portal]\nDBusName=" << bus << "\nInterfaces=" << ifaces << "\nUseIn=" << use_in << "\n";
	}
	void conf(const char *dir, const char *file, const char *text) {
		fs::create_directories(root / dir / "xdg-desktop-portal");
		std::ofstream(root / dir / "xdg-desktop-portal" / file) << text;
	}
	PortalSearch search(std::vector<std::string> desktops) const {
		return PortalSearch{{(root / "home").string(), (root / "etc").string(), (root / "share").string()},
				{(root / "portals").string()}, std::move(desktops)};
	}
};

}  // namespace

/* The interface's own key wins over default=; a desktop's file over the
 * generic one in the same folder; an earlier folder over later ones. */
WB_TEST(portal_backend_configured) {
	Tree t;
	t.conf("share", "waybox-portals.conf", "[preferred]\ndefault=gtk\n");
	WB_CHECK(portal_backend(t.search({"waybox"}), kFileChooser) == "org.freedesktop.impl.portal.desktop.gtk");
	t.conf("etc", "portals.conf", "[preferred]\ndefault=gtk\norg.freedesktop.impl.portal.FileChooser=kde\n");
	WB_CHECK(portal_backend(t.search({"waybox"}), kFileChooser) == "org.freedesktop.impl.portal.desktop.kde");
	t.conf("etc", "waybox-portals.conf", "[preferred]\ndefault=gtk\n");
	WB_CHECK(portal_backend(t.search({"waybox"}), kFileChooser) == "org.freedesktop.impl.portal.desktop.gtk");
	/* (a second desktop's file, in that folder, after the first's) */
	t.conf("home", "other-portals.conf", "[preferred]\ndefault=kde\n");
	WB_CHECK(portal_backend(t.search({"waybox", "other"}), kFileChooser) == "org.freedesktop.impl.portal.desktop.kde");
}

/* A list: the first that implements it; "*" any, by name; "none" none. */
WB_TEST(portal_backend_lists) {
	Tree t;
	t.conf("home", "portals.conf", "[preferred]\ndefault=wlr;kde;gtk\n");
	WB_CHECK(portal_backend(t.search({"waybox"}), kFileChooser) == "org.freedesktop.impl.portal.desktop.kde");
	t.conf("home", "portals.conf", "[preferred]\ndefault=wlr;*\n");
	WB_CHECK(portal_backend(t.search({"waybox"}), kFileChooser) == "org.freedesktop.impl.portal.desktop.gtk");
	t.conf("home", "portals.conf", "[preferred]\norg.freedesktop.impl.portal.FileChooser=none\n");
	WB_CHECK(portal_backend(t.search({"gnome"}), kFileChooser).empty());
	t.conf("home", "portals.conf", "[preferred]\ndefault=nosuch\n");
	WB_CHECK(portal_backend(t.search({"kde"}), kFileChooser) == "org.freedesktop.impl.portal.desktop.kde");
}

/* No configuration: UseIn= for one of the desktops, else none. */
WB_TEST(portal_backend_use_in) {
	Tree t;
	WB_CHECK(portal_backend(t.search({"kde"}), kFileChooser) == "org.freedesktop.impl.portal.desktop.kde");
	WB_CHECK(portal_backend(t.search({"waybox"}), kFileChooser).empty());
	WB_CHECK(portal_backend(t.search({"sway"}), kFileChooser).empty());  /* (wlr has no chooser) */
}

/* From the environment: the portals folder override; desktops lower case. */
WB_TEST(portal_backend_environment) {
	setenv("XDG_DESKTOP_PORTAL_DIR", "/nowhere/portals", 1);
	setenv("XDG_CURRENT_DESKTOP", "Waybox:GNOME", 1);
	setenv("XDG_CONFIG_DIRS", "/a:/b", 1);
	PortalSearch s = portal_search_from_env();
	WB_CHECK(s.portal_dirs == std::vector<std::string>{"/nowhere/portals"});
	WB_CHECK(s.desktops == (std::vector<std::string>{"waybox", "gnome"}));
	auto at = [&](const std::string &d) {
		return std::ranges::find(s.config_dirs, d) - s.config_dirs.begin();
	};
	WB_CHECK(at("/a") < at("/b") && at("/b") < at("/etc") && at("/etc") < at("/usr/share"));
	WB_CHECK(at("/usr/share") < static_cast<long>(s.config_dirs.size()));
}
