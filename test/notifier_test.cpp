/* The notification daemon's client (notifier.hpp) against a stand-in
 * daemon on a private bus: what's sent, what's heard back, updates that
 * wait for their first's id, closing, forgetting; and with no bus.
 * Without dbus-daemon, its checks are skipped (said). */
#include "wb_test.hpp"

#include <gio/gio.h>
#include <glib/gstdio.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <functional>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "waybox/glib_thread.hpp"
#include "waybox/notifier.hpp"
#include "waybox/threads.hpp"

namespace {

const char *kXml =
		"<node><interface name='org.freedesktop.Notifications'>"
		"<method name='GetCapabilities'><arg type='as' direction='out'/></method>"
		"<method name='Notify'><arg type='s' direction='in'/><arg type='u' direction='in'/>"
		"<arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='s' direction='in'/>"
		"<arg type='as' direction='in'/><arg type='a{sv}' direction='in'/><arg type='i' direction='in'/>"
		"<arg type='u' direction='out'/></method>"
		"<method name='CloseNotification'><arg type='u' direction='in'/></method>"
		"</interface></node>";

/* One Notify as the stand-in got it. */
struct Got {
	std::string app, icon, summary, body;
	uint32_t replaces = 0;
	std::vector<std::string> actions;
	int urgency = -1;
	int32_t expire = 0;
};

/* The stand-in daemon, on the test's thread (its context iterated by
 * pump()). `hold`: Notify calls kept unanswered until answer(). */
struct Daemon {
	GDBusConnection *conn = nullptr;
	std::vector<Got> got;
	std::vector<uint32_t> closed;
	std::vector<GDBusMethodInvocation *> held;
	bool hold = false;
	uint32_t next = 7;

	void emit(const char *signal, GVariant *params) {
		g_dbus_connection_emit_signal(conn, nullptr, "/org/freedesktop/Notifications",
				"org.freedesktop.Notifications", signal, params, nullptr);
	}
	void answer() {
		for (GDBusMethodInvocation *inv : held) {
			uint32_t id = next++;
			g_dbus_method_invocation_return_value(inv, g_variant_new("(u)", id));
		}
		held.clear();
	}
};

void on_call(GDBusConnection *, const char *, const char *, const char *, const char *method,
		GVariant *params, GDBusMethodInvocation *inv, gpointer data) {
	auto *d = static_cast<Daemon *>(data);
	if (g_str_equal(method, "GetCapabilities")) {
		const char *caps[] = {"body", "actions", nullptr};
		g_dbus_method_invocation_return_value(inv, g_variant_new("(^as)", caps));
	} else if (g_str_equal(method, "Notify")) {
		Got g;
		const char *app, *icon, *summary, *body;
		GVariantIter *acts, *hints;
		g_variant_get(params, "(&su&s&s&sasa{sv}i)", &app, &g.replaces, &icon, &summary, &body, &acts,
				&hints, &g.expire);
		g.app = app;
		g.icon = icon;
		g.summary = summary;
		g.body = body;
		const char *s;
		while (g_variant_iter_next(acts, "&s", &s))
			g.actions.emplace_back(s);
		const char *key;
		GVariant *v;
		while (g_variant_iter_next(hints, "{&sv}", &key, &v)) {
			if (g_str_equal(key, "urgency") && g_variant_is_of_type(v, G_VARIANT_TYPE_BYTE))
				g.urgency = g_variant_get_byte(v);
			g_variant_unref(v);
		}
		g_variant_iter_free(acts);
		g_variant_iter_free(hints);
		uint32_t replaces = g.replaces;
		d->got.push_back(std::move(g));
		if (d->hold) {
			d->held.push_back(inv);
		} else {
			uint32_t id = replaces != 0 ? replaces : d->next++;
			g_dbus_method_invocation_return_value(inv, g_variant_new("(u)", id));
		}
	} else if (g_str_equal(method, "CloseNotification")) {
		uint32_t id = 0;
		g_variant_get(params, "(u)", &id);
		d->closed.push_back(id);
		g_dbus_method_invocation_return_value(inv, nullptr);
		d->emit("NotificationClosed", g_variant_new("(uu)", id, 3u));
	}
}

/* Runs the stand-in's context and the main queue until `done` (or 5 s). */
bool pump(wb::MainQueue &q, const std::function<bool()> &done) {
	auto end = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (std::chrono::steady_clock::now() < end) {
		while (g_main_context_iteration(nullptr, FALSE)) {
		}
		q.run();
		if (done())
			return true;
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	}
	return false;
}

wb::Notifier::Note note(std::string summary, uint64_t replaces = 0) {
	wb::Notifier::Note n;
	n.summary = std::move(summary);
	n.replaces = replaces;
	return n;
}

/* Runs both for a moment (what's to come, if anything, has come). */
void settle(wb::MainQueue &q) {
	auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
	while (std::chrono::steady_clock::now() < end) {
		while (g_main_context_iteration(nullptr, FALSE)) {
		}
		q.run();
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	}
}

/* A private bus (its own folder; activates nothing): its address, or "". */
std::string start_bus(GPid *pid, std::string &dir) {
	char *path = g_find_program_in_path("dbus-daemon");
	if (path == nullptr)
		return "";
	g_free(path);
	char *tmp = g_dir_make_tmp("wb-notifier-XXXXXX", nullptr);
	if (tmp == nullptr)
		return "";
	dir = tmp;
	g_free(tmp);
	std::string conf = dir + "/session.conf";
	std::string text = "<!DOCTYPE busconfig PUBLIC \"-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN\" "
			"\"http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd\"><busconfig>"
			"<type>session</type><listen>unix:dir=" + dir + "</listen><auth>EXTERNAL</auth>"
			"<policy context=\"default\"><allow send_destination=\"*\" eavesdrop=\"true\"/>"
			"<allow eavesdrop=\"true\"/><allow own=\"*\"/></policy></busconfig>";
	g_file_set_contents(conf.c_str(), text.c_str(), -1, nullptr);
	std::string cf = "--config-file=" + conf;
	const char *argv[] = {"dbus-daemon", cf.c_str(), "--nofork", "--print-address", nullptr};
	int out = -1;
	if (!g_spawn_async_with_pipes(nullptr, const_cast<char **>(argv), nullptr,
			static_cast<GSpawnFlags>(G_SPAWN_SEARCH_PATH | G_SPAWN_DO_NOT_REAP_CHILD), nullptr,
			nullptr, pid, nullptr, &out, nullptr, nullptr))
		return "";
	std::string addr;
	char c;
	while (read(out, &c, 1) == 1 && c != '\n')
		addr += c;
	close(out);
	return addr;
}

void remove_dir(const std::string &dir) {
	GDir *d = g_dir_open(dir.c_str(), 0, nullptr);
	if (d != nullptr) {
		while (const char *n = g_dir_read_name(d))
			g_remove((dir + "/" + n).c_str());
		g_dir_close(d);
	}
	g_rmdir(dir.c_str());
}

}  // namespace

/* (no bus first: the process's session bus, once connected, stays) */
WB_TEST(notifier_without_a_bus) {
	g_setenv("DBUS_SESSION_BUS_ADDRESS", "unix:path=/nonexistent/wb-notifier-test", TRUE);
	auto q = std::make_shared<wb::MainQueue>();
	wb::GLibThread glib;
	wb::Notifier n(glib, q);
	WB_CHECK(n.available() == wb::Notifier::Availability::Unknown);
	std::optional<bool> sent;
	std::string why;
	bool closed = false;
	wb::Notifier::Callbacks cb;
	cb.sent = [&](bool ok, const std::string &w) {
		sent = ok;
		why = w;
	};
	cb.closed = [&](uint32_t) { closed = true; };
	uint64_t h = n.send(note("x"), cb);
	WB_CHECK(h != 0);
	WB_CHECK(pump(*q, [&] { return sent.has_value(); }));
	WB_CHECK(sent == false && !why.empty());
	WB_CHECK(!closed);
	WB_CHECK(n.available() == wb::Notifier::Availability::No);
	bool asked = false;
	std::optional<std::vector<std::string>> caps{std::vector<std::string>{"x"}};
	n.capabilities([&](std::optional<std::vector<std::string>> c) {
		asked = true;
		caps = std::move(c);
	});
	WB_CHECK(pump(*q, [&] { return asked; }));
	WB_CHECK(!caps.has_value());
}

WB_TEST(notifier_with_a_daemon) {
	GPid pid = 0;
	std::string dir;
	std::string addr = start_bus(&pid, dir);
	if (addr.empty()) {
		std::printf("  (skipped: no dbus-daemon)\n");
		return;
	}
	g_setenv("DBUS_SESSION_BUS_ADDRESS", addr.c_str(), TRUE);
	Daemon d;
	d.conn = g_dbus_connection_new_for_address_sync(addr.c_str(),
			static_cast<GDBusConnectionFlags>(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
					G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION), nullptr, nullptr, nullptr);
	WB_CHECK(d.conn != nullptr);
	if (d.conn == nullptr)
		return;
	GDBusNodeInfo *node = g_dbus_node_info_new_for_xml(kXml, nullptr);
	GDBusInterfaceVTable vt = {on_call, nullptr, nullptr, {}};
	g_dbus_connection_register_object(d.conn, "/org/freedesktop/Notifications", node->interfaces[0], &vt,
			&d, nullptr, nullptr);
	GVariant *r = g_dbus_connection_call_sync(d.conn, "org.freedesktop.DBus", "/org/freedesktop/DBus",
			"org.freedesktop.DBus", "RequestName",
			g_variant_new("(su)", "org.freedesktop.Notifications", 0u), nullptr,
			G_DBUS_CALL_FLAGS_NONE, -1, nullptr, nullptr);
	WB_CHECK(r != nullptr);
	if (r != nullptr)
		g_variant_unref(r);

	auto q = std::make_shared<wb::MainQueue>();
	{
		wb::GLibThread glib;
		wb::Notifier n(glib, q);
		/* Sent: its fields as given. */
		int sent_ok = 0;
		std::vector<std::string> actions;
		std::vector<uint32_t> reasons;
		wb::Notifier::Callbacks cb;
		cb.sent = [&](bool ok, const std::string &) { sent_ok += ok ? 1 : -100; };
		cb.action = [&](const std::string &k) { actions.push_back(k); };
		cb.closed = [&](uint32_t reason) { reasons.push_back(reason); };
		uint64_t h = n.send({.app = "Waybox: t.lua", .summary = "Build done", .body = "0 errors",
				.icon = "emblem-ok", .urgency = 2, .expire_ms = 5000,
				.actions = {{"1", "Show"}, {"2", "Dismiss"}}}, cb);
		WB_CHECK(pump(*q, [&] { return sent_ok == 1; }));
		WB_CHECK(d.got.size() == 1);
		if (d.got.size() == 1) {
			const Got &g = d.got[0];
			WB_CHECK(g.app == "Waybox: t.lua" && g.summary == "Build done" && g.body == "0 errors");
			WB_CHECK(g.icon == "emblem-ok" && g.urgency == 2 && g.expire == 5000 && g.replaces == 0);
			WB_CHECK((g.actions == std::vector<std::string>{"1", "Show", "2", "Dismiss"}));
		}
		WB_CHECK(n.available() == wb::Notifier::Availability::Yes);
		/* Its capabilities asked, once a send went. */
		WB_CHECK(pump(*q, [&] { return n.last_capabilities().has_value(); }));
		WB_CHECK((n.last_capabilities() == std::vector<std::string>{"body", "actions"}));

		/* An action heard; another's (an id not ours) not. */
		d.emit("ActionInvoked", g_variant_new("(us)", 7u, "2"));
		d.emit("ActionInvoked", g_variant_new("(us)", 99u, "1"));
		WB_CHECK(pump(*q, [&] { return !actions.empty(); }));
		settle(*q);  /* (nothing more comes) */
		WB_CHECK((actions == std::vector<std::string>{"2"}));

		/* An update: the same handle, replacing the daemon's id. */
		uint64_t h2 = n.send(note("Build done (again)", h), cb);
		WB_CHECK(h2 == h);
		WB_CHECK(pump(*q, [&] { return sent_ok == 2; }));
		WB_CHECK(d.got.size() == 2 && d.got.back().replaces == 7);

		/* Closed: heard, and the handle's ended (its id another's now). */
		n.close(h);
		WB_CHECK(pump(*q, [&] { return !reasons.empty(); }));
		WB_CHECK((d.closed == std::vector<uint32_t>{7}) && (reasons == std::vector<uint32_t>{3}));
		d.emit("ActionInvoked", g_variant_new("(us)", 7u, "1"));
		settle(*q);
		WB_CHECK(actions.size() == 1);
		/* (closed again: nothing sent, the daemon's id may be another's) */
		n.close(h);
		settle(*q);
		WB_CHECK(d.closed.size() == 1);
		/* Replacing an ended one: a new notification, a new handle. */
		uint64_t h3 = n.send(note("New", h));
		WB_CHECK(h3 != h);
		WB_CHECK(pump(*q, [&] { return d.got.size() == 3; }));
		WB_CHECK(d.got.back().replaces == 0);

		/* An update sent before the first has its id: it waits for it. */
		d.hold = true;
		int a_sent = 0;
		wb::Notifier::Callbacks acb;
		acb.sent = [&](bool ok, const std::string &) { a_sent += ok; };
		uint64_t ha = n.send(note("A"), acb);
		uint64_t hb = n.send(note("A2", ha), acb);
		WB_CHECK(hb == ha);
		WB_CHECK(pump(*q, [&] { return d.got.size() == 4; }));
		settle(*q);
		WB_CHECK(d.got.size() == 4);  /* (the update not sent yet) */
		d.hold = false;
		d.answer();  /* (A gets id 9) */
		WB_CHECK(pump(*q, [&] { return d.got.size() == 5 && a_sent == 2; }));
		if (d.got.size() == 5)
			WB_CHECK(d.got[4].summary == "A2" && d.got[4].replaces == 9);
		/* A close sent before the id: also waits for it. */
		d.hold = true;
		uint64_t hc = n.send(note("C"));
		n.close(hc);
		WB_CHECK(pump(*q, [&] { return d.got.size() == 6; }));
		settle(*q);
		WB_CHECK(d.closed.size() == 1);
		d.hold = false;
		d.answer();
		WB_CHECK(pump(*q, [&] { return d.closed.size() == 2; }));
		if (d.closed.size() == 2)
			WB_CHECK(d.closed[1] == 10);

		/* Forgotten: stays up, nothing heard. */
		std::vector<std::string> f_actions;
		wb::Notifier::Callbacks fcb;
		fcb.action = [&](const std::string &k) { f_actions.push_back(k); };
		uint64_t hf = n.send(note("F"), fcb);
		WB_CHECK(pump(*q, [&] { return d.got.size() == 7; }));
		settle(*q);
		n.forget(hf);
		d.emit("ActionInvoked", g_variant_new("(us)", 11u, "1"));
		settle(*q);
		WB_CHECK(f_actions.empty());

		/* Gone with a call unanswered: nothing comes, nothing breaks. */
		d.hold = true;
		wb::Notifier::Callbacks lcb;
		lcb.sent = [](bool, const std::string &) { std::abort(); };
		n.send(note("Late"), lcb);
		WB_CHECK(pump(*q, [&] { return d.got.size() == 8; }));
	}
	d.hold = false;
	d.answer();
	settle(*q);

	g_dbus_node_info_unref(node);
	g_dbus_connection_close_sync(d.conn, nullptr, nullptr);
	g_object_unref(d.conn);
	kill(pid, SIGTERM);
	waitpid(pid, nullptr, 0);
	g_spawn_close_pid(pid);
	remove_dir(dir);
}
