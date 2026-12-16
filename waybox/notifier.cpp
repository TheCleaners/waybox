#include "waybox/notifier.hpp"

#include <latch>
#include <unordered_map>

#include <gio/gio.h>

#include "waybox/glib_thread.hpp"
#include "waybox/stall.hpp"
#include "waybox/threads.hpp"

namespace wb {

namespace {

constexpr const char *kName = "org.freedesktop.Notifications";
constexpr const char *kPath = "/org/freedesktop/Notifications";
constexpr const char *kIface = "org.freedesktop.Notifications";
constexpr int kCallTimeoutMs = 5000;

}  // namespace

/* The compositor's thread's side: the callbacks, what's known of the
 * daemon. */
struct Notifier::Main {
	std::unordered_map<uint64_t, Callbacks> callbacks;
	Availability avail = Availability::Unknown;
	double unavailable_at = 0;
	bool asked_caps = false;
	std::optional<std::vector<std::string>> caps;
	/* (a handle's callbacks, taken: it's ended) */
	Callbacks take(uint64_t h) {
		Callbacks c;
		if (auto it = callbacks.find(h); it != callbacks.end()) {
			c = std::move(it->second);
			callbacks.erase(it);
		}
		return c;
	}
};

/* The GLib thread's side: the connection, and which daemon id is which
 * handle's. Only touched there. */
struct Notifier::Bus : std::enable_shared_from_this<Notifier::Bus> {
	std::weak_ptr<Main> main;
	std::shared_ptr<MainQueue> queue;
	GDBusConnection *conn = nullptr;
	GCancellable *cancel = g_cancellable_new();
	bool connecting = false;  /* (no bus: asked again on the next use) */
	std::string why;          /* (why not) */
	std::vector<std::function<void()>> waiting;  /* for the connection */
	guint subs[2] = {0, 0};
	std::unordered_map<uint64_t, uint32_t> ids;      /* handle -> daemon id */
	std::unordered_map<uint32_t, uint64_t> handles;  /* daemon id -> handle */
	std::unordered_map<uint64_t, std::vector<std::function<void()>>> after;  /* waiting for an id */
	std::unordered_map<uint64_t, bool> in_flight;

	~Bus() {
		g_object_unref(cancel);
	}

	/* On the compositor's thread, if the notifier's still there. */
	void to_main(std::function<void(Main &)> work) {
		queue->post([m = main, work = std::move(work)] {
			if (auto s = m.lock())
				work(*s);
		});
	}

	/* `work` once connected (or not: conn null, `why` says why). */
	void with_conn(std::function<void()> work) {
		if (conn != nullptr) {
			work();
			return;
		}
		waiting.push_back(std::move(work));
		if (connecting)
			return;
		connecting = true;
		auto *keep = new std::shared_ptr<Bus>(shared_from_this());
		g_bus_get(G_BUS_TYPE_SESSION, cancel, [](GObject *, GAsyncResult *res, gpointer data) {
			std::unique_ptr<std::shared_ptr<Bus>> self(static_cast<std::shared_ptr<Bus> *>(data));
			(*self)->connected(res);
		}, keep);
	}

	void connected(GAsyncResult *res) {
		GError *err = nullptr;
		conn = g_bus_get_finish(res, &err);
		connecting = false;
		if (conn == nullptr) {
			why = std::string("no session bus: ") + (err ? err->message : "?");
			if (err)
				g_error_free(err);
		} else {
			why.clear();
			/* (the bus going away doesn't end Waybox) */
			g_dbus_connection_set_exit_on_close(conn, FALSE);
			/* (each with its own weak reference: a signal already on its
			 * way when unsubscribed finds nothing) */
			auto weak = [this] {
				return static_cast<gpointer>(new std::weak_ptr<Bus>(weak_from_this()));
			};
			auto drop = [](gpointer p) { delete static_cast<std::weak_ptr<Bus> *>(p); };
			subs[0] = g_dbus_connection_signal_subscribe(conn, nullptr, kIface, "ActionInvoked", kPath,
					nullptr, G_DBUS_SIGNAL_FLAGS_NONE, on_signal, weak(), drop);
			subs[1] = g_dbus_connection_signal_subscribe(conn, nullptr, kIface, "NotificationClosed",
					kPath, nullptr, G_DBUS_SIGNAL_FLAGS_NONE, on_signal, weak(), drop);
		}
		std::vector<std::function<void()>> w = std::move(waiting);
		waiting.clear();
		for (auto &f : w)
			f();
	}

	static void on_signal(GDBusConnection *, const char *, const char *, const char *,
			const char *signal, GVariant *params, gpointer data) {
		std::shared_ptr<Bus> b = static_cast<std::weak_ptr<Bus> *>(data)->lock();
		if (!b || b->conn == nullptr)
			return;
		if (g_str_equal(signal, "ActionInvoked") &&
				g_variant_is_of_type(params, G_VARIANT_TYPE("(us)"))) {
			uint32_t id = 0;
			const char *key = nullptr;
			g_variant_get(params, "(u&s)", &id, &key);
			auto it = b->handles.find(id);
			if (it == b->handles.end())
				return;
			b->to_main([h = it->second, k = std::string(key)](Main &m) {
				auto c = m.callbacks.find(h);
				if (c != m.callbacks.end() && c->second.action) {
					auto f = c->second.action;  /* (it may send, or forget) */
					f(k);
				}
			});
		} else if (g_str_equal(signal, "NotificationClosed") &&
				g_variant_is_of_type(params, G_VARIANT_TYPE("(uu)"))) {
			uint32_t id = 0, reason = 0;
			g_variant_get(params, "(uu)", &id, &reason);
			auto it = b->handles.find(id);
			if (it == b->handles.end())
				return;
			uint64_t h = it->second;
			b->handles.erase(it);
			b->ids.erase(h);
			b->to_main([h, reason](Main &m) {
				Callbacks c = m.take(h);
				if (c.closed)
					c.closed(reason);
			});
		}
	}

	/* What waited for the handle's id, now that it has one (or failed). */
	void run_after(uint64_t h) {
		auto it = after.find(h);
		if (it == after.end())
			return;
		std::vector<std::function<void()>> w = std::move(it->second);
		after.erase(it);
		for (auto &f : w)
			f();
	}

	void notify(uint64_t h, Note note) {
		if (in_flight.contains(h)) {
			after[h].push_back([this, h, note = std::move(note)]() mutable { notify(h, std::move(note)); });
			return;
		}
		if (conn == nullptr) {
			to_main([h, why = why](Main &m) {
				m.avail = Availability::No;
				m.unavailable_at = monotonic_ms();
				Callbacks c = m.take(h);
				if (c.sent)
					c.sent(false, why);
			});
			return;
		}
		uint32_t replaces = 0;
		if (auto it = ids.find(h); it != ids.end())
			replaces = it->second;
		GVariantBuilder actions;
		g_variant_builder_init(&actions, G_VARIANT_TYPE("as"));
		for (const auto &[key, label] : note.actions) {
			g_variant_builder_add(&actions, "s", key.c_str());
			g_variant_builder_add(&actions, "s", label.c_str());
		}
		GVariantBuilder hints;
		g_variant_builder_init(&hints, G_VARIANT_TYPE("a{sv}"));
		g_variant_builder_add(&hints, "{sv}", "urgency", g_variant_new_byte(note.urgency));
		GVariant *params = g_variant_new("(susssasa{sv}i)", note.app.c_str(), replaces,
				note.icon.c_str(), note.summary.c_str(), note.body.c_str(), &actions, &hints,
				note.expire_ms);
		in_flight[h] = true;
		struct Call {
			std::shared_ptr<Bus> bus;
			uint64_t h;
		};
		g_dbus_connection_call(conn, kName, kPath, kIface, "Notify", params, G_VARIANT_TYPE("(u)"),
				G_DBUS_CALL_FLAGS_NONE, kCallTimeoutMs, cancel,
				[](GObject *src, GAsyncResult *res, gpointer data) {
					std::unique_ptr<Call> call(static_cast<Call *>(data));
					GError *err = nullptr;
					GVariant *r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
					call->bus->notified(call->h, r, err);
				}, new Call{shared_from_this(), h});
	}

	void notified(uint64_t h, GVariant *r, GError *err) {
		in_flight.erase(h);
		if (r == nullptr) {
			std::string why = err ? err->message : "?";
			bool cancelled = err && g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED);
			if (err)
				g_error_free(err);
			if (cancelled)
				return;
			if (auto it = ids.find(h); it != ids.end()) {
				handles.erase(it->second);
				ids.erase(it);
			}
			to_main([h, why](Main &m) {
				m.avail = Availability::No;
				m.unavailable_at = monotonic_ms();
				Callbacks c = m.take(h);
				if (c.sent)
					c.sent(false, why);
			});
			/* (an update waiting: tried as new, and fails or not as it may) */
			run_after(h);
			return;
		}
		uint32_t id = 0;
		g_variant_get(r, "(u)", &id);
		g_variant_unref(r);
		if (auto it = ids.find(h); it != ids.end() && it->second != id)
			handles.erase(it->second);
		ids[h] = id;
		handles[id] = h;
		to_main([h](Main &m) {
			m.avail = Availability::Yes;
			auto c = m.callbacks.find(h);
			if (c != m.callbacks.end() && c->second.sent) {
				auto f = c->second.sent;
				f(true, "");
			}
		});
		run_after(h);
	}

	void close(uint64_t h) {
		if (in_flight.contains(h)) {
			after[h].push_back([this, h] { close(h); });
			return;
		}
		auto it = ids.find(h);
		if (conn == nullptr || it == ids.end())
			return;
		g_dbus_connection_call(conn, kName, kPath, kIface, "CloseNotification",
				g_variant_new("(u)", it->second), nullptr, G_DBUS_CALL_FLAGS_NONE, kCallTimeoutMs,
				cancel, nullptr, nullptr);
	}

	void capabilities(std::function<void(std::optional<std::vector<std::string>>)> done) {
		if (conn == nullptr) {
			to_main([done](Main &) { done(std::nullopt); });
			return;
		}
		struct Call {
			std::shared_ptr<Bus> bus;
			std::function<void(std::optional<std::vector<std::string>>)> done;
		};
		g_dbus_connection_call(conn, kName, kPath, kIface, "GetCapabilities", nullptr,
				G_VARIANT_TYPE("(as)"), G_DBUS_CALL_FLAGS_NONE, kCallTimeoutMs, cancel,
				[](GObject *src, GAsyncResult *res, gpointer data) {
					std::unique_ptr<Call> call(static_cast<Call *>(data));
					GError *err = nullptr;
					GVariant *r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
					std::optional<std::vector<std::string>> caps;
					if (r != nullptr) {
						caps.emplace();
						GVariantIter *it = nullptr;
						const char *s = nullptr;
						g_variant_get(r, "(as)", &it);
						while (g_variant_iter_next(it, "&s", &s))
							caps->push_back(s);
						g_variant_iter_free(it);
						g_variant_unref(r);
					} else {
						bool cancelled = err && g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED);
						g_error_free(err);
						if (cancelled)
							return;
					}
					call->bus->to_main([caps, done = call->done](Main &m) {
						m.caps = caps;
						done(caps);
					});
				}, new Call{shared_from_this(), std::move(done)});
	}

	/* The notifier's gone: nothing more heard (on the GLib thread). */
	void shut() {
		g_cancellable_cancel(cancel);
		if (conn != nullptr) {
			for (guint &s : subs)
				if (s != 0)
					g_dbus_connection_signal_unsubscribe(conn, s);
			g_object_unref(conn);
			conn = nullptr;
		}
		waiting.clear();
		after.clear();
	}
};

Notifier::Notifier(GLibThread &glib, std::shared_ptr<MainQueue> main)
	: glib_(glib), queue_(std::move(main)), main_(std::make_shared<Main>()),
	  bus_(std::make_shared<Bus>()) {
	bus_->main = main_;
	bus_->queue = queue_;
}

Notifier::~Notifier() {
	main_.reset();  /* (nothing comes back from here on) */
	std::latch done(1);
	glib_.post([b = bus_, &done] {
		b->shut();
		done.count_down();
	});
	done.wait();
}

uint64_t Notifier::send(Note note, Callbacks callbacks) {
	uint64_t h = note.replaces != 0 && main_->callbacks.contains(note.replaces) ? note.replaces
			: next_++;
	main_->callbacks[h] = std::move(callbacks);
	glib_.post([b = bus_, h, note = std::move(note)]() mutable {
		b->with_conn([b, h, note = std::move(note)]() mutable { b->notify(h, std::move(note)); });
	});
	if (!main_->asked_caps) {
		main_->asked_caps = true;
		capabilities([](std::optional<std::vector<std::string>>) {});
	}
	return h;
}

void Notifier::close(uint64_t handle) {
	glib_.post([b = bus_, handle] { b->close(handle); });
}

void Notifier::forget(uint64_t handle) {
	main_->callbacks.erase(handle);
}

void Notifier::capabilities(std::function<void(std::optional<std::vector<std::string>>)> done) {
	glib_.post([b = bus_, done = std::move(done)]() mutable {
		b->with_conn([b, done = std::move(done)]() mutable { b->capabilities(std::move(done)); });
	});
}

Notifier::Availability Notifier::available() const {
	if (main_->avail == Availability::No && monotonic_ms() - main_->unavailable_at > kRetryMs)
		return Availability::Unknown;
	return main_->avail;
}

std::optional<std::vector<std::string>> Notifier::last_capabilities() const {
	return main_->caps;
}

}  // namespace wb
