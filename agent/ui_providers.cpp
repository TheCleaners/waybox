/*
 * UI providers (ui_providers.hpp).
 */
#include "ui_providers.hpp"

#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <format>
#include <map>
#include <memory>

#include "compositor_link.hpp"
#include "mcp_agent.hpp"
#include "say.hpp"

namespace wb::agent {

namespace {

constexpr const char *kIface = "org.waybox.AgentUI1";
constexpr const char *kPath = "/org/waybox/AgentUI1";
constexpr const char *kRequest = "org.freedesktop.portal.Request";
constexpr const char *kRequestPrefix = "/org/waybox/AgentUI1/request/";
/* How long a closed request has to confirm (Response on it) before the
 * next provider is tried. */
constexpr guint kCloseWaitMs = 1000;

struct Prov {
	std::string id, name;
	std::vector<std::string> kinds;
	wb::GObjectPtr<GSocketConnection> sc;
	wb::GObjectPtr<GDBusConnection> conn;
	wb::GObjectPtr<GCancellable> cancel{g_cancellable_new()};
	std::function<bool()> usable;
	/* Its process, and whether the compositor holds its windows as agent
	 * UI (UiRequest): while anything of it is open (`open`). */
	pid_t pid = 0;
	unsigned open = 0;
	enum class Shown { Off, Asking, On } shown = Shown::Off;
	std::vector<std::function<void(bool, const std::string &)>> on_shown;
	guint response_sub = 0, card_sub = 0;
	gulong closed_handler = 0;
	~Prov() {
		g_cancellable_cancel(cancel.get());
		if (conn) {
			if (response_sub != 0)
				g_dbus_connection_signal_unsubscribe(conn.get(), response_sub);
			if (card_sub != 0)
				g_dbus_connection_signal_unsubscribe(conn.get(), card_sub);
			if (closed_handler != 0)
				g_signal_handler_disconnect(conn.get(), closed_handler);
			g_dbus_connection_close(conn.get(), nullptr, nullptr, nullptr);
		} else if (sc) {
			g_io_stream_close(G_IO_STREAM(sc.get()), nullptr, nullptr);
		}
	}
	bool renders(const std::string &kind) const {
		return conn && std::ranges::find(kinds, kind) != kinds.end() && (!usable || usable());
	}
};

enum class Phase { Calling, Waiting, Closing };

struct Req {
	UiPrompt p;
	McpClient::Done done;
	McpClient::Progress progress;
	std::vector<std::string> tried;
	std::string at, token, path;
	bool holding = false;  /* (one of `at`'s open things) */
	Phase phase = Phase::Calling;
	guint keepalive = 0, close_wait = 0;
	wb::GObjectPtr<GCancellable> cancel{g_cancellable_new()};
	~Req() {
		if (keepalive != 0)
			g_source_remove(keepalive);
		if (close_wait != 0)
			g_source_remove(close_wait);
		g_cancellable_cancel(cancel.get());
	}
};

struct Output {
	std::string provider, theirs;
	unsigned conn = 0;
};

struct State {
	Tunables t;
	std::map<std::string, std::unique_ptr<Prov>> provs;  /* (Id order: the routing's, until the user picks) */
	std::map<unsigned, std::unique_ptr<Req>> reqs;
	std::map<std::string, Output> outputs;  /* the hub's id → where it is */
	std::map<std::pair<unsigned, std::string>, std::string> progress_at;  /* (agent, id) → provider */
	/* A pick's cards, in Waybox's own window (ui_pick_card): the hub's
	 * handle → its id there ("" while it opens), and whom to tell. */
	struct Card {
		std::string theirs;
		std::function<void(std::string, std::string)> shown;
		std::function<void()> closed;
	};
	std::map<unsigned, Card> cards;
	unsigned next = 1, next_token = 1, next_output = 1, next_card = 1;
};

std::unique_ptr<State> g;

Prov *prov(const std::string &id);

/* --- Waybox's own window ------------------------------------------------ */

const std::string kBuiltin(kUiBuiltin);
const std::vector<std::string> kBuiltinKinds{"ask", "choose", "form", "output", "progress"};
std::vector<std::function<void(Prov *)>> builtin_waiting;

/* Its program: WAYBOX_AGENT_UI (tests: "" for none), else the installed
 * one; "" when there's none to run. */
std::string builtin_exec() {
	const char *env = g_getenv("WAYBOX_AGENT_UI");
	std::string path = env != nullptr ? env : WB_AGENT_UI;
	if (path.empty() || !g_file_test(path.c_str(), G_FILE_TEST_IS_EXECUTABLE))
		return {};
	return path;
}

bool builtin_renders(const std::string &kind) {
	return std::ranges::find(kBuiltinKinds, kind) != kBuiltinKinds.end() && !builtin_exec().empty();
}

/* Whoever waited for it: it's up (connected), or it couldn't start. */
void builtin_ready() {
	auto waiting = std::exchange(builtin_waiting, {});
	for (auto &then : waiting) {
		if (!g)
			return;
		Prov *p = prov(kBuiltin);
		then(p != nullptr && p->conn ? p : nullptr);
	}
}

void attach(const std::string &id, const std::string &name, pid_t pid, const std::vector<std::string> &kinds,
		wb::GObjectPtr<GSocketConnection> sc, std::function<bool()> usable);

/* `then` with it running (started now if need be), or null. */
void with_builtin(std::function<void(Prov *)> then) {
	if (Prov *p = prov(kBuiltin); p != nullptr && p->conn)
		return then(p);
	builtin_waiting.push_back(std::move(then));
	if (prov(kBuiltin) != nullptr)
		return;  /* (starting) */
	std::string exec = builtin_exec();
	int pair[2];
	if (exec.empty() || socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) != 0) {
		say("agent UI: Waybox's window can't be started ({})", exec.empty() ? "not installed" : g_strerror(errno));
		return builtin_ready();
	}
	char *argv[] = {exec.data(), nullptr};
	GPid pid = 0;
	wb::GErrorPtr err;
	if (!g_spawn_async_with_fds(nullptr, argv, nullptr, G_SPAWN_DO_NOT_REAP_CHILD, nullptr, nullptr, &pid,
			pair[1], -1, -1, wb::out_ptr(err))) {
		say("agent UI: Waybox's window couldn't be started: {}", err->message);
		close(pair[0]);
		close(pair[1]);
		return builtin_ready();
	}
	close(pair[1]);
	g_child_watch_add(pid, [](GPid pid, gint, gpointer) { g_spawn_close_pid(pid); }, nullptr);
	wb::GObjectPtr<GSocket> sock(g_socket_new_from_fd(pair[0], wb::out_ptr(err)));
	if (!sock) {
		close(pair[0]);
		say("agent UI: Waybox's window: no socket: {}", err->message);
		return builtin_ready();
	}
	say("agent UI: Waybox's window started (pid {})", static_cast<long>(pid));
	attach(kBuiltin, "Waybox", pid, kBuiltinKinds,
			wb::GObjectPtr<GSocketConnection>(g_socket_connection_factory_create_connection(sock.get())), nullptr);
}

/* The next provider for `kind` not tried yet: the user's (in Id order),
 * then Waybox's window; null when none is left. */
void next_provider(const std::string &kind, const std::vector<std::string> &tried, std::function<void(Prov *)> then) {
	std::vector<std::string> ids;
	for (auto &[id, one] : g->provs)
		if (id != kBuiltin && one->renders(kind))
			ids.push_back(id);
	if (builtin_renders(kind))
		ids.emplace_back(kBuiltin);
	/* (the user's choice first: [Agent UI]) */
	for (const std::string &id : ui_choice().order(kind, ids)) {
		if (std::ranges::find(tried, id) != tried.end())
			continue;
		if (id == kBuiltin)
			return with_builtin(std::move(then));
		return then(prov(id));
	}
	then(nullptr);
}

/* A try of a request, for callbacks: stale once the request moved on. */
struct Ref {
	unsigned handle;
	std::string token;
};

Req *current(const Ref &r) {
	if (!g)
		return nullptr;
	auto it = g->reqs.find(r.handle);
	return it != g->reqs.end() && it->second->token == r.token ? it->second.get() : nullptr;
}

json::Object text_result(const std::string &text, json::Object structured) {
	return json::Object{{"content", json::Array{json::Object{{"type", "text"}, {"text", text}}}},
			{"structuredContent", std::move(structured)}};
}

json::Object error(const std::string &message, bool not_sent = false) {
	json::Object e{{"code", -32603.0}, {"message", message}};
	if (not_sent)
		e["not_sent"] = true;
	return e;
}

guint ui_timeout_ms() {
	return static_cast<guint>(std::max<long long>(g->t.ui_timeout.count(), 1));
}

Prov *prov(const std::string &id);

/* Something of `p` opens: the compositor told first (UiRequest), so its
 * window, whenever it maps, is agent UI; `then` once it took it (or
 * not: then nothing is sent). */
void hold(Prov *p, std::function<void(bool, const std::string &)> then) {
	++p->open;
	if (p->shown == Prov::Shown::On)
		return then(true, {});
	p->on_shown.push_back(std::move(then));
	if (p->shown == Prov::Shown::Asking)
		return;
	p->shown = Prov::Shown::Asking;
	std::string id = p->id;
	compositor_ui_request(id, static_cast<uint32_t>(p->pid), true,
			static_cast<uint32_t>(g->t.input_pause.count()), [id](bool ok, std::string why) {
		Prov *p = g ? prov(id) : nullptr;
		if (p == nullptr)
			return;
		if (!ok)
			say("agent UI: {}: the compositor didn't take its process ({}): nothing sent to it", id, why);
		p->shown = ok ? Prov::Shown::On : Prov::Shown::Off;
		if (ok && p->open == 0) {  /* (all of it ended meanwhile) */
			p->shown = Prov::Shown::Off;
			compositor_ui_request(id, static_cast<uint32_t>(p->pid), false, 0, [](bool, std::string) {});
		}
		for (auto &f : std::exchange(p->on_shown, {}))
			f(ok, why);
	});
}

/* One of its open things ended: none left, the compositor told. */
void release(Prov *p) {
	if (p == nullptr || p->open == 0)
		return;
	if (--p->open == 0 && p->shown == Prov::Shown::On) {
		p->shown = Prov::Shown::Off;
		compositor_ui_request(p->id, static_cast<uint32_t>(p->pid), false, 0, [](bool, std::string) {});
	}
}

void leave(Req &r) {
	if (r.holding) {
		r.holding = false;
		release(prov(r.at));
	}
}

void finish(unsigned handle, bool ok, json::Object body) {
	auto it = g->reqs.find(handle);
	if (it == g->reqs.end())
		return;
	auto r = std::move(it->second);
	g->reqs.erase(it);
	leave(*r);
	r->done(ok, body);
}

void try_next(unsigned handle);
void send_prompt(unsigned handle);

void close_request(Prov *p, const std::string &path) {
	if (p != nullptr && p->conn)
		g_dbus_connection_call(p->conn.get(), nullptr, path.c_str(), kRequest, "Close", nullptr, nullptr,
				G_DBUS_CALL_FLAGS_NONE, static_cast<int>(kCloseWaitMs), nullptr, nullptr, nullptr);
}

Prov *prov(const std::string &id) {
	auto it = g->provs.find(id);
	return it != g->provs.end() ? it->second.get() : nullptr;
}

/* Closed and confirmed (or its provider gone): the next one. */
void after_close(unsigned handle) {
	Req &r = *g->reqs.at(handle);
	if (r.close_wait != 0) {
		g_source_remove(r.close_wait);
		r.close_wait = 0;
	}
	leave(r);
	r.at.clear();
	r.token.clear();
	try_next(handle);
}

/* The provider failed or didn't answer: its request closed, confirmed,
 * before another provider shows the same. */
void close_then_next(unsigned handle) {
	Req &r = *g->reqs.at(handle);
	r.phase = Phase::Closing;
	close_request(prov(r.at), r.path);
	r.close_wait = g_timeout_add_full(G_PRIORITY_DEFAULT, kCloseWaitMs, [](gpointer d) -> gboolean {
		Req *r = current(*static_cast<Ref *>(d));
		if (r == nullptr)
			return G_SOURCE_REMOVE;
		unsigned h = static_cast<Ref *>(d)->handle;
		r->close_wait = 0;
		if (r->p.secret) {
			/* (a second prompt would collect the same answer) */
			say("agent UI: {} didn't close its {} prompt: not asked elsewhere", r->at, r->p.kind);
			finish(h, false, error(std::format("the UI provider ({}) didn't answer, nor close its prompt: "
					"not asked again elsewhere", r->at)));
			return G_SOURCE_REMOVE;
		}
		after_close(h);
		return G_SOURCE_REMOVE;
	}, new Ref{handle, r.token}, [](gpointer d) { delete static_cast<Ref *>(d); });
}

void on_reply(GObject *src, GAsyncResult *res, gpointer d) {
	std::unique_ptr<Ref> ref(static_cast<Ref *>(d));
	wb::GErrorPtr err;
	wb::GVariantPtr v{g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, wb::out_ptr(err))};
	if (g_error_matches(err.get(), G_IO_ERROR, G_IO_ERROR_CANCELLED))
		return;
	Req *r = current(*ref);
	if (r == nullptr || r->phase != Phase::Calling)
		return;  /* (answered meanwhile, or moved on) */
	unsigned h = ref->handle;
	if (!v) {
		g_dbus_error_strip_remote_error(err.get());
		say("agent UI: {}: {} failed ({}): the next provider", r->at, r->p.method, err->message);
		if (g_error_matches(err.get(), G_IO_ERROR, G_IO_ERROR_TIMED_OUT))
			close_then_next(h);  /* (it may show it yet) */
		else {
			leave(*r);
			r->at.clear();
			try_next(h);
		}
		return;
	}
	const char *path = nullptr;
	g_variant_get(v.get(), "(&o)", &path);
	if (r->path != path) {
		say("agent UI: {}: {} answered {}, not {}: the next provider", r->at, r->p.method, path, r->path);
		close_request(prov(r->at), path);
		close_then_next(h);
		return;
	}
	r->phase = Phase::Waiting;
}

void try_next(unsigned handle) {
	Req &req = *g->reqs.at(handle);
	next_provider(req.p.kind, req.tried, [handle](Prov *p) {
	auto it = g ? g->reqs.find(handle) : decltype(g->reqs)::iterator{};
	if (!g || it == g->reqs.end())
		return;  /* (ended while Waybox's window started) */
	Req &r = *it->second;
	if (p == nullptr) {
		if (r.tried.empty())
			return finish(handle, false, error(std::format("no UI provider renders {} here yet", r.p.kind), true));
		std::string tried;
		for (const std::string &t : r.tried)
			tried += (tried.empty() ? "" : ", ") + t;
		return finish(handle, false, error(std::format("no UI provider answered (tried {})", tried)));
	}
	r.tried.push_back(p->id);
	r.at = p->id;
	r.phase = Phase::Calling;
	r.token = std::format("wb{}", g->next_token++);
	r.path = kRequestPrefix + r.token;
	g_cancellable_cancel(r.cancel.get());
	r.cancel.reset(g_cancellable_new());
	r.holding = true;
	hold(p, [ref = Ref{handle, r.token}](bool ok, const std::string &) {
		Req *r = current(ref);
		if (r == nullptr)
			return;
		if (!ok) {  /* (its windows not held as agent UI: not sent to it) */
			leave(*r);
			r->at.clear();
			return try_next(ref.handle);
		}
		send_prompt(ref.handle);
	});
	});
}

void send_prompt(unsigned handle) {
	Req &r = *g->reqs.at(handle);
	Prov *p = prov(r.at);
	GVariantBuilder o;
	g_variant_builder_init(&o, G_VARIANT_TYPE("a{sv}"));
	g_variant_builder_add(&o, "{sv}", "from", g_variant_new_string(ui_from_text(r.p.from).c_str()));
	if (!r.p.flow.empty())
		g_variant_builder_add(&o, "{sv}", "flow", g_variant_new_string(r.p.flow.c_str()));
	g_variant_builder_add(&o, "{sv}", "handle_token", g_variant_new_string(r.token.c_str()));
	if (r.p.options)
		r.p.options(&o);
	std::vector<GVariant *> args = r.p.args ? r.p.args() : std::vector<GVariant *>{};
	args.push_back(g_variant_builder_end(&o));
	g_dbus_connection_call(p->conn.get(), nullptr, kPath, kIface, r.p.method.c_str(),
			g_variant_new_tuple(args.data(), args.size()), G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE,
			static_cast<int>(ui_timeout_ms()), r.cancel.get(), on_reply, new Ref{handle, r.token});
}

void on_response(GDBusConnection *, const char *, const char *path, const char *, const char *,
		GVariant *params, gpointer d) {
	const std::string &id = *static_cast<std::string *>(d);
	if (!g || !g_variant_is_of_type(params, G_VARIANT_TYPE("(ua{sv})")))
		return;
	unsigned handle = 0;
	for (auto &[h, r] : g->reqs)
		if (r->at == id && r->path == path) {
			handle = h;
			break;
		}
	uint32_t code = 0;
	GVariant *raw = nullptr;
	g_variant_get(params, "(u@a{sv})", &code, &raw);
	wb::GVariantPtr results{raw};
	if (handle == 0) {
		if (code == 0)
			say("agent UI: {}: an answer on {} after it closed: discarded", id, path);
		return;
	}
	Req &r = *g->reqs.at(handle);
	if (r.phase == Phase::Closing) {
		if (code == 0)
			say("agent UI: {}: an answer on {} after it closed: discarded", id, path);
		return after_close(handle);
	}
	if (code == 0)
		return finish(handle, true, r.p.answer(results.get()));
	if (code == 1)
		return finish(handle, true, text_result("The user cancelled.", json::Object{{"cancelled", true}}));
	finish(handle, true, text_result("It was closed without an answer.", json::Object{{"closed", true}}));
}

/* A provider gone: what it held tries the next (nothing to close). */
void gone(const std::string &id, const char *why) {
	auto it = g->provs.find(id);
	if (it == g->provs.end())
		return;
	say("agent UI: {}: {}", id, why);
	auto p = std::move(it->second);
	g->provs.erase(it);
	/* What waited for the compositor to take its process: not sent. */
	for (auto &f : std::exchange(p->on_shown, {})) {
		f(false, "its provider went away");
		if (!g)
			return;
	}
	std::vector<unsigned> held;
	for (auto &[h, r] : g->reqs)
		if (r->at == id)
			held.push_back(h);
	for (unsigned h : held) {
		Req &r = *g->reqs.at(h);
		g_cancellable_cancel(r.cancel.get());
		after_close(h);
	}
	std::erase_if(g->outputs, [&](const auto &o) { return o.second.provider == id; });
	std::erase_if(g->progress_at, [&](const auto &o) { return o.second == id; });
	if (id == kBuiltin) {  /* (its cards gone with it: their picks end) */
		auto cards = std::exchange(g->cards, {});
		for (auto &[h, c] : cards) {
			if (!g)
				return;
			if (c.theirs.empty())
				c.shown({}, "Waybox's window went away");
			else
				c.closed();
		}
	}
}

/* A plain call (outputs, progress): answered within UiTimeout; or, its
 * provider dropped meanwhile, with G_IO_ERROR_CANCELLED (what it held of
 * the provider went with it). */
void plain_call(Prov *p, const char *method, GVariant *params, const GVariantType *reply,
		std::function<void(GVariant *, GError *)> then) {
	auto *f = new std::function<void(GVariant *, GError *)>(std::move(then));
	g_dbus_connection_call(p->conn.get(), nullptr, kPath, kIface, method, params, reply,
			G_DBUS_CALL_FLAGS_NONE, static_cast<int>(ui_timeout_ms()), p->cancel.get(),
			[](GObject *src, GAsyncResult *res, gpointer d) {
		std::unique_ptr<std::function<void(GVariant *, GError *)>> f(
				static_cast<std::function<void(GVariant *, GError *)> *>(d));
		wb::GErrorPtr err;
		wb::GVariantPtr v{g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, wb::out_ptr(err))};
		if (!g)
			return;  /* (the hub is ending) */
		if (err)
			g_dbus_error_strip_remote_error(err.get());
		(*f)(v.get(), err.get());
	}, f);
}

bool dropped(const GError *err) {
	return g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED);
}

struct OpenTry {
	std::string title, from, flow;
	unsigned conn = 0;
	McpClient::Done done;
	std::vector<std::string> tried;
};

void open_next(std::shared_ptr<OpenTry> o) {
	next_provider("output", o->tried, [o](Prov *p) {
	if (!g)
		return;
	if (p == nullptr) {
		o->done(false, o->tried.empty() ? error("no UI provider renders output here yet", true)
				: error("no UI provider opened the output"));
		return;
	}
	o->tried.push_back(p->id);
	GVariantBuilder b;
	g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
	g_variant_builder_add(&b, "{sv}", "from", g_variant_new_string(ui_from_text(o->from).c_str()));
	if (!o->flow.empty())
		g_variant_builder_add(&b, "{sv}", "flow", g_variant_new_string(o->flow.c_str()));
	std::string pid = p->id;
	std::shared_ptr<GVariant> params(g_variant_ref_sink(g_variant_new("(sa{sv})", o->title.c_str(), &b)),
			g_variant_unref);
	hold(p, [o, pid, params](bool ok, const std::string &) {
		Prov *p = prov(pid);
		if (!ok || p == nullptr) {
			release(p);
			return open_next(o);
		}
		plain_call(p, "OpenOutput", params.get(), G_VARIANT_TYPE("(s)"), [o, pid](GVariant *v, GError *err) {
		if (v == nullptr) {
			say("agent UI: {}: OpenOutput failed ({}): the next provider", pid, err ? err->message : "?");
			if (!dropped(err))
				release(prov(pid));
			return open_next(o);
		}
		const char *theirs = nullptr;
		g_variant_get(v, "(&s)", &theirs);
		std::string id = std::format("o{}", g->next_output++);
		g->outputs[id] = Output{pid, theirs, o->conn};  /* (holding its provider till closed) */
		o->done(true, text_result("Output opened: " + id, json::Object{{"id", id}}));
		});
	});
	});
}

/* An agent's own output, or nothing (another's isn't found). */
const Output *output_of(const std::string &id, unsigned conn) {
	auto it = g->outputs.find(id);
	return it != g->outputs.end() && it->second.conn == conn && prov(it->second.provider) != nullptr
			? &it->second : nullptr;
}

void on_connected(GObject *, GAsyncResult *res, gpointer d) {
	std::unique_ptr<std::string> id(static_cast<std::string *>(d));
	wb::GErrorPtr err;
	wb::GObjectPtr<GDBusConnection> conn(g_dbus_connection_new_finish(res, wb::out_ptr(err)));
	if (g_error_matches(err.get(), G_IO_ERROR, G_IO_ERROR_CANCELLED) || !g)
		return;
	Prov *p = prov(*id);
	if (p == nullptr)
		return;
	if (!conn) {
		say("agent UI: {}: no D-Bus on its socket ({})", *id, err ? err->message : "?");
		gone(*id, "gone");
		if (*id == kBuiltin)
			builtin_ready();
		return;
	}
	g_dbus_connection_set_exit_on_close(conn.get(), FALSE);
	p->conn = std::move(conn);
	p->response_sub = g_dbus_connection_signal_subscribe(p->conn.get(), nullptr, kRequest, "Response",
			nullptr, nullptr, G_DBUS_SIGNAL_FLAGS_NONE, on_response, new std::string(*id),
			[](gpointer d) { delete static_cast<std::string *>(d); });
	p->closed_handler = g_signal_connect_data(p->conn.get(), "closed",
			G_CALLBACK(+[](GDBusConnection *, gboolean, GError *, gpointer d) {
				if (g)
					gone(*static_cast<std::string *>(d), "gone");
			}), new std::string(*id), [](gpointer d, GClosure *) { delete static_cast<std::string *>(d); },
			G_CONNECT_DEFAULT);
	if (*id == kBuiltin)  /* (the user closed a pick's card) */
		p->card_sub = g_dbus_connection_signal_subscribe(p->conn.get(), nullptr, kIface, "PickCardClosed",
				kPath, nullptr, G_DBUS_SIGNAL_FLAGS_NONE, [](GDBusConnection *, const char *, const char *,
						const char *, const char *, GVariant *params, gpointer) {
			if (!g || !g_variant_is_of_type(params, G_VARIANT_TYPE("(s)")))
				return;
			const char *theirs = nullptr;
			g_variant_get(params, "(&s)", &theirs);
			for (auto it = g->cards.begin(); it != g->cards.end(); ++it)
				if (it->second.theirs == theirs) {
					auto closed = std::move(it->second.closed);
					g->cards.erase(it);
					release(prov(kBuiltin));
					return closed();
				}
		}, nullptr, nullptr);
	std::string kinds;
	for (const std::string &k : p->kinds)
		kinds += (kinds.empty() ? "" : ", ") + k;
	say("agent UI: {} renders {}", *id, kinds);
	if (*id == kBuiltin)
		builtin_ready();
}

}  // namespace

std::string ui_from_text(const std::string &from) {
	return from.empty() ? "an assistant" : "an assistant calling itself “" + display_name(from) + "”";
}

guint ui_keepalive_ms(const Tunables &t) {
	return static_cast<guint>(std::clamp<long long>(t.call_timeout.count() / 3, 50, 10000));
}

void ui_providers_start(const Tunables &t) {
	if (!g)
		g = std::make_unique<State>();
	g->t = t;
}

void ui_providers_stop() {
	if (!g)
		return;
	builtin_waiting.clear();
	g->cards.clear();
	auto reqs = std::exchange(g->reqs, {});
	for (auto &[h, r] : reqs) {
		close_request(prov(r->at), r->path);
		r->done(false, json::Object{{"code", -32603.0}, {"message", "the hub is ending"}, {"lost", true}});
	}
	g.reset();
}

void ui_providers_attach(const std::string &id, const std::string &name, pid_t pid,
		const std::vector<std::string> &kinds, wb::GObjectPtr<GSocketConnection> sc,
		std::function<bool()> usable) {
	if (!g)
		g = std::make_unique<State>();  /* (registered before the hub's tunables: the defaults) */
	if (id == kBuiltin)
		return;  /* (refused at registration) */
	attach(id, name, pid, kinds, std::move(sc), std::move(usable));
}

namespace {

void attach(const std::string &id, const std::string &name, pid_t pid, const std::vector<std::string> &kinds,
		wb::GObjectPtr<GSocketConnection> sc, std::function<bool()> usable) {
	gone(id, "replaced");
	auto p = std::make_unique<Prov>();
	p->id = id;
	p->name = name;
	p->kinds = kinds;
	p->sc = std::move(sc);
	p->usable = std::move(usable);
	p->pid = pid;
	/* Peer-to-peer, the hub the server side of its authentication: the
	 * peer is the one that registered on this socket (checked then), so
	 * anonymous is enough (and works where credentials don't pass). */
	wb::GCharPtr guid(g_dbus_generate_guid());
	g_dbus_connection_new(G_IO_STREAM(p->sc.get()), guid.get(),
			static_cast<GDBusConnectionFlags>(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_SERVER |
					G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_ALLOW_ANONYMOUS),
			nullptr, p->cancel.get(), on_connected, new std::string(id));
	g->provs[id] = std::move(p);
}

}  // namespace

bool ui_providers_connected(const std::string &id) {
	return g && g->provs.contains(id);
}

void ui_providers_drop(const std::string &id) {
	if (g)
		gone(id, "dropped");
}

namespace {
UiChoice &choice_store() {
	static UiChoice c;  /* (the settings', kept whether or not agent UI runs) */
	return c;
}
}  // namespace

void ui_set_choice(UiChoice c) {
	choice_store() = std::move(c);
}

const UiChoice &ui_choice() {
	return choice_store();
}

bool ui_providers_render(const std::string &kind) {
	auto renders = [&kind](const auto &e) { return e.second->renders(kind); };
	return (g && std::ranges::any_of(g->provs, renders)) || builtin_renders(kind);
}

unsigned ui_prompt(UiPrompt p, McpClient::Done done, McpClient::Progress progress) {
	if (!g) {
		done(false, error("agent UI isn't running", true));
		return 0;
	}
	unsigned handle = g->next++;
	auto r = std::make_unique<Req>();
	r->p = std::move(p);
	r->done = std::move(done);
	r->progress = std::move(progress);
	/* Waiting (on a provider, then on the user): said, so the call isn't
	 * taken for stuck; CallDeadline still ends it. */
	r->keepalive = g_timeout_add(ui_keepalive_ms(g->t), [](gpointer d) -> gboolean {
		auto it = g ? g->reqs.find(GPOINTER_TO_UINT(d)) : decltype(g->reqs)::iterator{};
		if (!g || it == g->reqs.end())
			return G_SOURCE_REMOVE;
		if (it->second->progress)
			it->second->progress(0, json::Value(), "waiting for the user's answer");
		return G_SOURCE_CONTINUE;
	}, GUINT_TO_POINTER(handle));
	g->reqs[handle] = std::move(r);
	try_next(handle);
	return g && g->reqs.contains(handle) ? handle : 0;
}

void ui_prompt_cancel(unsigned handle) {
	if (!g)
		return;
	auto it = g->reqs.find(handle);
	if (it == g->reqs.end())
		return;
	close_request(prov(it->second->at), it->second->path);
	finish(handle, false, json::Object{{"code", -32800.0}, {"message", "cancelled"}});
}

void ui_output_open(const std::string &title, const std::string &from, const std::string &flow,
		unsigned conn, McpClient::Done done) {
	if (!g)
		return done(false, error("agent UI isn't running", true));
	auto o = std::make_shared<OpenTry>();
	o->title = title;
	o->from = from;
	o->flow = flow;
	o->conn = conn;
	o->done = std::move(done);
	open_next(std::move(o));
}

void ui_output_append(const std::string &id, const std::string &text, unsigned conn, McpClient::Done done) {
	const Output *o = g ? output_of(id, conn) : nullptr;
	if (o == nullptr)
		return done(false, json::Object{{"code", -32602.0}, {"message", "no open output " + id + " of yours"}});
	plain_call(prov(o->provider), "Append", g_variant_new("(ss)", o->theirs.c_str(), text.c_str()), nullptr,
			[done](GVariant *v, GError *err) {
		if (v == nullptr)
			return done(false, error(std::format("the output's provider failed: {}", err ? err->message : "?")));
		done(true, text_result("Added.", json::Object{{"added", true}}));
	});
}

void ui_output_close(const std::string &id, unsigned conn, McpClient::Done done) {
	const Output *o = g ? output_of(id, conn) : nullptr;
	if (o == nullptr)
		return done(false, json::Object{{"code", -32602.0}, {"message", "no open output " + id + " of yours"}});
	Output was = *o;
	g->outputs.erase(id);
	release(prov(was.provider));
	plain_call(prov(was.provider), "CloseOutput", g_variant_new("(s)", was.theirs.c_str()), nullptr,
			[done](GVariant *v, GError *err) {
		if (v == nullptr)
			return done(false, error(std::format("the output's provider failed: {}", err ? err->message : "?")));
		done(true, text_result("Closed: it stays for the user to read.", json::Object{{"closed", true}}));
	});
}

void ui_progress(const std::string &id, double fraction, const std::string &text, unsigned conn,
		McpClient::Done done) {
	if (!g)
		return done(false, error("agent UI isn't running", true));
	auto send = [fraction, text, done](const std::string &at, const std::string &theirs) {
		plain_call(prov(at), "Progress", g_variant_new("(sds)", theirs.c_str(), fraction, text.c_str()), nullptr,
				[done](GVariant *v, GError *err) {
			if (v == nullptr)
				return done(false, error(std::format("the progress provider failed: {}", err ? err->message : "?")));
			done(true, text_result("Shown.", json::Object{{"shown", true}}));
		});
	};
	/* An output's own (its provider renders progress), else the agent's id
	 * on the provider it went to first, else the next that renders it. */
	if (const Output *o = output_of(id, conn); o != nullptr && prov(o->provider)->renders("progress"))
		return send(o->provider, o->theirs);
	auto key = std::make_pair(conn, id);
	auto then = [key, fraction, send, done](Prov *p) {
		if (!g)
			return;
		if (p == nullptr)
			return done(false, error("no UI provider renders progress here yet", true));
		std::string at = p->id;
		std::string theirs = std::format("{}/{}", key.first, key.second);  /* (an agent's ids, apart from another's) */
		auto was = g->progress_at.find(key);
		std::string before = was != g->progress_at.end() ? was->second : std::string();
		if (fraction >= 1) {
			g->progress_at.erase(key);
		} else if (before != at) {
			g->progress_at[key] = at;
			hold(prov(at), [](bool, const std::string &) {});  /* (shown till it ends) */
		}
		if (!before.empty() && (fraction >= 1 || before != at))
			release(prov(before));
		send(at, theirs);
	};
	if (auto it = g->progress_at.find(key); it != g->progress_at.end() && prov(it->second) &&
			prov(it->second)->renders("progress"))
		return then(prov(it->second));
	next_provider("progress", {}, then);
}

unsigned ui_pick_card(const std::string &prompt, bool save, const std::string &from,
		std::function<void(std::string parent_window, std::string why)> shown, std::function<void()> closed) {
	if (!g) {
		shown({}, "the hub's UI isn't started");
		return 0;
	}
	unsigned h = g->next_card++;
	g->cards[h] = State::Card{{}, std::move(shown), std::move(closed)};
	/* (failed before it showed: forgotten, its waiter told) */
	auto fail = [h](const std::string &why) {
		auto it = g->cards.find(h);
		if (it == g->cards.end())
			return;
		auto told = std::move(it->second.shown);
		g->cards.erase(it);
		told({}, why);
	};
	with_builtin([h, prompt, save, from, fail](Prov *p) {
		if (!g || !g->cards.contains(h))
			return;  /* (closed while it started) */
		if (p == nullptr)
			return fail("Waybox's window can't be started");
		hold(p, [h, prompt, save, from, fail](bool ok, const std::string &why) {
			Prov *p = g ? prov(kBuiltin) : nullptr;
			if (!g || !g->cards.contains(h)) {
				release(p);
				return;
			}
			if (!ok || p == nullptr) {
				release(p);
				return fail(std::format("the compositor didn't take Waybox's window ({})", why));
			}
			GVariantBuilder o;
			g_variant_builder_init(&o, G_VARIANT_TYPE("a{sv}"));
			g_variant_builder_add(&o, "{sv}", "from", g_variant_new_string(ui_from_text(from).c_str()));
			g_variant_builder_add(&o, "{sv}", "save", g_variant_new_boolean(save));
			plain_call(p, "OpenPickCard", g_variant_new("(sa{sv})", prompt.c_str(), &o), G_VARIANT_TYPE("(ss)"),
					[h, fail](GVariant *v, GError *err) {
				if (dropped(err))
					return;  /* (gone() ended the card) */
				Prov *p = prov(kBuiltin);
				auto it = g->cards.find(h);
				const char *theirs = nullptr, *parent = nullptr;
				if (v != nullptr)
					g_variant_get(v, "(&s&s)", &theirs, &parent);
				if (it == g->cards.end()) {  /* (closed meanwhile: so is it) */
					if (v != nullptr && p != nullptr)
						plain_call(p, "ClosePickCard", g_variant_new("(s)", theirs), nullptr,
								[](GVariant *, GError *) {});
					release(p);
					return;
				}
				if (v == nullptr || *theirs == '\0') {
					release(p);
					return fail(std::format("Waybox's window didn't show the card ({})",
							err != nullptr ? err->message : "no id"));
				}
				it->second.theirs = theirs;
				auto told = it->second.shown;
				told(parent, {});
			});
		});
	});
	return g && g->cards.contains(h) ? h : 0;
}

void ui_pick_card_close(unsigned handle) {
	if (!g)
		return;
	auto it = g->cards.find(handle);
	if (it == g->cards.end())
		return;
	std::string theirs = std::move(it->second.theirs);
	g->cards.erase(it);
	if (theirs.empty())
		return;  /* (still opening: closed as it answers, and let go then) */
	if (Prov *p = prov(kBuiltin)) {
		plain_call(p, "ClosePickCard", g_variant_new("(s)", theirs.c_str()), nullptr, [](GVariant *, GError *) {});
		release(p);
	}
}

void ui_providers_agent_left(unsigned conn) {
	if (!g)
		return;
	for (auto it = g->outputs.begin(); it != g->outputs.end();) {
		if (it->second.conn != conn) {
			++it;
			continue;
		}
		if (Prov *p = prov(it->second.provider)) {
			plain_call(p, "CloseOutput", g_variant_new("(s)", it->second.theirs.c_str()), nullptr,
					[](GVariant *, GError *) {});
			release(p);
		}
		it = g->outputs.erase(it);
	}
	for (auto it = g->progress_at.begin(); it != g->progress_at.end();) {
		if (it->first.first != conn) {
			++it;
			continue;
		}
		if (Prov *p = prov(it->second)) {
			std::string theirs = std::format("{}/{}", conn, it->first.second);
			plain_call(p, "Progress", g_variant_new("(sds)", theirs.c_str(), 1.0, ""), nullptr,
					[](GVariant *, GError *) {});
			release(p);
		}
		it = g->progress_at.erase(it);
	}
}

}  // namespace wb::agent
