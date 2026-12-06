/* ui__pick_file through the portal's FileChooser (file_chooser.hpp). */
#include "file_chooser.hpp"

#include <format>
#include <map>
#include <memory>

#include "compositor_link.hpp"
#include "portal_backend.hpp"
#include "ui_providers.hpp"
#include "waybox/glib_ptr.hpp"

namespace wb::agent {

namespace {

constexpr const char *kPortal = "org.freedesktop.portal.Desktop";
constexpr const char *kPortalPath = "/org/freedesktop/portal/desktop";
constexpr const char *kFileChooser = "org.freedesktop.portal.FileChooser";
constexpr const char *kImplFileChooser = "org.freedesktop.impl.portal.FileChooser";
constexpr const char *kRequest = "org.freedesktop.portal.Request";
/* The compositor's name for the chooser's process (UiRequest). */
constexpr const char *kHold = "org.freedesktop.portal.FileChooser";

struct Pick {
	PickFile p;
	McpClient::Done done;
	McpClient::Progress progress;
	std::string request;  /* its Request object ("" until sent) */
	guint response_sub = 0, keepalive = 0;
	bool holding = false;
	uint32_t pid = 0;  /* the chooser's process */
	wb::GObjectPtr<GCancellable> cancel{g_cancellable_new()};
};

struct State {
	wb::GObjectPtr<GDBusConnection> bus;
	guint keepalive_ms = 10000;
	uint32_t input_pause_ms = 500;
	std::map<unsigned, std::unique_ptr<Pick>> picks;
	unsigned next = 1;
};

std::unique_ptr<State> g;

json::Object text_result(const std::string &text, json::Object structured) {
	return json::Object{{"content", json::Array{json::Object{{"type", "text"}, {"text", text}}}},
			{"structuredContent", std::move(structured)}};
}

json::Object error(const std::string &message, bool not_sent) {
	json::Object e{{"code", -32603.0}, {"message", message}};
	if (not_sent)
		e["not_sent"] = true;
	return e;
}

/* The compositor's name for a pick's window: the chooser's process,
 * with the title asked for (UiRequest), one per pick. */
std::string hold_name(unsigned handle) {
	return std::format("{}/{}", kHold, handle);
}

void unhold(unsigned handle, Pick &k) {
	if (!k.holding)
		return;
	k.holding = false;
	compositor_ui_request(hold_name(handle), k.pid, false, 0, [](bool, std::string) {});
}

void end(unsigned handle, bool ok, json::Object body) {
	if (!g)
		return;
	auto it = g->picks.find(handle);
	if (it == g->picks.end())
		return;
	auto k = std::move(it->second);
	g->picks.erase(it);
	if (k->response_sub != 0)
		g_dbus_connection_signal_unsubscribe(g->bus.get(), k->response_sub);
	if (k->keepalive != 0)
		g_source_remove(k->keepalive);
	g_cancellable_cancel(k->cancel.get());
	unhold(handle, *k);
	k->done(ok, std::move(body));
}

/* The portal's answer: 0 picked (uris), 1 cancelled by the user, 2 other. */
void on_response(GDBusConnection *, const char *, const char *, const char *, const char *,
		GVariant *params, gpointer d) {
	unsigned handle = GPOINTER_TO_UINT(d);
	if (!g || !g->picks.contains(handle))
		return;
	guint32 code = 2;
	GVariant *raw = nullptr;
	g_variant_get(params, "(u@a{sv})", &code, &raw);
	wb::GVariantPtr results(raw);
	if (code == 1)
		return end(handle, true, text_result("The user cancelled.", json::Object{{"cancelled", true}}));
	if (code != 0)
		return end(handle, true, text_result("The chooser closed without a file.", json::Object{{"closed", true}}));
	const char **uris = nullptr;
	std::string path;
	if (g_variant_lookup(results.get(), "uris", "^a&s", &uris) && uris != nullptr && uris[0] != nullptr) {
		wb::GCharPtr p(g_filename_from_uri(uris[0], nullptr, nullptr));
		if (p)
			path = p.get();
	}
	g_free(uris);
	if (path.empty())
		return end(handle, false, error("the chooser gave no local file", false));
	end(handle, true, text_result("The user picked: " + path, json::Object{{"path", path}}));
}

/* The chooser's process is known to the compositor: ask the portal. */
void send(unsigned handle) {
	Pick &k = *g->picks[handle];
	/* (the Request's path, as the portal makes it: subscribed before
	 * asking, so a quick answer isn't missed) */
	std::string token = std::format("waybox_pick_{}", handle);
	std::string sender = g_dbus_connection_get_unique_name(g->bus.get());
	for (char &c : sender)
		if (c == '.')
			c = '_';
	k.request = std::format("{}/request/{}/{}", kPortalPath, sender.substr(1), token);
	k.response_sub = g_dbus_connection_signal_subscribe(g->bus.get(), kPortal, kRequest, "Response",
			k.request.c_str(), nullptr, G_DBUS_SIGNAL_FLAGS_NONE, on_response, GUINT_TO_POINTER(handle), nullptr);
	GVariantBuilder opts;
	g_variant_builder_init(&opts, G_VARIANT_TYPE("a{sv}"));
	g_variant_builder_add(&opts, "{sv}", "handle_token", g_variant_new_string(token.c_str()));
	g_variant_builder_add(&opts, "{sv}", "modal", g_variant_new_boolean(FALSE));
	if (!k.p.filters.empty()) {
		std::string name;
		GVariantBuilder pats;
		g_variant_builder_init(&pats, G_VARIANT_TYPE("a(us)"));
		for (const std::string &f : k.p.filters) {
			g_variant_builder_add(&pats, "(us)", 0u, f.c_str());
			name += (name.empty() ? "" : ", ") + f;
		}
		GVariantBuilder filters;
		g_variant_builder_init(&filters, G_VARIANT_TYPE("a(sa(us))"));
		g_variant_builder_add(&filters, "(s@a(us))", name.c_str(), g_variant_builder_end(&pats));
		g_variant_builder_add(&opts, "{sv}", "filters", g_variant_builder_end(&filters));
	}
	std::string title = pick_file_title(k.p.prompt, k.p.from);
	g_dbus_connection_call(g->bus.get(), kPortal, kPortalPath, kFileChooser, k.p.save ? "SaveFile" : "OpenFile",
			g_variant_new("(ssa{sv})", "", title.c_str(), &opts), G_VARIANT_TYPE("(o)"),
			G_DBUS_CALL_FLAGS_NONE, -1, k.cancel.get(), [](GObject *src, GAsyncResult *res, gpointer d) {
		unsigned handle = GPOINTER_TO_UINT(d);
		wb::GErrorPtr err;
		wb::GVariantPtr r{g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, wb::out_ptr(err))};
		if (!g || !g->picks.contains(handle))
			return;
		if (!r) {
			g_dbus_error_strip_remote_error(err.get());
			return end(handle, false, error(std::format("the file chooser couldn't open: {}", err->message), true));
		}
		const char *path = nullptr;
		g_variant_get(r.get(), "(&o)", &path);
		Pick &k = *g->picks[handle];
		if (path != nullptr && k.request != path) {  /* (an older portal's own path) */
			g_dbus_connection_signal_unsubscribe(g->bus.get(), k.response_sub);
			k.request = path;
			k.response_sub = g_dbus_connection_signal_subscribe(g->bus.get(), kPortal, kRequest, "Response",
					path, nullptr, G_DBUS_SIGNAL_FLAGS_NONE, on_response, GUINT_TO_POINTER(handle), nullptr);
		}
		/* Waiting on the user: said, so the call isn't taken for stuck. */
		k.keepalive = g_timeout_add(g->keepalive_ms, [](gpointer d) -> gboolean {
			unsigned h = GPOINTER_TO_UINT(d);
			if (!g || !g->picks.contains(h))
				return G_SOURCE_REMOVE;
			if (g->picks[h]->progress)
				g->picks[h]->progress(0, json::Value(), "waiting for the user's pick");
			return G_SOURCE_CONTINUE;
		}, GUINT_TO_POINTER(handle));
	}, GUINT_TO_POINTER(handle));
}

/* The chooser's window told to the compositor (its process, its title:
 * the chooser draws other programs' dialogs too), then sent. */
void hold_then_send(unsigned handle, uint32_t pid) {
	Pick &k = *g->picks[handle];
	k.pid = pid;
	compositor_ui_request(hold_name(handle), pid, true, g->input_pause_ms, [handle, pid](bool ok, std::string why) {
		if (!g || !g->picks.contains(handle)) {  /* (ended meanwhile: let go) */
			if (ok)
				compositor_ui_request(hold_name(handle), pid, false, 0, [](bool, std::string) {});
			return;
		}
		if (!ok)
			return end(handle, false, error(std::format("the compositor didn't take the file chooser's "
					"process ({}): no chooser shown", why), true));
		g->picks[handle]->holding = true;
		send(handle);
	}, pick_file_title(k.p.prompt, k.p.from));
}

/* The backend's process (started first if need be), then held. */
void find_backend(unsigned handle) {
	std::string name = portal_backend(portal_search_from_env(), kImplFileChooser);
	if (name.empty())
		return end(handle, false, error("no file chooser is set up for the portal", true));
	auto *cancel = g->picks[handle]->cancel.get();
	auto ask_pid = [](unsigned handle, const std::string &name) {
		g_dbus_connection_call(g->bus.get(), "org.freedesktop.DBus", "/org/freedesktop/DBus",
				"org.freedesktop.DBus", "GetConnectionUnixProcessID", g_variant_new("(s)", name.c_str()),
				G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, -1, g->picks[handle]->cancel.get(),
				[](GObject *src, GAsyncResult *res, gpointer d) {
			unsigned handle = GPOINTER_TO_UINT(d);
			wb::GErrorPtr err;
			wb::GVariantPtr r{g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, wb::out_ptr(err))};
			if (!g || !g->picks.contains(handle))
				return;
			if (!r) {
				g_dbus_error_strip_remote_error(err.get());
				return end(handle, false, error(std::format("the file chooser's process isn't known: {}",
						err->message), true));
			}
			guint32 pid = 0;
			g_variant_get(r.get(), "(u)", &pid);
			hold_then_send(handle, pid);
		}, GUINT_TO_POINTER(handle));
	};
	/* (started on demand: its process exists only once running) */
	struct Ctx {
		unsigned handle;
		std::string name;
		decltype(ask_pid) next;
	};
	g_dbus_connection_call(g->bus.get(), "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
			"StartServiceByName", g_variant_new("(su)", name.c_str(), 0u), G_VARIANT_TYPE("(u)"),
			G_DBUS_CALL_FLAGS_NONE, -1, cancel, [](GObject *src, GAsyncResult *res, gpointer d) {
		std::unique_ptr<Ctx> c(static_cast<Ctx *>(d));
		wb::GErrorPtr err;
		wb::GVariantPtr r{g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, wb::out_ptr(err))};
		if (!g || !g->picks.contains(c->handle))
			return;
		(void)r;  /* (not activatable: it may run all the same; its process says) */
		c->next(c->handle, c->name);
	}, new Ctx{handle, name, ask_pid});
}

}  // namespace

std::string pick_file_title(const std::string &prompt, const std::string &from) {
	std::string who = from.empty() ? "an assistant" : "an assistant calling itself “" + from + "”";
	return (prompt.empty() ? std::string("Pick a file") : prompt) + " — for " + who;
}

void file_chooser_start(GDBusConnection *bus, const Tunables &t) {
	file_chooser_stop();
	g = std::make_unique<State>();
	g->bus.reset(bus != nullptr ? G_DBUS_CONNECTION(g_object_ref(bus)) : nullptr);
	g->keepalive_ms = ui_keepalive_ms(t);
	g->input_pause_ms = static_cast<uint32_t>(t.input_pause.count());
}

void file_chooser_stop() {
	if (!g)
		return;
	std::vector<unsigned> open;
	for (auto &[h, k] : g->picks)
		open.push_back(h);
	for (unsigned h : open)
		end(h, false, json::Object{{"code", -32603.0}, {"message", "the hub is ending"}, {"lost", true}});
	g.reset();
}

unsigned pick_file(PickFile p, McpClient::Done done, McpClient::Progress progress) {
	if (!g || !g->bus) {
		done(false, error("no session bus: the file chooser can't be shown", true));
		return 0;
	}
	unsigned handle = g->next++;
	auto k = std::make_unique<Pick>();
	k->p = std::move(p);
	k->done = std::move(done);
	k->progress = std::move(progress);
	g->picks.emplace(handle, std::move(k));
	find_backend(handle);
	return g && g->picks.contains(handle) ? handle : 0;
}

void file_chooser_cancel(unsigned handle) {
	if (!g || !g->picks.contains(handle))
		return;
	Pick &k = *g->picks[handle];
	if (!k.request.empty())
		g_dbus_connection_call(g->bus.get(), kPortal, k.request.c_str(), kRequest, "Close", nullptr, nullptr,
				G_DBUS_CALL_FLAGS_NONE, -1, nullptr, nullptr, nullptr);
	end(handle, false, json::Object{{"code", -32800.0}, {"message", "cancelled"}});
}

}  // namespace wb::agent
