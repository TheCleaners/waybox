/*
 * The hub's consent calls to the compositor (compositor_link.hpp).
 */
#include "waybox/glib_ptr.hpp"
#include "compositor_link.hpp"

#include <gio/gio.h>

#include <memory>

namespace wb::agent {

namespace {

constexpr const char *kPath = "/org/freedesktop/AgentCompositor1";
constexpr const char *kIface = "org.freedesktop.AgentCompositor1";
constexpr int kCallTimeoutMs = 5000;

wb::GObjectPtr<GDBusConnection> g_conn;
guint g_sub = 0, g_sub_confirmed = 0;
std::function<void(uint32_t, const std::string &, const AnswerDetails &)> g_answered;
std::function<void(uint32_t, bool, const std::string &)> g_confirmed;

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
		} else if (const json::Array *a = v.array()) {
			GVariantBuilder ab;
			g_variant_builder_init(&ab, G_VARIANT_TYPE("as"));
			for (const json::Value &e : *a)
				if (const std::string *s = e.string())
					g_variant_builder_add(&ab, "s", s->c_str());
			g_variant_builder_add(&b, "{sv}", k.c_str(), g_variant_builder_end(&ab));
		}
	}
	return g_variant_builder_end(&b);
}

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
	if (g_confirmed)
		g_confirmed(id, yes && why.empty(), why);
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
}

void compositor_link_stop() {
	if (g_conn == nullptr)
		return;
	g_dbus_connection_signal_unsubscribe(g_conn.get(), g_sub);
	g_dbus_connection_signal_unsubscribe(g_conn.get(), g_sub_confirmed);
	g_conn.reset();
	g_sub = g_sub_confirmed = 0;
}

void compositor_ask(const json::Object &question, std::function<void(uint32_t id)> asked) {
	call_for_id("Ask", question, std::move(asked));
}

void compositor_confirm(const json::Object &change, std::function<void(uint32_t id)> asked) {
	call_for_id("Confirm", change, std::move(asked));
}

void compositor_stop_assistants() {
	if (g_conn == nullptr)
		return;
	g_dbus_connection_call(g_conn.get(), nullptr, kPath, kIface, "StopAssistants", nullptr, nullptr,
			G_DBUS_CALL_FLAGS_NONE, kCallTimeoutMs, nullptr, nullptr, nullptr);
}

void compositor_close_question(uint32_t id) {
	if (g_conn == nullptr)
		return;
	g_dbus_connection_call(g_conn.get(), nullptr, kPath, kIface, "CloseQuestion", g_variant_new("(u)", id),
			nullptr, G_DBUS_CALL_FLAGS_NONE, kCallTimeoutMs, nullptr, nullptr, nullptr);
}

void compositor_on_answered(
		std::function<void(uint32_t, const std::string &, const AnswerDetails &)> f) {
	g_answered = std::move(f);
}

void compositor_on_confirmed(std::function<void(uint32_t, bool, const std::string &)> f) {
	g_confirmed = std::move(f);
}

}  // namespace wb::agent
