/*
 * The hub's consent calls to the compositor (compositor_link.hpp).
 */
#include "waybox/glib_ptr.hpp"
#include "compositor_link.hpp"

#include <unordered_map>

#include <gio/gio.h>
#include <gio/gunixfdlist.h>

#include <memory>

namespace wb::agent {

namespace {

constexpr const char *kPath = "/org/freedesktop/AgentCompositor1";
constexpr const char *kIface = "org.freedesktop.AgentCompositor1";
constexpr int kCallTimeoutMs = 5000;

wb::GObjectPtr<GDBusConnection> g_conn;
guint g_sub = 0, g_sub_confirmed = 0, g_sub_ask_about = 0, g_sub_providers = 0;
std::function<void()> g_providers_changed;
std::function<void(const std::string &, const std::string &, const std::string &)> g_ask_about;
std::function<void(uint32_t, const std::string &, const AnswerDetails &)> g_answered;
std::function<void(uint32_t, bool, const std::string &)> g_confirmed;
/* Who asked for the confirmations being sent now (a program's own Propose:
 * its bus connection), and each one's, by id, until answered: a "don't ask
 * again" answer mutes that program. */
std::string g_asker;
bool g_by_program = false;
std::unordered_map<uint32_t, std::string> g_asked_by;
std::function<void(const std::string &, int64_t)> g_mute;

}  // namespace

GVariant *to_vardict(const json::Object &o) {
	GVariantBuilder b;
	g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
	for (const auto &[k, v] : o) {
		if (const std::string *s = v.string()) {
			g_variant_builder_add(&b, "{sv}", k.c_str(), g_variant_new_string(s->c_str()));
		} else if (const bool *x = v.boolean()) {
			g_variant_builder_add(&b, "{sv}", k.c_str(), g_variant_new_boolean(*x));
		} else if (const double *n = v.number()) {
			if (*n >= 0)
				g_variant_builder_add(&b, "{sv}", k.c_str(),
						g_variant_new_uint32(static_cast<guint32>(*n)));
		} else if (const json::Object *inner = v.object()) {
			g_variant_builder_add(&b, "{sv}", k.c_str(), to_vardict(*inner));
		} else if (const json::Array *a = v.array()) {
			/* A list of objects (aa{sv}), else of strings (as). */
			bool objects = !a->empty() && (*a)[0].object() != nullptr;
			GVariantBuilder ab;
			g_variant_builder_init(&ab, objects ? G_VARIANT_TYPE("aa{sv}") : G_VARIANT_TYPE("as"));
			for (const json::Value &e : *a) {
				if (objects && e.object())
					g_variant_builder_add_value(&ab, to_vardict(*e.object()));
				else if (const std::string *s = e.string(); !objects && s)
					g_variant_builder_add(&ab, "s", s->c_str());
			}
			g_variant_builder_add(&b, "{sv}", k.c_str(), g_variant_builder_end(&ab));
		}
	}
	return g_variant_builder_end(&b);
}

namespace {

void on_answered(GDBusConnection *, const char *, const char *, const char *, const char *,
		GVariant *params, gpointer) {
	guint32 id = 0;
	const char *answer = nullptr;
	GVariant *raw = nullptr;
	g_variant_get(params, "(u&s@a{sv})", &id, &answer, &raw);
	wb::GVariantPtr held(raw);
	GVariant *details = raw;
	AnswerDetails d;
	gint64 until = 0;
	if (g_variant_lookup(details, "until", "x", &until))
		d.until = until;
	gboolean stop = FALSE;
	if (g_variant_lookup(details, "stop_asking", "b", &stop))
		d.stop_asking = stop;
	gint64 stop_until = 0;
	if (g_variant_lookup(details, "stop_until", "x", &stop_until))
		d.stop_until = stop_until;
	const char *closed = nullptr;
	if (g_variant_lookup(details, "closed", "&s", &closed) && closed != nullptr)
		d.closed = closed;
	std::string a = answer != nullptr ? answer : "deny";
	if (g_answered)
		g_answered(id, a, d);
}

void on_confirmed(GDBusConnection *, const char *, const char *, const char *, const char *,
		GVariant *params, gpointer) {
	guint32 id = 0;
	gboolean yes = FALSE;
	GVariant *raw = nullptr;
	g_variant_get(params, "(ub@a{sv})", &id, &yes, &raw);
	wb::GVariantPtr held(raw);
	GVariant *details = raw;
	const char *closed = nullptr;
	std::string why;
	if (g_variant_lookup(details, "closed", "&s", &closed) && closed != nullptr)
		why = closed;
	gint64 mute_until = 0;
	g_variant_lookup(details, "mute_until", "x", &mute_until);
	if (auto it = g_asked_by.find(id); it != g_asked_by.end()) {
		std::string asker = std::move(it->second);
		g_asked_by.erase(it);
		if (!yes && mute_until > 0 && g_mute)
			g_mute(asker, mute_until);
	}
	if (g_confirmed)
		g_confirmed(id, yes && why.empty(), why);
}

void on_ask_about(GDBusConnection *, const char *, const char *, const char *, const char *,
		GVariant *params, gpointer) {
	const char *window = nullptr, *ask = nullptr;
	GVariant *raw = nullptr;
	g_variant_get(params, "(&s&s@a{sv})", &window, &ask, &raw);
	wb::GVariantPtr held(raw);
	const char *app_id = nullptr;
	g_variant_lookup(raw, "app_id", "&s", &app_id);
	if (g_ask_about && window != nullptr && ask != nullptr)
		g_ask_about(window, ask, app_id != nullptr ? app_id : "");
}

/* A method returning (u), its id to `asked` (0 when it failed). */
void call_for_id(const char *method, const json::Object &arg, std::function<void(uint32_t)> asked) {
	if (g_conn == nullptr) {
		asked(0);
		return;
	}
	auto *cb = new std::function<void(uint32_t)>(std::move(asked));
	g_dbus_connection_call(g_conn.get(), nullptr, kPath, kIface, method,
			g_variant_new("(@a{sv})", to_vardict(arg)), G_VARIANT_TYPE("(u)"),
			G_DBUS_CALL_FLAGS_NONE, kCallTimeoutMs, nullptr,
			[](GObject *src, GAsyncResult *res, gpointer data) {
				std::unique_ptr<std::function<void(uint32_t)>> cb(
						static_cast<std::function<void(uint32_t)> *>(data));
				wb::GVariantPtr r(g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, nullptr));
				guint32 id = 0;
				if (r)
					g_variant_get(r.get(), "(u)", &id);
				(*cb)(id);
			}, cb);
}

}  // namespace

void compositor_link_init(GDBusConnection *conn) {
	compositor_link_stop();
	g_conn.reset(wb::ref(conn));  /* (the hub's, borrowed) */
	g_sub = g_dbus_connection_signal_subscribe(g_conn.get(), nullptr, kIface, "Answered", kPath, nullptr,
			G_DBUS_SIGNAL_FLAGS_NONE, on_answered, nullptr, nullptr);
	g_sub_confirmed = g_dbus_connection_signal_subscribe(g_conn.get(), nullptr, kIface, "Confirmed", kPath,
			nullptr, G_DBUS_SIGNAL_FLAGS_NONE, on_confirmed, nullptr, nullptr);
	g_sub_ask_about = g_dbus_connection_signal_subscribe(g_conn.get(), nullptr, kIface, "AskAbout",
			kPath, nullptr, G_DBUS_SIGNAL_FLAGS_NONE, on_ask_about, nullptr, nullptr);
	g_sub_providers = g_dbus_connection_signal_subscribe(g_conn.get(), nullptr, kIface,
			"ProvidersChanged", kPath, nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
			[](GDBusConnection *, const char *, const char *, const char *, const char *, GVariant *,
					gpointer) {
				if (g_providers_changed)
					g_providers_changed();
			}, nullptr, nullptr);
}

void compositor_link_stop() {
	if (g_conn == nullptr)
		return;
	g_dbus_connection_signal_unsubscribe(g_conn.get(), g_sub);
	g_dbus_connection_signal_unsubscribe(g_conn.get(), g_sub_confirmed);
	g_dbus_connection_signal_unsubscribe(g_conn.get(), g_sub_ask_about);
	g_dbus_connection_signal_unsubscribe(g_conn.get(), g_sub_providers);
	g_conn.reset();
	g_sub = g_sub_confirmed = g_sub_ask_about = g_sub_providers = 0;
}

void compositor_ask(const json::Object &question, std::function<void(uint32_t id)> asked) {
	call_for_id("Ask", question, std::move(asked));
}

void compositor_confirm(const json::Object &change, std::function<void(uint32_t id)> asked) {
	if (!g_by_program) {
		call_for_id("Confirm", change, std::move(asked));
		return;
	}
	/* A program asked: the card says so, and may mute it (its connection:
	 * that program, until it quits). */
	json::Object c = change;
	c["by_program"] = true;
	c["can_mute"] = !g_asker.empty();
	call_for_id("Confirm", c, [asker = g_asker, asked = std::move(asked)](uint32_t id) {
		if (id != 0 && !asker.empty())
			g_asked_by[id] = asker;
		asked(id);
	});
}

void compositor_confirm_asked_by(const std::string &program, bool by_program) {
	g_asker = program;
	g_by_program = by_program;
}

void compositor_on_mute(std::function<void(const std::string &, int64_t)> f) {
	g_mute = std::move(f);
}

bool compositor_stop_assistants() {
	if (g_conn == nullptr)
		return false;
	g_dbus_connection_call(g_conn.get(), nullptr, kPath, kIface, "StopAssistants", nullptr, nullptr,
			G_DBUS_CALL_FLAGS_NONE, kCallTimeoutMs, nullptr, nullptr, nullptr);
	return true;
}

void compositor_close_question(uint32_t id) {
	if (g_conn == nullptr)
		return;
	g_dbus_connection_call(g_conn.get(), nullptr, kPath, kIface, "CloseQuestion", g_variant_new("(u)", id),
			nullptr, G_DBUS_CALL_FLAGS_NONE, kCallTimeoutMs, nullptr, nullptr, nullptr);
}

void compositor_list_providers(
		std::function<void(std::vector<std::pair<std::string, std::string>> providers)> done) {
	using Done = std::function<void(std::vector<std::pair<std::string, std::string>>)>;
	if (g_conn == nullptr) {
		done({});
		return;
	}
	g_dbus_connection_call(g_conn.get(), nullptr, kPath, kIface, "ListProviders", nullptr,
			G_VARIANT_TYPE("(a(ss))"), G_DBUS_CALL_FLAGS_NONE, kCallTimeoutMs, nullptr,
			[](GObject *src, GAsyncResult *res, gpointer data) {
				std::unique_ptr<Done> cb(static_cast<Done *>(data));
				wb::GVariantPtr r(g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, nullptr));
				std::vector<std::pair<std::string, std::string>> out;
				if (r) {
					GVariantIter *it = nullptr;
					g_variant_get(r.get(), "(a(ss))", &it);
					const char *id = nullptr, *manifest = nullptr;
					while (g_variant_iter_loop(it, "(&s&s)", &id, &manifest))
						out.emplace_back(id, manifest);
					g_variant_iter_free(it);
				}
				(*cb)(std::move(out));
			}, new Done(std::move(done)));
}

void compositor_open_provider(const std::string &id, std::function<void(UniqueFd fd, std::string error)> done) {
	if (g_conn == nullptr) {
		done(UniqueFd(), "the compositor isn't connected");
		return;
	}
	using Done = std::function<void(UniqueFd, std::string)>;
	g_dbus_connection_call_with_unix_fd_list(g_conn.get(), nullptr, kPath, kIface, "OpenProvider",
			g_variant_new("(s)", id.c_str()), G_VARIANT_TYPE("(h)"), G_DBUS_CALL_FLAGS_NONE,
			kCallTimeoutMs, nullptr, nullptr,
			[](GObject *src, GAsyncResult *res, gpointer data) {
				std::unique_ptr<Done> cb(static_cast<Done *>(data));
				wb::GErrorPtr err;
				GUnixFDList *raw_fds = nullptr;
				wb::GVariantPtr r(g_dbus_connection_call_with_unix_fd_list_finish(G_DBUS_CONNECTION(src),
						&raw_fds, res, wb::out_ptr(err)));
				wb::GObjectPtr<GUnixFDList> fds(raw_fds);
				if (!r) {
					if (err)
						g_dbus_error_strip_remote_error(err.get());
					(*cb)(UniqueFd(), err ? err->message : "no answer");
					return;
				}
				gint32 index = -1;
				g_variant_get(r.get(), "(h)", &index);
				UniqueFd fd(fds && index >= 0 ? g_unix_fd_list_get(fds.get(), index, nullptr) : -1);
				if (!fd)
					(*cb)(UniqueFd(), "the compositor sent no socket");
				else
					(*cb)(std::move(fd), {});
			}, new Done(std::move(done)));
}

void compositor_on_providers_changed(std::function<void()> f) {
	g_providers_changed = std::move(f);
}

void compositor_capture(const std::string &window, unsigned max_size, const std::string &who,
		bool by_ask, GCancellable *cancel, std::function<void(UniqueFd, std::string)> done) {
	if (g_conn == nullptr) {
		done(UniqueFd(), "the compositor isn't connected");
		return;
	}
	json::Object target{{"window", window}};
	json::Object options{{"max_size", static_cast<double>(max_size)}, {"label", who},
			{"by_ask", by_ask}};
	using Done = std::function<void(UniqueFd, std::string)>;
	g_dbus_connection_call_with_unix_fd_list(g_conn.get(), nullptr, kPath, kIface, "Capture",
			g_variant_new("(@a{sv}@a{sv})", to_vardict(target), to_vardict(options)),
			G_VARIANT_TYPE("(h)"), G_DBUS_CALL_FLAGS_NONE, kCallTimeoutMs, nullptr, cancel,
			[](GObject *src, GAsyncResult *res, gpointer data) {
				std::unique_ptr<Done> cb(static_cast<Done *>(data));
				wb::GErrorPtr err;
				GUnixFDList *raw_fds = nullptr;
				wb::GVariantPtr r(g_dbus_connection_call_with_unix_fd_list_finish(G_DBUS_CONNECTION(src),
						&raw_fds, res, wb::out_ptr(err)));
				wb::GObjectPtr<GUnixFDList> fds(raw_fds);
				if (g_error_matches(err.get(), G_IO_ERROR, G_IO_ERROR_CANCELLED))
					return;
				if (!r) {
					wb::GCharPtr remote(g_dbus_error_get_remote_error(err.get()));
					if (err)
						g_dbus_error_strip_remote_error(err.get());
					(*cb)(UniqueFd(), err ? err->message : "no answer");
					return;
				}
				gint32 index = -1;
				g_variant_get(r.get(), "(h)", &index);
				UniqueFd fd(fds && index >= 0 ? g_unix_fd_list_get(fds.get(), index, nullptr) : -1);
				if (!fd)
					(*cb)(UniqueFd(), "the compositor sent no image");
				else
					(*cb)(std::move(fd), {});
			}, new Done(std::move(done)));
}

void compositor_set_offers(const std::vector<std::pair<std::string, std::string>> &asks) {
	if (g_conn == nullptr)
		return;
	GVariantBuilder list;
	g_variant_builder_init(&list, G_VARIANT_TYPE("a(ss)"));
	for (const auto &[id, label] : asks)
		g_variant_builder_add(&list, "(ss)", id.c_str(), label.c_str());
	GVariantBuilder b;
	g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
	g_variant_builder_add(&b, "{sv}", "asks", g_variant_builder_end(&list));
	g_dbus_connection_call(g_conn.get(), nullptr, kPath, kIface, "SetOffers",
			g_variant_new("(a{sv})", &b), nullptr, G_DBUS_CALL_FLAGS_NONE, kCallTimeoutMs,
			nullptr, nullptr, nullptr);
}

void compositor_redeem_activation(const std::string &token, uint32_t pid, std::function<void(bool)> done) {
	if (g_conn == nullptr || pid == 0 || token.empty()) {
		done(false);
		return;
	}
	using Done = std::function<void(bool)>;
	g_dbus_connection_call(g_conn.get(), nullptr, kPath, kIface, "RedeemActivation",
			g_variant_new("(su)", token.c_str(), pid),
			G_VARIANT_TYPE("(b)"), G_DBUS_CALL_FLAGS_NONE, kCallTimeoutMs, nullptr,
			[](GObject *src, GAsyncResult *res, gpointer d) {
		std::unique_ptr<Done> cb(static_cast<Done *>(d));
		/* (an error, a compositor without it: no) */
		wb::GVariantPtr r(g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, nullptr));
		gboolean yes = FALSE;
		if (r)
			g_variant_get(r.get(), "(b)", &yes);
		(*cb)(yes);
	}, new Done(std::move(done)));
}

void compositor_ui_request(const std::string &conn, uint32_t pid, bool open, uint32_t input_pause_ms,
		std::function<void(bool ok, std::string why)> done) {
	if (g_conn == nullptr) {
		done(false, "the compositor isn't connected");
		return;
	}
	GVariantBuilder info;
	g_variant_builder_init(&info, G_VARIANT_TYPE("a{sv}"));
	g_variant_builder_add(&info, "{sv}", "pid", g_variant_new_uint32(pid));
	g_variant_builder_add(&info, "{sv}", "open", g_variant_new_boolean(open));
	g_variant_builder_add(&info, "{sv}", "input_pause_ms", g_variant_new_uint32(input_pause_ms));
	using Done = std::function<void(bool, std::string)>;
	g_dbus_connection_call(g_conn.get(), nullptr, kPath, kIface, "UiRequest",
			g_variant_new("(sa{sv})", conn.c_str(), &info), nullptr, G_DBUS_CALL_FLAGS_NONE,
			kCallTimeoutMs, nullptr, [](GObject *src, GAsyncResult *res, gpointer d) {
		std::unique_ptr<Done> cb(static_cast<Done *>(d));
		wb::GErrorPtr err;
		wb::GVariantPtr r(g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, wb::out_ptr(err)));
		if (!r)
			g_dbus_error_strip_remote_error(err.get());
		(*cb)(r != nullptr, r ? std::string() : std::string(err->message));
	}, new Done(std::move(done)));
}

void compositor_on_ask_about(
		std::function<void(const std::string &, const std::string &, const std::string &)> f) {
	g_ask_about = std::move(f);
}

void compositor_on_answered(
		std::function<void(uint32_t, const std::string &, const AnswerDetails &)> f) {
	g_answered = std::move(f);
}

void compositor_on_confirmed(std::function<void(uint32_t, bool, const std::string &)> f) {
	g_confirmed = std::move(f);
}

}  // namespace wb::agent
