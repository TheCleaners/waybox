/*
 * The hub's providers (providers.hpp).
 */
#include "say.hpp"
#include "waybox/glib_ptr.hpp"
#include "providers.hpp"

#include <gio/gio.h>
#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <deque>
#include <format>
#include <map>
#include <memory>
#include <unordered_map>
#include <unordered_set>

#include "json_schema.hpp"
#include "mcp_agent.hpp"
#include "waybox/unique_fd.hpp"
#include "peer.hpp"
#include "provider_store.hpp"
#include "save_retry.hpp"
#include "ui_providers.hpp"
#include "ui_tools.hpp"

namespace wb::agent {

namespace {

/* How long a provider has to answer server/discover before the older era
 * is tried (as MCP recommends: "a moment"). */
constexpr guint kDiscoverWaitMs = 2000;
constexpr gsize kReadChunk = 64 * 1024;
/* An activated provider that ends is started again, a growing delay
 * apart, at most this many times a minute. */
constexpr int kRestarts = 3;
constexpr guint kRestartDelayMs = 1000;

struct Provider {
	std::string id;
	Manifest manifest;
	std::string digest;  /* (its manifest's: an external one's approval) */
	bool compositor = false;
	wb::GObjectPtr<GSocketConnection> sc;
	wb::GObjectPtr<GCancellable> cancel{g_cancellable_new()};
	std::unique_ptr<McpClient> client;
	std::string buf;
	std::deque<std::shared_ptr<std::string>> outq;
	bool writing = false;
	guint discover_wait = 0;
	size_t max_frame = 0;
	std::vector<OfferedTool> offered;
	/* Its tools' definitions as listed when their digest was found to be
	 * the one the user approved (pinned): what agents get, never a later
	 * list's. Empty until then. */
	json::Array approved_tools;
	std::unordered_map<unsigned, std::string> calls;  /* handle → the client's call id */
	/* An activated one's process. */
	GPid pid = 0;
	guint child_watch = 0;
	/* A sandboxed app's, through the Agent portal: its connection's number
	 * (0: not one), and whether the user may be shown its tools unasked. */
	unsigned adopted = 0;
	std::function<bool(bool approved)> may_review;
	~Provider() {
		if (discover_wait != 0)
			g_source_remove(discover_wait);
		if (child_watch != 0)
			g_source_remove(child_watch);
		g_cancellable_cancel(cancel.get());
		if (sc)
			g_io_stream_close(G_IO_STREAM(sc.get()), nullptr, nullptr);
		if (pid > 0) {
			/* (the hub's own child, not yet reaped: its pid is still its) */
			kill(pid, SIGTERM);
			g_child_watch_add(pid, [](GPid pid, gint, gpointer) { g_spawn_close_pid(pid); }, nullptr);
		}
	}
};
using Weak = std::weak_ptr<Provider>;

/* An external provider the hub knows of: its manifest, what the user said,
 * and its restarts. */
struct Known {
	ManifestFile file;
	Approvals::State state = Approvals::State::Pending;
	std::deque<std::chrono::steady_clock::time_point> restarts;
	guint restart = 0;
	bool tools_changed = false;  /* (its approval withdrawn for it: the card says so) */
	std::string bad_list;        /* (why its tool list can't be taken, till it lists a good one) */
	bool opening = false;        /* (a hosted one: OpenProvider under way) */
	/* Its pinned languages (the user's now, for one not yet approved), and
	 * those it has translations in that the user reads now but that
	 * weren't pinned: shown untranslated, until reviewed. */
	std::vector<std::string> languages, new_languages;
};

/* A program on the registration socket, before its handshake. */
struct Registering {
	unsigned id = 0;
	wb::GObjectPtr<GSocketConnection> sc;
	wb::GObjectPtr<GCancellable> cancel{g_cancellable_new()};
	std::string buf;
	pid_t pid = 0;
	guint deadline = 0;
	~Registering() {
		if (deadline != 0)
			g_source_remove(deadline);
		g_cancellable_cancel(cancel.get());
	}
};

bool save_approvals(std::string *error);

struct State {
	std::string hub_version, state_dir;
	Tunables t;
	Approvals approvals;
	/* (a write that failed: tried again until it's done; a refusal must
	 * not be undone by a restart reading the old file) */
	SaveRetry approvals_saved{save_approvals};
	std::map<std::string, Known> known;  /* by id */
	std::map<std::string, std::shared_ptr<Provider>> running;  /* by id: the compositor's too */
	bool started = false;
	/* Registering providers: the socket, those still owing their
	 * handshake, and those that registered while pending (held, nothing
	 * offered, until the user approves them). */
	wb::GObjectPtr<GSocketService> service;
	std::unordered_map<unsigned, std::unique_ptr<Registering>> registering;
	std::map<std::string, wb::GObjectPtr<GSocketConnection>> held;
	unsigned next_registering = 1;
	unsigned next_adopted = 1;
	/* Sandboxed apps whose manifest can't be used, and why (by app id). */
	std::unordered_map<std::string, std::string> app_problems;
	std::vector<std::string> languages;  /* the user's, most preferred first (no "C") */
	/* Providers the compositor hosts (ListProviders): Id and manifest. */
	std::vector<std::pair<std::string, std::string>> hosted;
	bool hosted_listed = false;  /* (told of them: until then, any may be there) */
	std::function<void(const std::string &, std::function<void(int fd, std::string why)>)> open_hosted;
};
State g;

std::vector<OfferedTool> g_all;  /* every provider's: rebuilt when asked */
/* Handles: the desktop's calls numbered apart (the high bit), so either is
 * cancelled where it went; the others by the provider they went to. */
constexpr unsigned kDesktopHandle = 1u << 31;
constexpr unsigned kUiHandle = 1u << 30;  /* (the ui provider's, apart likewise) */
std::unordered_map<unsigned, std::string> g_handles;  /* handle → provider id */
std::function<void()> g_on_change;
unsigned g_next_handle = 1;

void changed() {
	if (g_on_change)
		g_on_change();
}

bool save_approvals(std::string *error) {
	return g.approvals.save(error);
}

/* What the user said, written: else said so, and tried again until it is
 * (`why` set). */
bool persist(std::string *why = nullptr) {
	std::string error;
	if (g.approvals_saved.save(&error))
		return true;
	say("the providers' approvals couldn't be written ({}): trying again; until then a restart reads the old", error);
	if (why != nullptr)
		*why = error;
	return false;
}

std::shared_ptr<Provider> running(const std::string &id) {
	auto it = g.running.find(id);
	return it != g.running.end() ? it->second : nullptr;
}

void send_lines(Provider *p, std::vector<std::string> lines);
void gone(const std::shared_ptr<Provider> &p, std::string_view why);

void write_next(Provider *p) {
	if (p->outq.empty()) {
		p->writing = false;
		return;
	}
	p->writing = true;
	auto data = p->outq.front();
	p->outq.pop_front();
	struct Op {
		Weak who;
		std::shared_ptr<std::string> data;
	};
	auto *op = new Op{running(p->id), data};
	g_output_stream_write_all_async(g_io_stream_get_output_stream(G_IO_STREAM(p->sc.get())),
			data->data(), data->size(), G_PRIORITY_DEFAULT, p->cancel.get(),
			[](GObject *src, GAsyncResult *res, gpointer d) {
				std::unique_ptr<Op> op(static_cast<Op *>(d));
				wb::GErrorPtr err;
				bool ok = g_output_stream_write_all_finish(G_OUTPUT_STREAM(src), res, nullptr,
						wb::out_ptr(err));
				auto p = op->who.lock();
				if (g_error_matches(err.get(), G_IO_ERROR, G_IO_ERROR_CANCELLED) || !p)
					return;
				if (!ok) {
					gone(p, "its socket closed");
					return;
				}
				write_next(p.get());
			}, op);
}

void send_lines(Provider *p, std::vector<std::string> lines) {
	for (std::string &l : lines) {
		l += '\n';
		p->outq.push_back(std::make_shared<std::string>(std::move(l)));
	}
	if (!p->writing && p->sc)
		write_next(p);
}

bool definitions_pinned(Provider *p);
void offer(Provider *p);
std::function<void(const std::string &, bool)> g_on_review;
std::function<void(const std::string &)> g_on_approval_lost;
void withdraw(Provider *p);

void approval_lost(const std::string &id) {
	if (g_on_approval_lost)
		g_on_approval_lost(id);
}

/* The client's state may have moved on: a new tool list is merged with
 * the manifest and offered. */
void settle(Provider *p) {
	if (p->discover_wait != 0 && p->client->state() != McpClient::State::Discovering) {
		g_source_remove(p->discover_wait);
		p->discover_wait = 0;
	}
	if (p->client->state() == McpClient::State::Failed) {
		say("{}: {}", p->id, display_name(p->client->error(), 400));
		bool was_offered = !p->offered.empty();
		p->offered.clear();  /* (no call of them would be sent) */
		if (p->client->bad_list() && !p->compositor) {
			if (auto k = g.known.find(p->id); k != g.known.end())
				k->second.bad_list = p->client->error();
			/* (a list that can't be the one approved: withdrawn as for any
			 * other that differs) */
			if (!g.approvals.definitions(p->id).empty())
				withdraw(p);
		}
		if (was_offered || p->client->bad_list())
			changed();
		return;
	}
	if (!p->client->take_tools_changed())
		return;
	if (auto k = g.known.find(p->id); k != g.known.end())
		k->second.bad_list.clear();
	if (!p->compositor && !definitions_pinned(p))
		return;  /* (changed since approved: stopped, pending again) */
	offer(p);
}

/* What it offers: the compositor's always; another program's only once
 * the user approved it and reviewed its tools as they are now. */
void offer(Provider *p) {
	bool reviewed = p->compositor || (g.approvals.state(p->id, p->digest) == Approvals::State::Approved &&
			!g.approvals.definitions(p->id).empty());
	if (!reviewed) {
		p->offered.clear();
		changed();
		return;
	}
	std::vector<std::string> notes;
	p->offered = merge_tools(p->manifest, p->client->tools(),
			p->compositor ? nullptr : &p->approved_tools, notes, p->compositor);
	for (const std::string &n : notes)
		say("{}: {}", p->id, n);
	say("{}: {} tools (MCP {})", p->id, p->offered.size(),
			p->client->era() == McpClient::Era::Stateless ? "2026-07-28" : "with initialize");
	changed();
}

void read_more(const std::shared_ptr<Provider> &p);
void start_activated(const std::string &id);
void stop_one(const std::string &id, const char *why, bool keep_held = false);

/* Every model-facing part of the manifest's tools as the provider lists
 * them (their schemas with every text in them; the description is the
 * manifest's, so it's left out), as one canonical text's digest. */
std::string definitions_digest(const Provider &p) {
	json::Object all;
	for (const json::Value &def : p.client->tools()) {
		std::string name = def.str("name");
		if (!p.manifest.tools.contains(name) || def.object() == nullptr)
			continue;
		json::Object d = *def.object();
		d.erase("description");
		all[name] = std::move(d);
	}
	return manifest_digest(json::dump(json::Value(all)));
}

/* The first list after the approval is pinned; a later one that differs
 * withdraws it: the provider stopped, pending until approved again (the
 * user shown that its tools changed). True if it's offered. */
bool definitions_pinned(Provider *p) {
	std::string now = definitions_digest(*p);
	std::string pinned = g.approvals.definitions(p->id);
	if (pinned.empty()) {
		/* Approved to run, its tools not yet seen by the user: they're shown
		 * to them first (the hub asks), and offered once they say yes. */
		bool approved = g.approvals.state(p->id, p->digest) == Approvals::State::Approved;
		/* (a sandboxed app's, as its session allows, approved or not) */
		if (p->adopted != 0 ? p->may_review && p->may_review(approved) : approved) {
			say("{}: its tools are waiting for the user's review", p->id);
			if (g_on_review)
				g_on_review(p->id, p->adopted != 0);
		}
		return true;
	}
	if (pinned == now) {
		p->approved_tools = p->client->tools();  /* (the very definitions approved) */
		return true;
	}
	say("{}: its tools' definitions changed since the user approved it: pending again", p->id);
	withdraw(p);
	return false;
}

/* Its approval withdrawn, for the tools it lists now: nothing of it offered
 * from here on, what was granted for them gone; stopped (once this
 * returns: its client is in use), pending until approved again. */
void withdraw(Provider *p) {
	p->offered.clear();
	g.approvals.forget(p->id);
	persist();
	if (auto k = g.known.find(p->id); k != g.known.end()) {
		k->second.state = Approvals::State::Pending;
		k->second.tools_changed = true;
	}
	std::string id = p->id;
	g_idle_add_full(G_PRIORITY_DEFAULT, [](gpointer d) -> gboolean {
		stop_one(*static_cast<std::string *>(d), "its tools changed since approved");
		changed();
		return G_SOURCE_REMOVE;
	}, new std::string(id), [](gpointer d) { delete static_cast<std::string *>(d); });
	approval_lost(id);
}

/* The provider's connection is over: its calls end, its tools go; an
 * activated one is started again (if still approved), a growing delay
 * apart, a few times a minute at most. */
void gone(const std::shared_ptr<Provider> &p, std::string_view why) {
	say("{}: {}", p->id, why);
	std::string id = p->id;
	g.running.erase(id);  /* (the last reference may be this one's caller's) */
	p->client->lost(std::string(why));
	changed();
	auto k = g.known.find(id);
	if (k == g.known.end() || k->second.state != Approvals::State::Approved || k->second.restart != 0)
		return;
	const std::string &mode = k->second.file.manifest.mode;
	if (mode != "activated" && mode != "hosted")
		return;  /* (a registering one runs on its own: it registers again when it's back) */
	auto now = std::chrono::steady_clock::now();
	auto &r = k->second.restarts;
	while (!r.empty() && now - r.front() > std::chrono::minutes(1))
		r.pop_front();
	if (static_cast<int>(r.size()) >= kRestarts) {
		say("{}: ended {} times within a minute: not started again until the hub is", id, kRestarts);
		return;
	}
	r.push_back(now);
	guint delay = kRestartDelayMs << (r.size() - 1);
	k->second.restart = g_timeout_add_full(G_PRIORITY_DEFAULT, delay, [](gpointer d) -> gboolean {
		const std::string &id = *static_cast<std::string *>(d);
		if (auto k = g.known.find(id); k != g.known.end()) {
			k->second.restart = 0;
			if (k->second.state == Approvals::State::Approved && !running(id))
				start_activated(id);  /* (or opened, a hosted one) */
		}
		return G_SOURCE_REMOVE;
	}, new std::string(id), [](gpointer d) { delete static_cast<std::string *>(d); });
}

void on_read(GObject *src, GAsyncResult *res, gpointer data) {
	std::unique_ptr<Weak> who(static_cast<Weak *>(data));
	wb::GErrorPtr err;
	wb::GBytesPtr bytes(g_input_stream_read_bytes_finish(G_INPUT_STREAM(src), res, wb::out_ptr(err)));
	auto p = who->lock();
	if (g_error_matches(err.get(), G_IO_ERROR, G_IO_ERROR_CANCELLED) || !p)
		return;
	gsize n = 0;
	const char *bytes_data = bytes ? static_cast<const char *>(g_bytes_get_data(bytes.get(), &n)) : nullptr;
	if (n == 0) {
		gone(p, "the provider went away");
		return;
	}
	p->buf.append(bytes_data, n);
	bytes.reset();
	size_t start = 0;
	for (size_t nl; (nl = p->buf.find('\n', start)) != std::string::npos; start = nl + 1) {
		std::string_view line(p->buf.data() + start, nl - start);
		if (!line.empty())
			send_lines(p.get(), p->client->receive(line));
		if (running(p->id) != p)
			return;  /* (gone meanwhile) */
		settle(p.get());
	}
	p->buf.erase(0, start);
	if (p->buf.size() > p->max_frame) {
		gone(p, "a message longer than MaxFrame: closed");
		return;
	}
	read_more(p);
}

void read_more(const std::shared_ptr<Provider> &p) {
	g_input_stream_read_bytes_async(g_io_stream_get_input_stream(G_IO_STREAM(p->sc.get())), kReadChunk,
			G_PRIORITY_DEFAULT, p->cancel.get(), on_read, new Weak(p));
}

/* A provider on its socket: MCP from the start (server/discover, the
 * older era after a moment). */
void connect_on(const std::shared_ptr<Provider> &p, wb::GObjectPtr<GSocketConnection> sc) {
	p->max_frame = g.t.max_frame;
	p->sc = std::move(sc);
	p->client = std::make_unique<McpClient>("waybox-agent-hub", g.hub_version, g.t.max_result);
	p->discover_wait = g_timeout_add_full(G_PRIORITY_DEFAULT, kDiscoverWaitMs, [](gpointer d) -> gboolean {
		if (auto p = static_cast<Weak *>(d)->lock()) {
			p->discover_wait = 0;
			send_lines(p.get(), p->client->timed_out());
		}
		return G_SOURCE_REMOVE;
	}, new Weak(p), [](gpointer d) { delete static_cast<Weak *>(d); });
	g.running[p->id] = p;
	send_lines(p.get(), p->client->start());
	read_more(p);
}

void connect(const std::shared_ptr<Provider> &p, wb::GObjectPtr<GSocket> sock) {
	connect_on(p, wb::GObjectPtr<GSocketConnection>(g_socket_connection_factory_create_connection(sock.get())));
}

/* An approved registering provider on the connection it registered on. */
void start_registered(const std::string &id, wb::GObjectPtr<GSocketConnection> sc) {
	auto k = g.known.find(id);
	if (k == g.known.end())
		return;
	auto p = std::make_shared<Provider>();
	p->id = id;
	p->manifest = k->second.file.manifest;
	p->digest = k->second.file.digest;
	say("{}: registered", id);
	connect_on(p, std::move(sc));
}

/* Where a registering provider finds its token: the user's config, a
 * folder only theirs. */
std::string token_path(const std::string &id) {
	return std::string(g_get_user_config_dir()) + "/agents/tools/tokens/providers/" + id + ".token";
}

/* Its approval mints a token (256 random bits) in a file only the user's
 * (mode 0600), the hub keeping only its hash: what an interpreted
 * provider, or any, presents when it registers. */
void mint_token(const std::string &id) {
	std::array<unsigned char, 32> raw{};
	if (getentropy(raw.data(), raw.size()) != 0) {
		say("{}: no randomness for its token", id);
		return;
	}
	std::string token;
	for (unsigned char c : raw)
		token += std::format("{:02x}", c);
	std::string path = token_path(id);
	wb::GCharPtr dir(g_path_get_dirname(path.c_str()));
	g_mkdir_with_parents(dir.get(), 0700);
	g_chmod(dir.get(), 0700);
	std::string text = token + "\n";
	if (!g_file_set_contents_full(path.c_str(), text.c_str(), static_cast<gssize>(text.size()),
			G_FILE_SET_CONTENTS_CONSISTENT, 0600, nullptr)) {
		say("{}: its token couldn't be written ({})", id, path);
		return;
	}
	g.approvals.set_token_hash(id, manifest_digest(token));
	persist();
}

void reg_read(unsigned id);

void reg_done(unsigned id) {
	g.registering.erase(id);
}

/* Its one line: {"agent-tools-provider": 1, "id": "...", "token": "..."};
 * answered ok (with its state) or not, and then MCP. */
void reg_line(Registering &r, std::string_view line) {
	auto answer = [&](json::Object a) {
		std::string out = json::dump(json::Value(std::move(a))) + "\n";
		GOutputStream *os = g_io_stream_get_output_stream(G_IO_STREAM(r.sc.get()));
		g_output_stream_write_all(os, out.data(), out.size(), nullptr, nullptr, nullptr);
	};
	auto refuse = [&](const std::string &why) {
		say("a provider's registration refused: {}", why);
		answer(json::Object{{"ok", false}, {"error", why}});
		reg_done(r.id);
	};
	auto hs = json::parse(line);
	const json::Value *version = hs ? hs->get("agent-tools-provider") : nullptr;
	if (!hs || hs->object() == nullptr || version == nullptr || version->number() == nullptr ||
			*version->number() != 1)
		return refuse("not a handshake this hub speaks (agent-tools-provider 1)");
	std::string id = hs->str("id"), token = hs->str("token");
	if (id == kUiBuiltin)
		return refuse(id + ": reserved for Waybox's own window");
	auto k = g.known.find(id);
	if (k == g.known.end() || k->second.file.manifest.mode != "registers")
		return refuse("no registering provider " + id + " (no manifest of that Id with Mode=registers)");
	if (k->second.file.sandboxed())
		return refuse(id + ": a sandboxed app's: it registers through the Agent portal");
	if (k->second.state == Approvals::State::Refused)
		return refuse(id + ": refused by the user");
	if (running(id) || g.held.contains(id) || ui_providers_connected(id))
		return refuse(id + ": registered already");
	/* Its identity: the token its approval made, and nothing else (what
	 * program a process is says nothing certain: an interpreter runs any
	 * script, and any program may be started under any name). */
	std::string hash = g.approvals.token_hash(id);
	if (hash.empty())
		return refuse(id + ": not approved yet: approve it in the settings, and it registers with the "
				"token its approval makes, in " + token_path(id));
	if (token.empty() || manifest_digest(token) != hash)
		return refuse(id + ": no good token: a registering provider presents the one its approval made, in " +
				token_path(id));
	bool approved = k->second.state == Approvals::State::Approved;
	const Manifest &m = k->second.file.manifest;
	/* (a UI provider speaks D-Bus next: nothing of it may have come yet) */
	if (!m.ui_kinds.empty() && r.buf.size() > line.size() + 1)
		return refuse(id + ": sent more before its answer");
	answer(json::Object{{"ok", true}, {"state", approved ? "approved" : "pending"}});
	auto sc = std::move(r.sc);
	pid_t pid = r.pid;
	reg_done(r.id);  /* (r is gone) */
	if (!m.ui_kinds.empty()) {
		/* A UI provider: org.waybox.AgentUI1 on this socket, used once
		 * the user approved it. */
		if (!approved)
			say("{}: registered while pending: no requests until the user approves it", id);
		ui_providers_attach(id, m.name, pid, m.ui_kinds, std::move(sc), [id] {
			auto k = g.known.find(id);
			return k != g.known.end() && k->second.state == Approvals::State::Approved;
		});
		changed();
		return;
	}
	if (!approved)
		say("{}: registered while pending: nothing offered until the user approves it", id);
	start_registered(id, std::move(sc));  /* (its tools seen, for the approval to show) */
	changed();
}

void reg_read(unsigned id) {
	auto it = g.registering.find(id);
	if (it == g.registering.end())
		return;
	Registering &r = *it->second;
	g_input_stream_read_bytes_async(g_io_stream_get_input_stream(G_IO_STREAM(r.sc.get())), 4096,
			G_PRIORITY_DEFAULT, r.cancel.get(), [](GObject *src, GAsyncResult *res, gpointer d) {
		unsigned id = GPOINTER_TO_UINT(d);
		wb::GErrorPtr err;
		wb::GBytesPtr bytes(g_input_stream_read_bytes_finish(G_INPUT_STREAM(src), res, wb::out_ptr(err)));
		auto it = g.registering.find(id);
		if (g_error_matches(err.get(), G_IO_ERROR, G_IO_ERROR_CANCELLED) || it == g.registering.end())
			return;
		gsize n = 0;
		const char *data = bytes ? static_cast<const char *>(g_bytes_get_data(bytes.get(), &n)) : nullptr;
		if (n == 0)
			return reg_done(id);
		Registering &r = *it->second;
		r.buf.append(data, n);
		if (size_t nl = r.buf.find('\n'); nl != std::string::npos)
			return reg_line(r, std::string_view(r.buf).substr(0, nl));
		if (r.buf.size() > 4096)
			return reg_done(id);  /* (no handshake is that long) */
		reg_read(id);
	}, GUINT_TO_POINTER(id));
}

gboolean on_registering(GSocketService *, GSocketConnection *sc, GObject *, gpointer) {
	int fd = g_socket_get_fd(g_socket_connection_get_socket(sc));
	auto peer = peer_of(fd);
	if (!peer || peer->uid != getuid()) {
		say("a provider's registration refused: {}", peer ? "another user's" : "no credentials");
		return TRUE;
	}
	auto r = std::make_unique<Registering>();
	r->id = g.next_registering++;
	r->sc.reset(wb::ref(sc));
	r->pid = peer->pid;
	r->deadline = g_timeout_add(static_cast<guint>(g.t.handshake_wait.count()), [](gpointer d) -> gboolean {
		unsigned id = GPOINTER_TO_UINT(d);
		if (auto it = g.registering.find(id); it != g.registering.end()) {
			it->second->deadline = 0;
			say("a provider's registration: no handshake within HandshakeWait");
			reg_done(id);
		}
		return G_SOURCE_REMOVE;
	}, GUINT_TO_POINTER(r->id));
	unsigned id = r->id;
	g.registering.emplace(id, std::move(r));
	reg_read(id);
	return TRUE;
}

/* An approved activated provider started: Exec (quoted as desktop files
 * are, no shell), the hub's end of a socket pair as its standard input
 * and output. */
void start_activated(const std::string &id) {
	auto k = g.known.find(id);
	if (k == g.known.end() || running(id))
		return;
	const Manifest &m = k->second.file.manifest;
	if (m.mode == "hosted") {
		/* The compositor's socket for it (OpenProvider), for the manifest
		 * approved: one that changed meanwhile isn't connected. */
		if (k->second.opening || !g.open_hosted)
			return;
		k->second.opening = true;
		g.open_hosted(id, [id, digest = k->second.file.digest](int fd, std::string why) {
			UniqueFd held(fd);
			auto k = g.known.find(id);
			if (k == g.known.end())
				return;
			k->second.opening = false;
			if (!held) {
				say("{}: the compositor didn't open it: {}", id, why);
				return;
			}
			if (k->second.file.digest != digest || k->second.state != Approvals::State::Approved ||
					running(id))
				return;
			wb::GErrorPtr err;
			wb::GObjectPtr<GSocket> sock(g_socket_new_from_fd(held.get(), wb::out_ptr(err)));
			if (!sock) {
				say("{}: its socket: {}", id, err->message);
				return;
			}
			held.release();
			auto p = std::make_shared<Provider>();
			p->id = id;
			p->manifest = k->second.file.manifest;
			p->digest = digest;
			say("{}: opened (hosted by the compositor)", id);
			connect(p, std::move(sock));
		});
		return;
	}
	wb::GStrvPtr argv;
	wb::GErrorPtr err;
	if (m.exec.empty() || !g_shell_parse_argv(m.exec.c_str(), nullptr, wb::out_ptr(argv), wb::out_ptr(err))) {
		say("{}: Exec= can't be run: {}", id, m.exec.empty() ? "none" : err->message);
		return;
	}
	int pair[2];
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) != 0) {
		say("{}: no socket pair: {}", id, g_strerror(errno));
		return;
	}
	auto p = std::make_shared<Provider>();
	p->id = id;
	p->manifest = m;
	p->digest = k->second.file.digest;
	GPid pid = 0;
	if (!g_spawn_async_with_fds(nullptr, argv.get(), nullptr,
			GSpawnFlags(G_SPAWN_SEARCH_PATH | G_SPAWN_DO_NOT_REAP_CHILD), nullptr, nullptr, &pid,
			pair[1], pair[1], -1, wb::out_ptr(err))) {
		say("{}: couldn't be started: {}", id, err->message);
		close(pair[0]);
		close(pair[1]);
		return;
	}
	close(pair[1]);
	p->pid = pid;
	p->child_watch = g_child_watch_add_full(G_PRIORITY_DEFAULT, pid, [](GPid pid, gint status, gpointer d) {
		auto p = static_cast<Weak *>(d)->lock();
		g_spawn_close_pid(pid);
		if (!p)
			return;
		p->child_watch = 0;
		p->pid = 0;  /* (reaped: nothing to end) */
		gone(p, std::format("its program ended ({})", g_spawn_check_wait_status(status, nullptr)
				? "exit 0" : "a failure"));
	}, new Weak(p), [](gpointer d) { delete static_cast<Weak *>(d); });
	wb::GObjectPtr<GSocket> sock(g_socket_new_from_fd(pair[0], wb::out_ptr(err)));
	if (!sock) {
		close(pair[0]);
		say("{}: its socket: {}", id, err->message);
		return;  /* (p ends here: its program ended with it) */
	}
	say("{}: started ({})", id, m.exec);
	connect(p, std::move(sock));
}

void stop_one(const std::string &id, const char *why, bool keep_held) {
	if (!keep_held)
		g.held.erase(id);
	ui_providers_drop(id);
	if (auto p = running(id)) {
		g.running.erase(id);
		p->client->lost(why);
	}
	if (auto k = g.known.find(id); k != g.known.end() && k->second.restart != 0) {
		g_source_remove(k->second.restart);
		k->second.restart = 0;
	}
}

/* The manifest `id`, from the user's data folder, else the system's. */
Manifest find_manifest(const std::string &id) {
	std::vector<std::string> dirs = {g_get_user_data_dir()};
	for (const char *const *d = g_get_system_data_dirs(); *d != nullptr; ++d)
		dirs.emplace_back(*d);
	for (const std::string &dir : dirs) {
		std::string path = dir + "/agents/tools/" + id + ".ini";
		wb::GCharPtr text;
		gsize len = 0;
		if (!g_file_get_contents(path.c_str(), wb::out_ptr(text), &len, nullptr))
			continue;
		Manifest m = read_manifest(std::string_view(text.get(), len));
		if (m.error.empty() && m.id != id)
			m.error = "its Id is " + m.id + ", not " + id;
		if (!m.error.empty())
			m.error = path + ": " + m.error;
		return m;
	}
	Manifest none;
	none.error = "no manifest " + id + ".ini in the data folders' agents/tools/";
	return none;
}

std::vector<std::string> data_dirs() {
	std::vector<std::string> dirs;
	for (const char *const *d = g_get_system_data_dirs(); *d != nullptr; ++d)
		dirs.emplace_back(*d);
	return dirs;
}

}  // namespace

void providers_start_compositor(int fd, const std::string &id, const std::string &hub_version,
		const Tunables &t) {
	stop_one(id, "the hub is ending");
	g.hub_version = hub_version;
	g.t = t;
	Manifest m = find_manifest(id);
	if (!m.error.empty()) {
		say("the compositor's tools: {}: none offered", m.error);
		close(fd);
		return;
	}
	wb::GErrorPtr err;
	wb::GObjectPtr<GSocket> sock(g_socket_new_from_fd(fd, wb::out_ptr(err)));
	if (!sock) {
		close(fd);
		say("the compositor's tools socket: {}", err->message);
		return;
	}
	auto p = std::make_shared<Provider>();
	p->id = id;
	p->manifest = std::move(m);
	p->compositor = true;
	connect(p, std::move(sock));
}

void providers_start_external(const std::string &state_dir, const std::string &hub_version,
		const Tunables &t) {
	g.hub_version = hub_version;
	g.t = t;
	g.state_dir = state_dir;
	g.approvals.load(state_dir + "/providers.ini");
	std::vector<std::string> names;
	for (const char *const *l = g_get_language_names(); *l != nullptr; ++l)
		names.emplace_back(*l);
	g.languages = user_languages(names);
	g.started = true;
	providers_rescan();
}

bool providers_listen(const std::string &path) {
	unlink(path.c_str());  /* a stale one, in the hub's own folder */
	g.service.reset(g_socket_service_new());
	wb::GObjectPtr<GSocketAddress> addr(g_unix_socket_address_new(path.c_str()));
	wb::GErrorPtr err;
	if (!g_socket_listener_add_address(G_SOCKET_LISTENER(g.service.get()), addr.get(),
			G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_DEFAULT, nullptr, nullptr, wb::out_ptr(err))) {
		say("{}: {}", path, err->message);
		g.service.reset();
		return false;
	}
	g_signal_connect(g.service.get(), "incoming", G_CALLBACK(on_registering), nullptr);
	g_socket_service_start(g.service.get());
	say("listening for providers at {}", path);
	return true;
}

void providers_set_hosted(std::vector<std::pair<std::string, std::string>> hosted) {
	g.hosted = std::move(hosted);
	g.hosted_listed = true;
	providers_rescan();
}

void providers_on_open_hosted(
		std::function<void(const std::string &id, std::function<void(int fd, std::string why)>)> open) {
	g.open_hosted = std::move(open);
}

void providers_rescan() {
	if (!g.started)
		return;
	std::map<std::string, Known> next;
	std::unordered_set<std::string> reserved{std::string(kUiBuiltin)};  /* the desktop's own Ids */
	auto add = [&next](ManifestFile f) {
		Known k;
		std::string id = f.manifest.id;
		/* (what's pinned: the untranslated text and the pinned languages'
		 * translations; for one not yet approved, the user's now) */
		k.languages = g.approvals.languages(id).value_or(g.languages);
		f.digest = approval_digest(f.text, k.languages);
		k.state = g.approvals.state(id, f.digest);
		if (k.state == Approvals::State::Approved)
			for (const std::string &l : translated_languages(f.text))
				if (std::ranges::find(g.languages, l) != g.languages.end() &&
						std::ranges::find(k.languages, l) == k.languages.end())
					k.new_languages.push_back(l);
		k.file = std::move(f);
		if (auto old = g.known.find(id); old != g.known.end() && old->second.file.digest == k.file.digest) {
			k.restarts = old->second.restarts;
			k.tools_changed = old->second.tools_changed && k.state == Approvals::State::Pending;
			k.bad_list = old->second.bad_list;
		}
		next[id] = std::move(k);
	};
	for (ManifestFile &f : discover_manifests(g_get_user_data_dir(), data_dirs())) {
		const Manifest &m = f.manifest;
		if (!m.error.empty()) {
			say("{}: {}", f.path, m.error);
			continue;
		}
		if (m.mode == "compositor") {
			reserved.insert(m.id);
			continue;  /* (the compositor's own: its socket, not ours to start) */
		}
		if (m.mode == "hosted") {
			say("{}: Mode=hosted: only the compositor names those", f.path);
			continue;
		}
		if (m.mode != "activated" && m.mode != "registers") {
			say("{}: Mode={}: not one the hub knows", m.id, m.mode);
			continue;
		}
		if (next.contains(m.id)) {
			say("{}: Id {} is another manifest's too: skipped", f.path, m.id);
			continue;
		}
		add(std::move(f));
	}
	/* Sandboxed apps' own, in the desktop files they export: they connect
	 * through the Agent portal. A host manifest of the same Id wins. */
	g.app_problems.clear();
	for (ManifestFile &f : discover_sandboxed_manifests(g_get_user_data_dir(), data_dirs())) {
		std::string why = f.manifest.error;
		if (why.empty() && reserved.contains(f.app_id))
			why = "its Id is one of the desktop's own";
		if (why.empty() && next.contains(f.app_id))
			why = "a host program's manifest has its Id";
		if (why.empty()) {
			add(std::move(f));
			continue;
		}
		say("{}: {}", f.path, why);
		g.app_problems[f.app_id] = why;
	}
	/* The compositor's hosted ones (scripts' tools): approved as any other,
	 * the approval pinned to their manifest, which holds the script's
	 * digest. */
	for (const auto &[hid, text] : g.hosted) {
		ManifestFile f;
		f.path = "(hosted by the compositor)";
		f.text = text;
		f.manifest = read_manifest(text);
		const Manifest &m = f.manifest;
		if (!m.error.empty() || m.mode != "hosted" || m.id != hid) {
			say("{}: the compositor's manifest for it: {}", hid,
					!m.error.empty() ? m.error : "not Mode=hosted, or another Id");
			continue;
		}
		if (next.contains(m.id))
			say("{}: hosted by the compositor: a manifest in the data folders with its Id is "
					"set aside", m.id);
		Known k;
		k.languages = g.approvals.languages(m.id).value_or(g.languages);
		f.digest = approval_digest(f.text, k.languages);
		k.state = g.approvals.state(m.id, f.digest);
		k.file = std::move(f);
		if (auto old = g.known.find(hid); old != g.known.end() && old->second.file.digest == k.file.digest) {
			k.restarts = old->second.restarts;
			k.opening = old->second.opening;
			k.tools_changed = old->second.tools_changed && k.state == Approvals::State::Pending;
			k.bad_list = old->second.bad_list;
		}
		next[hid] = std::move(k);
	}
	/* Gone, changed (pending again) or refused: stopped. */
	std::vector<std::string> lost;
	for (auto &[id, k] : g.known) {
		auto n = next.find(id);
		bool same = n != next.end() && n->second.file.digest == k.file.digest;
		if (k.state == Approvals::State::Approved &&
				(!same || n->second.state != Approvals::State::Approved))
			lost.push_back(id);
		/* (a registering one runs on its own: pending, it stays connected,
		 * nothing offered, for its approval to show its tools) */
		bool keep = same && n->second.state == Approvals::State::Pending &&
				k.file.manifest.mode == "registers";
		if (!same || (n->second.state != Approvals::State::Approved && !keep))
			stop_one(id, "its manifest changed or it isn't approved");
	}
	g.known = std::move(next);
	for (auto &[id, k] : g.known) {
		if (k.state == Approvals::State::Pending)
			say("{}: pending (the user hasn't approved this manifest)", id);
		if (k.state == Approvals::State::Approved && !running(id) &&
				(k.file.manifest.mode == "activated" || k.file.manifest.mode == "hosted"))
			start_activated(id);
	}
	for (const std::string &id : lost)
		approval_lost(id);
	changed();
}

bool providers_know_tool(const std::string &name) {
	auto has = [&name](const Manifest &m) {
		return std::ranges::any_of(m.tools, [&](const auto &t) {
			return offered_name(short_name(m.id), t.first) == name;
		});
	};
	auto offered = [&name](const std::vector<OfferedTool> &tools) {
		return std::ranges::any_of(tools, [&](const OfferedTool &t) { return t.name == name; });
	};
	if (offered(desktop_tools()) || offered(ui_tools()) ||
			std::ranges::any_of(g.running, [&](const auto &r) { return has(r.second->manifest); }) ||
			std::ranges::any_of(g.known, [&](const auto &k) { return has(k.second.file.manifest); }))
		return true;
	/* (the compositor not heard yet of the ones it hosts, as the hub
	 * starts: a name that could be one's is taken for one) */
	return g.open_hosted && !g.hosted_listed && name.find("__") != std::string::npos;
}

void providers_on_approval_lost(std::function<void(const std::string &id)> f) {
	g_on_approval_lost = std::move(f);
}

namespace {

/* A tool as the user is shown it: its texts in `shown` languages (the
 * untranslated beside, where it differs), and its arguments when the
 * program listed them (`schema`). */
json::Object tool_details(const std::string &name, const ManifestTool &t, const json::Value *schema,
		const std::vector<std::string> &shown) {
	json::Object o{{"name", name}, {"sensitivity", t.sensitivity}, {"reach", t.reach}};
	if (std::string title = t.title_for(shown); !title.empty())
		o["title"] = title;
	std::string d = t.descriptions.for_(shown);
	o["description"] = d.empty() ? t.description : d;
	if (!d.empty() && d != t.description)
		o["description_plain"] = t.description;  /* (what assistants read) */
	if (schema != nullptr) {
		size_t more = 0;
		o["arguments"] = argument_fields(*schema, 200, &more);
		if (more > 0)
			o["arguments_more"] = static_cast<double>(more);
		/* (what of its schema the hub doesn't hold calls to: said, so the
		 * card doesn't seem to promise it) */
		std::string unchecked;
		for (const std::string &k : schema_unchecked(*schema))
			unchecked += (unchecked.empty() ? "" : ", ") + k;
		if (!unchecked.empty())
			o["unchecked"] = unchecked;
	}
	return o;
}

/* Its tools' input schemas as the program listed them, by name (none
 * if it isn't running, or hasn't listed). */
std::map<std::string, json::Value> listed_schemas(const Provider *p) {
	std::map<std::string, json::Value> out;
	if (p == nullptr || p->client == nullptr || p->client->state() != McpClient::State::Ready)
		return out;
	for (const json::Value &def : p->client->tools())
		if (const json::Value *s = def.get("inputSchema"))
			out[def.str("name")] = *s;
	return out;
}

}  // namespace

std::optional<json::Object> providers_details(const std::string &id, const std::vector<std::string> *languages) {
	std::vector<std::string> shown = languages != nullptr ? *languages : providers_shown_languages(id);
	auto from_manifest = [&](const Manifest &m, const Provider *p, const char *state, bool builtin,
			bool sandboxed = false) {
		json::Object o{{"id", m.id}, {"state", state}, {"builtin", builtin},
				{"program", m.mode == "hosted" ? m.script : sandboxed ? m.id + " (Flatpak)" : m.exec}};
		if (sandboxed)
			o["sandbox"] = "flatpak";
		if (m.mode == "hosted") {
			o["hosted"] = true;  /* (a script's tools: run by the compositor) */
			if (!m.loads.empty()) {
				json::Array loads;
				for (const std::string &l : m.loads)
					loads.push_back(l);
				o["loads"] = std::move(loads);  /* (the code it loaded, pinned with it) */
			}
		}
		std::string name = m.names.for_(shown);
		o["name"] = name.empty() ? m.name : name;
		if (!m.icon.empty())
			o["icon"] = m.icon;
		std::string d = m.descriptions.for_(shown);
		o["description"] = d.empty() ? m.description : d;
		if (!d.empty() && d != m.description)
			o["description_plain"] = m.description;
		auto schemas = listed_schemas(p);
		json::Array tools;
		for (const auto &[tname, t] : m.tools) {
			auto s = schemas.find(tname);
			tools.push_back(tool_details(tname, t, s != schemas.end() ? &s->second : nullptr, shown));
		}
		o["tools"] = std::move(tools);
		o["arguments_known"] = !schemas.empty();
		return o;
	};
	if (id == kUiProvider) {
		json::Object o{{"id", id}, {"name", "Agent UI"}, {"state", "approved"}, {"builtin", true},
				{"description", "Assistants talking to you through the desktop's own UI: notices, "
				"questions, choices, forms, output"}, {"arguments_known", true}};
		json::Array tools;
		for (const OfferedTool &t : ui_tools())
			tools.push_back(tool_details(t.tool, t.manifest, t.definition.contains("inputSchema")
					? &t.definition.at("inputSchema") : nullptr, shown));
		o["tools"] = std::move(tools);
		return o;
	}
	if (id == kDesktopProvider) {
		if (desktop_tools().empty())
			return std::nullopt;
		json::Object o{{"id", id}, {"name", "The desktop"}, {"state", "approved"}, {"builtin", true},
				{"description", "The agent hub's own tools"}, {"arguments_known", true}};
		json::Array tools;
		for (const OfferedTool &t : desktop_tools())
			tools.push_back(tool_details(t.tool, t.manifest, t.definition.contains("inputSchema")
					? &t.definition.at("inputSchema") : nullptr, shown));
		o["tools"] = std::move(tools);
		return o;
	}
	if (auto p = running(id); p && p->compositor)
		return from_manifest(p->manifest, p.get(), "approved", true);
	auto k = g.known.find(id);
	if (k == g.known.end())
		return std::nullopt;
	bool review = k->second.state == Approvals::State::Approved && g.approvals.definitions(id).empty();
	return from_manifest(k->second.file.manifest, running(id).get(),
			review ? "review" : Approvals::name(k->second.state), false, k->second.file.sandboxed());
}

std::optional<ProviderReview> providers_review(const std::string &id) {
	providers_rescan();  /* (the manifest as it is now) */
	auto k = g.known.find(id);
	if (k == g.known.end())
		return std::nullopt;
	const Known &known = k->second;
	const Manifest &m = known.file.manifest;
	auto p = running(id);
	bool listed = p && p->client && p->client->state() == McpClient::State::Ready;
	/* A language the user took up since: its translations shown, each
	 * beside the text assistants read, to be pinned with the rest. */
	bool languages_review = known.state == Approvals::State::Approved && !known.new_languages.empty() &&
			!g.approvals.definitions(id).empty();
	ProviderReview r;
	r.name = m.name;
	r.languages = known.languages;
	if (languages_review)
		r.languages.insert(r.languages.end(), known.new_languages.begin(), known.new_languages.end());
	r.digest = languages_review ? approval_digest(known.file.text, r.languages) : known.file.digest;
	/* (the user's order, of the ones shown) */
	std::vector<std::string> shown;
	for (const std::string &l : g.languages)
		if (std::ranges::find(r.languages, l) != r.languages.end())
			shown.push_back(l);
	auto text = [&](const Localized &l, const std::string &plain) {
		std::string t = l.for_(shown);
		return t.empty() ? plain : t;
	};
	auto beside = [&](const Localized &l) {
		if (std::string t = l.for_(shown), u = l.untranslated(); t != u && !u.empty())
			r.lines.push_back("  (assistants read: " + u + ")");
	};
	if (known.tools_changed)
		r.lines.push_back("Its tools changed since you approved it (their arguments or texts).");
	r.lines.push_back("Provider: " + text(m.names, m.name) + " (" + m.id + ")");
	if (m.mode == "hosted") {
		r.lines.push_back("Script: " + m.script + " (run by the compositor)");
		for (const std::string &l : m.loads)
			r.lines.push_back("Loads: " + l);  /* (pinned with it) */
	} else if (known.file.sandboxed()) {
		r.lines.push_back("App: " + m.id + " (Flatpak)");  /* (the portal's word, not its own) */
	} else {
		r.lines.push_back("Program: " + m.exec);
	}
	if (!m.ui_kinds.empty()) {
		std::string kinds;
		for (const std::string &kind : m.ui_kinds)
			kinds += (kinds.empty() ? "" : ", ") + kind;
		r.lines.push_back("Shows assistants' requests to you (Agent UI): " + kinds);
	}
	if (!m.description.empty()) {
		r.lines.push_back("It says: " + text(m.descriptions, m.description));
		beside(m.descriptions);
	}
	/* Its tools as the program lists them, every argument with its texts,
	 * when it's running (approved to run, or registered); else the
	 * manifest's, its arguments shown next once it has run. */
	for (const auto &[name, tool] : m.tools) {
		r.lines.push_back("Tool " + name + " (" + tool.sensitivity +
				(tool.reach == "outside" ? ", reaches outside" : "") + "): " +
				text(tool.descriptions, tool.description));
		beside(tool.descriptions);
		if (!listed || languages_review)
			continue;
		for (const json::Value &def : p->client->tools())
			if (def.str("name") == name) {
				const json::Value *schema = def.get("inputSchema");
				for (std::string &l : argument_lines(schema ? *schema : json::Value(json::Object{})))
					r.lines.push_back(std::move(l));
			}
	}
	/* Then each whole, exactly as assistants get it: the rows above leave
	 * out some of its texts (its schemas' own, what it returns). */
	if (listed && !languages_review)
		for (const json::Value &def : p->client->tools()) {
			auto t = m.tools.find(def.str("name"));
			if (t == m.tools.end())
				continue;  /* (never offered) */
			std::string name = offered_name(short_name(m.id), t->first);
			if (name.empty())
				continue;
			r.lines.push_back("All that assistants get of " + t->first + ":");
			for (std::string &l : json_lines(given_definition(name, t->second, def)))
				r.lines.push_back("  " + std::move(l));
		}
	r.details = providers_details(id, &shown).value_or(json::Object{});
	if (known.tools_changed)
		r.details["tools_changed"] = true;  /* (its approval withdrawn for it: the card says so) */
	if (languages_review) {
		std::string langs;
		for (const std::string &l : known.new_languages)
			langs += (langs.empty() ? "" : ", ") + l;
		r.lines.insert(r.lines.begin(), "Its translations in " + langs +
				", each beside the text assistants read: approve to show them.");
	} else if (listed) {
		r.definitions = definitions_digest(*p);
		r.lines.insert(r.lines.begin(), known.state == Approvals::State::Approved
				? "Its tools, as assistants will read them: approve to offer them."
				: "Approve to run it and offer its tools, as assistants will read them.");
	} else if (!known.bad_list.empty() && p) {
		r.lines.insert(r.lines.begin(), "Its tools can't be offered, approved or not: " + known.bad_list + ".");
	} else if (!known.bad_list.empty()) {
		r.lines.insert(r.lines.begin(), "It was stopped: " + known.bad_list +
				". Approve to run it again; its tools are shown next, before any is offered.");
	} else {
		r.lines.insert(r.lines.begin(), "Approve to run it; its tools' arguments are shown next, "
				"before any is offered.");
	}
	return r;
}

bool providers_approve(const std::string &id, const std::string &digest,
		const std::string &definitions, const std::vector<std::string> &languages) {
	providers_rescan();
	auto k = g.known.find(id);
	/* (changed since it was shown: shown again) */
	if (k == g.known.end() || approval_digest(k->second.file.text, languages) != digest)
		return false;
	bool first = k->second.state != Approvals::State::Approved;
	if (!first && languages != k->second.languages) {
		/* Translations in another language reviewed: pinned with the rest. */
		g.approvals.reapprove(id, digest);
		g.approvals.set_languages(id, languages);
		persist();
		k->second.file.digest = digest;
		k->second.languages = languages;
		k->second.new_languages.clear();
		if (auto p = running(id))
			p->digest = digest;
		say("{}: its translations reviewed", id);
		changed();
		return true;
	}
	if (k->second.file.digest != digest)
		return false;
	if (first) {
		g.approvals.approve(id, digest);
		g.approvals.set_languages(id, languages);
		k->second.state = Approvals::State::Approved;
		k->second.restarts.clear();
		k->second.tools_changed = false;
		say("{}: approved to run", id);
		/* (a sandboxed app's identity is its app id: no token) */
		if (k->second.file.manifest.mode == "registers" && !k->second.file.sandboxed())
			mint_token(id);
	}
	/* Its tools, as shown: pinned, and offered (shown other than they are
	 * now: not pinned, shown again). */
	auto p = running(id);
	bool pinned = false;
	if (!definitions.empty() && p && p->client && definitions_digest(*p) == definitions) {
		g.approvals.pin_definitions(id, definitions);
		p->approved_tools = p->client->tools();  /* (as shown: their digest the one approved) */
		say("{}: its tools approved", id);
		k->second.restarts.clear();  /* (a fresh approval: its restarts counted anew) */
		pinned = true;
	}
	persist();
	if (p && pinned)
		offer(p.get());
	else if (first && (k->second.file.manifest.mode == "activated" ||
			k->second.file.manifest.mode == "hosted"))
		start_activated(id);
	changed();
	return first || pinned;
}

std::vector<std::string> providers_shown_languages(const std::string &id) {
	auto k = g.known.find(id);
	if (k == g.known.end())
		return g.languages;  /* (the compositor's or the hub's own) */
	std::vector<std::string> out;
	for (const std::string &l : g.languages)
		if (std::ranges::find(k->second.languages, l) != k->second.languages.end())
			out.push_back(l);
	return out;
}

void providers_on_review(std::function<void(const std::string &id, bool by_app)> f) {
	g_on_review = std::move(f);
}

std::string providers_app_refusal(const std::string &app_id) {
	providers_rescan();  /* (its manifest as it is now) */
	auto k = g.known.find(app_id);
	if (k != g.known.end() && k->second.file.sandboxed())
		return k->second.state == Approvals::State::Refused ? "refused by the user" : std::string();
	if (auto p = g.app_problems.find(app_id); p != g.app_problems.end())
		return "its manifest can't be used: " + p->second;
	return "no manifest: its exported desktop file doesn't carry one (Implements=org.freedesktop.AgentProvider1)";
}

unsigned providers_adopt(int fd, const std::string &app_id, std::function<bool(bool approved)> may_review,
		std::string *why) {
	wb::UniqueFd held(fd);
	if (*why = providers_app_refusal(app_id); !why->empty())
		return 0;
	if (running(app_id)) {
		*why = "registered already (another of its sessions)";
		return 0;
	}
	wb::GErrorPtr err;
	wb::GObjectPtr<GSocket> sock(g_socket_new_from_fd(held.get(), wb::out_ptr(err)));
	if (!sock) {
		*why = std::string("its socket: ") + err->message;
		return 0;
	}
	held.release();
	const Known &k = g.known.at(app_id);
	auto p = std::make_shared<Provider>();
	p->id = app_id;
	p->manifest = k.file.manifest;
	p->digest = k.file.digest;
	p->adopted = g.next_adopted++;
	p->may_review = std::move(may_review);
	say("{}: registered through the Agent portal ({})", app_id, Approvals::name(k.state));
	unsigned number = p->adopted;
	connect(p, std::move(sock));
	changed();
	return number;
}

namespace {

std::shared_ptr<Provider> adopted(unsigned number) {
	if (number != 0)
		for (const auto &[id, p] : g.running)
			if (p->adopted == number)
				return p;
	return nullptr;
}

}  // namespace

bool providers_adopted_open(unsigned number) {
	return adopted(number) != nullptr;
}

void providers_adopted_close(unsigned number, const char *why) {
	auto p = adopted(number);
	if (!p)
		return;
	stop_one(p->id, why);
	say("{}: closed: {}", p->id, why);
	changed();
}

bool providers_refuse(const std::string &id, std::string *unsaved) {
	auto k = g.known.find(id);
	if (k == g.known.end())
		return false;
	g.approvals.refuse(id, k->second.file.digest);
	persist(unsaved);
	/* (a registering provider's token: no use any more, its hash gone) */
	g_unlink(token_path(id).c_str());
	k->second.state = Approvals::State::Refused;
	stop_one(id, "refused by the user");
	approval_lost(id);
	say("{}: refused", id);
	changed();
	return true;
}

void providers_stop() {
	if (g.service) {
		g_socket_service_stop(g.service.get());
		g_socket_listener_close(G_SOCKET_LISTENER(g.service.get()));
		g.service.reset();
	}
	g.registering.clear();
	g.held.clear();
	ui_providers_stop();
	for (auto &[id, k] : g.known)
		if (k.restart != 0)
			g_source_remove(k.restart);
	g.known.clear();
	auto all = std::exchange(g.running, {});
	for (auto &[id, p] : all)
		p->client->lost("the hub is ending");
	all.clear();
	desktop_tools_stop();
	ui_tools_stop();
	g_all.clear();
	g.started = false;
}

const std::vector<OfferedTool> &offered_tools() {
	/* (a few dozen tools: cheaper than keeping it current by hand) */
	g_all.clear();
	for (const auto &[id, p] : g.running)
		g_all.insert(g_all.end(), p->offered.begin(), p->offered.end());
	const auto &mine = desktop_tools();
	g_all.insert(g_all.end(), mine.begin(), mine.end());
	const auto &ui = ui_tools();
	g_all.insert(g_all.end(), ui.begin(), ui.end());
	return g_all;
}

void providers_start_desktop(bool capture, bool indicator, bool agent_ui, const Tunables &t) {
	desktop_tools_start(capture, indicator, t);
	/* Agent UI only with a compositor that keeps it from taking focus
	 * (its agent_ui capability: UiRequest). */
	if (agent_ui)
		ui_tools_start(t);
	else
		ui_tools_stop();
	changed();
}

json::Array providers_state() {
	json::Array out;
	static const char *order[] = {"read", "content", "ui", "act", "destroy", "capture", "input", "exec"};
	auto entry = [&](const std::string &id, const std::string &name, const char *state, bool connected,
			const auto &tools, const std::vector<std::string> &new_languages = {}, bool builtin = false,
			const std::string &icon = {}) {
		size_t n = 0, highest = 0;
		for (const auto &s : tools) {
			++n;
			for (size_t i = 0; i < std::size(order); ++i)
				if (s == order[i])
					highest = std::max(highest, i);
		}
		json::Object o{{"id", id}, {"name", name}, {"state", state},
				{"connected", connected}, {"tools", static_cast<double>(n)},
				{"highest", n > 0 ? order[highest] : ""}};
		/* (languages the user reads now that its translations weren't
		 * reviewed in: shown untranslated, until they are) */
		if (!new_languages.empty()) {
			json::Array langs;
			for (const std::string &l : new_languages)
				langs.push_back(l);
			o["new_languages"] = std::move(langs);
		}
		if (builtin)
			o["builtin"] = true;
		if (!icon.empty())
			o["icon"] = icon;  /* (the compositor's or the hub's own: nothing to approve) */
		out.push_back(std::move(o));
	};
	/* (the compositor's own: approved by being the compositor's) */
	for (const auto &[id, p] : g.running)
		if (p->compositor) {
			std::vector<std::string> s;
			for (const OfferedTool &t : p->offered)
				s.push_back(t.manifest.sensitivity);
			entry(id, p->manifest.name, "approved", p->sc != nullptr, s, {}, true, p->manifest.icon);
		}
	for (const auto &[id, k] : g.known) {
		std::vector<std::string> s;
		for (const auto &[name, tool] : k.file.manifest.tools)
			s.push_back(tool.sensitivity);
		/* (approved to run, its tools not yet reviewed: "review"; a UI
		 * provider has none: its kinds are what's approved) */
		bool ui = !k.file.manifest.ui_kinds.empty();
		if (ui)
			s.push_back("ui");
		bool review = !ui && k.state == Approvals::State::Approved && g.approvals.definitions(id).empty();
		entry(id, k.file.manifest.name, review ? "review" : Approvals::name(k.state),
				running(id) != nullptr || ui_providers_connected(id), s, k.new_languages, false,
				k.file.manifest.icon);
		if (ui) {  /* (the kinds it renders: what the user can pick it for) */
			json::Array kinds;
			for (const std::string &kind : k.file.manifest.ui_kinds)
				kinds.push_back(kind);
			std::get<json::Object>(out.back().v)["kinds"] = std::move(kinds);
		}
	}
	/* (the hub's own: approved by being the hub's) */
	if (!desktop_tools().empty())
		entry(std::string(kDesktopProvider), "The desktop", "approved", true,
				std::vector<std::string>{"capture"}, {}, true);
	if (!ui_tools().empty())
		entry(std::string(kUiProvider), "Agent UI", "approved", true,
				std::vector<std::string>{"ui"}, {}, true);
	return out;
}

void providers_on_change(std::function<void()> f) {
	g_on_change = std::move(f);
}

unsigned providers_call(const OfferedTool &t, const json::Object &args, McpClient::Done done,
		McpClient::Progress progress, const std::string &who, bool by_ask, const std::string &from,
		unsigned conn) {
	if (t.provider == kUiProvider) {
		unsigned h = ui_call(t, args, from, conn, std::move(done), std::move(progress));
		return h != 0 ? (h | kUiHandle) : 0;
	}
	if (t.provider == kDesktopProvider) {
		unsigned h = desktop_call(t, args, who, by_ask, std::move(done));
		return h != 0 ? (h | kDesktopHandle) : 0;
	}
	auto p = running(t.provider);
	if (!p || !p->client) {
		done(false, json::Object{{"code", -32603.0}, {"message", "its provider isn't connected"},
				{"not_sent", true}});
		return 0;
	}
	unsigned handle = g_next_handle++ & ~(kDesktopHandle | kUiHandle);
	auto wrapped = [handle, id = p->id, done = std::move(done)](bool ok, const json::Object &body) {
		g_handles.erase(handle);
		if (auto p = running(id))
			p->calls.erase(handle);
		done(ok, body);
	};
	std::vector<std::string> lines = p->client->call(t.tool, args, std::move(wrapped),
			std::move(progress));
	if (lines.empty())
		return 0;  /* (answered already: not ready) */
	p->calls[handle] = p->client->last_call();
	g_handles[handle] = p->id;
	send_lines(p.get(), std::move(lines));
	return handle;
}

void providers_cancel(unsigned handle) {
	if ((handle & kDesktopHandle) != 0) {
		desktop_cancel(handle & ~kDesktopHandle);
		return;
	}
	if ((handle & kUiHandle) != 0) {
		ui_cancel(handle & ~kUiHandle);
		return;
	}
	auto h = g_handles.find(handle);
	if (h == g_handles.end())
		return;
	auto p = running(h->second);
	if (!p)
		return;
	auto it = p->calls.find(handle);
	if (it == p->calls.end())
		return;
	/* (kept: its answer still comes, and ends it) */
	send_lines(p.get(), p->client->cancel(it->second));
}

}  // namespace wb::agent
