/*
 * Every call an agent makes (calls.hpp).
 */
#include "waybox/glib_ptr.hpp"
#include "calls.hpp"

#include <glib.h>

#include <chrono>
#include <deque>
#include <map>
#include <memory>
#include <unordered_set>
#include <unordered_map>
#include <algorithm>
#include <ctime>
#include <cerrno>
#include <sys/stat.h>

#include "asks.hpp"
#include "json_schema.hpp"
#include "hub_state.hpp"
#include "line_diff.hpp"
#include "providers.hpp"
#include "ui_tools.hpp"
#include "waybox/whole_chars.hpp"

namespace wb::agent {

namespace {

enum class State { Asking, AskWait, Waiting, Dispatched, CancellationRequested, Ended };

struct Call {
	std::string id;
	std::string flow;  /* the flow guard's reason to ask (its question), or "" */
	Caller who;
	OfferedTool tool;
	json::Object args;
	CallSink sink;          /* cleared once the agent's told, or gone */
	State state = State::Waiting;
	std::chrono::steady_clock::time_point received, dispatched;
	int64_t since_unix = 0;  /* received, for surfaces */
	unsigned handle = 0;
	guint timeout = 0, deadline = 0;
	bool high_impact = false;
	bool holds_slot = false;  /* from dispatch until the provider answers or goes */
	bool dropping = false;    /* ended, its cancel being sent (see unknown) */
	Level level = Level::Allow;
	std::string purpose;
	std::string decision = "allowed", why = "level";
	uint32_t question = 0;     /* the compositor's id, while asking */
	guint q_timeout = 0, q_progress = 0;
	/* A Replaces= tool's file as its question showed it: its digest, and
	 * the change shown ("read" false: not read, the arguments shown). */
	struct Replaced {
		bool read = false;
		std::string path, digest, diff;
		size_t added = 0, removed = 0;
	} replaced;
	/* An exec call's arguments kept in full beside the audit (made with
	 * its first line): the lines' "kept", or null. */
	mutable bool kept_done = false;
	mutable json::Value kept;
	void stop_question_timers() {
		if (q_timeout != 0)
			g_source_remove(q_timeout);
		if (q_progress != 0)
			g_source_remove(q_progress);
		q_timeout = q_progress = 0;
	}
	~Call() {
		if (timeout != 0)
			g_source_remove(timeout);
		if (deadline != 0)
			g_source_remove(deadline);
		stop_question_timers();
	}
};

struct Grant {
	std::string provider, tool, target;  /* target "" : any */
	std::chrono::steady_clock::time_point until;  /* max(): the session */
	std::string id, sensitivity, profile;  /* for surfaces: an id to revoke it by */
	int64_t until_unix = 0;       /* 0: the session */
};

/* One agent connection's questions. */
struct Asking {
	std::string up;                     /* the call asked about now */
	std::deque<std::string> behind;     /* calls waiting for it */
	std::deque<std::chrono::steady_clock::time_point> asked;  /* QuestionRate */
	std::vector<Grant> grants;
	/* Tools the user said to keep denying ("provider\ntool"), until when
	 * (unix seconds; 0: for the rest of the connection): denied unasked. */
	std::unordered_map<std::string, int64_t> stop_asking;
};

struct Calls {
	Tunables t;
	Audit *audit = nullptr;
	bool locked = false;
	std::unordered_map<std::string, std::unique_ptr<Call>> calls;
	std::deque<std::string> waiting;  /* (in order: the order they're run in) */
	/* What each agent connection has had data from (the flow guard's
	 * record, kept whether or not a rule uses it). */
	struct Flow {
		std::unordered_set<std::string> seen, providers;
		bool untrusted = false;
		bool lifted = false;  /* "this session" answered to the guard */
	};
	std::unordered_map<unsigned, Flow> flow;
	std::unordered_map<unsigned, size_t> by_agent;
	std::unordered_map<std::string, size_t> by_provider;
	std::unordered_map<unsigned, std::deque<std::chrono::steady_clock::time_point>> recent;  /* CallRate */
	std::unordered_map<unsigned, Asking> asking;
	std::unordered_map<uint32_t, std::string> questions;  /* compositor id → call */
	bool away = false;
	bool stopped = false;  /* the stop key: the compositor's AssistantsStopped */
	unsigned next = 1;
	/* Window grants: by the user's click on "Ask AI about this window". */
	struct WindowGrant : WindowGrantScope {
		std::string id, ask, app_id;
		int64_t since = 0;  /* Unix seconds */
		int64_t until_unix = 0;  /* 0: while the connection lasts */
		guint timer = 0;
	};
	std::vector<WindowGrant> window_grants;
	std::function<void()> on_window_grants;
};

Calls *g = nullptr;

bool high_impact(const OfferedTool &t) {
	const std::string &s = t.manifest.sensitivity;
	return s == "exec" || s == "destroy" || s == "capture" || s == "input" ||
			t.manifest.reach == "outside";
}

/* A call as surfaces see it: who called what, never its arguments. */
json::Object meta_of(const Call &c) {
	return json::Object{
		{"call", c.id}, {"agent", std::to_string(c.who.conn)}, {"profile", c.who.profile},
		{"provider", c.tool.provider}, {"tool", c.tool.tool},
		{"sensitivity", c.tool.manifest.sensitivity}, {"since", static_cast<double>(c.since_unix)},
	};
}

std::string sha256_of(const std::string &data) {
	wb::GCharPtr d(g_compute_checksum_for_data(G_CHECKSUM_SHA256,
			reinterpret_cast<const guchar *>(data.data()), data.size()));
	return d.get();
}

/* An exec call's arguments, kept in full beside the audit where AuditCut
 * would cut them (doc/agent-tools.md, "Kept in full"): what its lines
 * say of them ("kept"), or null when nothing was cut. */
json::Value kept_for(const Call &c, const std::unordered_set<std::string> &secrets) {
	json::Value full = g->audit->audit_args(c.args, secrets, false);
	if (g->audit->audit_args(c.args, secrets) == full)
		return {};
	std::string content = json::dump(full);
	auto bytes = static_cast<double>(content.size());
	std::string file = g->audit->keep(c.id, content);
	if (file.empty())
		return json::Object{{"incomplete", true}, {"bytes", bytes}};
	return json::Object{{"file", file}, {"sha256", sha256_of(content)}, {"bytes", bytes}};
}

json::Object line_for(const Call &c, const char *event) {
	std::unordered_set<std::string> secrets(c.tool.manifest.secret.begin(), c.tool.manifest.secret.end());
	json::Object agent{{"conn", static_cast<double>(c.who.conn)}, {"profile", c.who.profile}};
	if (!c.who.label.empty())
		agent["label"] = c.who.label;
	if (!c.who.claim.empty())
		agent["claim"] = c.who.claim;
	json::Object line{
		{"event", event}, {"call", c.id}, {"agent", std::move(agent)},
		{"provider", c.tool.provider}, {"tool", c.tool.tool}, {"name", c.tool.name},
		{"sensitivity", c.tool.manifest.sensitivity},
		{"args", g->audit != nullptr ? g->audit->audit_args(c.args, secrets) : json::Value()},
	};
	if (g->audit != nullptr && c.tool.manifest.sensitivity == "exec") {
		if (!c.kept_done) {
			c.kept_done = true;
			c.kept = kept_for(c, secrets);
		}
		if (!c.kept.is_null())
			line["kept"] = c.kept;
	}
	if (c.replaced.read)
		line["replaced"] = json::Object{{"file", c.replaced.path}, {"sha256", c.replaced.digest},
				{"added", static_cast<double>(c.replaced.added)},
				{"removed", static_cast<double>(c.replaced.removed)}};
	return line;
}

double ms_since(std::chrono::steady_clock::time_point t) {
	return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
}

/* A tool of a provider: two providers' tools may share a name. */
std::string tool_key(const OfferedTool &t) {
	return t.provider + "\n" + t.tool;
}

void release(Call &c);
void dispatch_waiting();
void record_flow(const Call &c);

/* The call's end, in the audit; the agent told (if it's still waiting to
 * be). */
void end(Call &c, const char *outcome, const char *why, json::Object extra = {}) {
	if (c.state == State::Ended)
		return;
	c.state = State::Ended;
	{
		json::Object e = meta_of(c);
		std::string w = why != nullptr ? why : c.why;
		e["outcome"] = outcome;
		e["message"] = hub_state_message(outcome, w);
		e["ended"] = static_cast<double>(g_get_real_time() / 1000000);
		hub_state_call_ended(e);
	}
	/* (its slot stays taken until the provider answers: see release) */
	if (g->audit != nullptr) {
		json::Object line = line_for(c, "call");
		line["decision"] = std::string(outcome) == "refused" ? "refused" : c.decision;
		line["outcome"] = outcome;
		line["why"] = why != nullptr ? why : c.why.c_str();
		line["ms"] = ms_since(c.received);
		for (auto &[k, v] : extra)
			line[k] = std::move(v);
		g->audit->write(std::move(line), c.high_impact);
	}
}

void erase(const std::string &id);

/* A slot, freed only when the provider is done with the call (it answered,
 * or went away): never at outcome unknown, so a provider that ignores
 * cancellation can't be sent more than MaxInFlight. */
void release(Call &c) {
	if (!c.holds_slot)
		return;
	c.holds_slot = false;
	if (g->by_agent[c.who.conn] > 0)
		--g->by_agent[c.who.conn];
	if (g->by_provider[c.tool.provider] > 0)
		--g->by_provider[c.tool.provider];
	/* (a slot is free: the next waiting call may go) */
	g_idle_add([](gpointer) -> gboolean {
		dispatch_waiting();
		return G_SOURCE_REMOVE;
	}, nullptr);
}

void erase(const std::string &id) {
	if (g == nullptr)
		return;
	auto it = g->calls.find(id);
	if (it == g->calls.end())
		return;
	release(*it->second);
	g->calls.erase(it);
}

/* Dispatched and no answer will come in time: outcome unknown. The
 * provider is asked to stop; an answer later is recorded, not sent.
 * `c` may be gone after: the hub's own providers (a capture, Agent UI)
 * answer a cancel at once, and a call's answer drops it. */
void unknown(Call &c, const char *why) {
	if (c.state != State::Dispatched && c.state != State::CancellationRequested)
		return;
	if (c.sink.complete)
		c.sink.complete(json::Object{
			{"content", json::Array{json::Object{{"type", "text"}, {"text", outcome_unknown_text(why)}}}},
			{"isError", true},
		});
	c.sink = {};
	end(c, "outcome-unknown", why);
	/* (kept for a late answer: dropped when it comes, or with the
	 * provider; one that comes from in here is only our own cancel's) */
	c.dropping = true;
	std::string id = c.id;
	providers_cancel(c.handle);
	if (auto it = g->calls.find(id); it != g->calls.end())
		it->second->dropping = false;
}

void deny(Call &c, const std::string &text, const char *outcome, const char *why);

gboolean on_timeout(gpointer data) {
	auto *id = static_cast<std::string *>(data);
	auto it = g != nullptr ? g->calls.find(*id) : decltype(g->calls)::iterator{};
	if (g != nullptr && it != g->calls.end()) {
		it->second->timeout = 0;
		unknown(*it->second, "CallTimeout");
	}
	return G_SOURCE_REMOVE;
}

gboolean on_deadline(gpointer data) {
	auto *id = static_cast<std::string *>(data);
	auto it = g != nullptr ? g->calls.find(*id) : decltype(g->calls)::iterator{};
	if (g != nullptr && it != g->calls.end()) {
		Call &c = *it->second;
		c.deadline = 0;
		if (c.state == State::Waiting)
			/* (never sent: its provider, or the agent, is at MaxInFlight
			 * still, with calls that don't end) */
			deny(c, "Refused: it waited too long for a free slot (CallDeadline): " + (c.tool.provider_name.empty()
					? c.tool.provider : c.tool.provider_name) + " is still busy with earlier calls. "
					"Nothing was done.", "refused", "busy");
		else
			unknown(c, "CallDeadline");
	}
	return G_SOURCE_REMOVE;
}

void arm_timeout(Call &c) {
	if (c.timeout != 0)
		g_source_remove(c.timeout);
	c.timeout = g_timeout_add_full(G_PRIORITY_DEFAULT, static_cast<guint>(g->t.call_timeout.count()),
			on_timeout, new std::string(c.id), [](gpointer d) { delete static_cast<std::string *>(d); });
}

/* CallDeadline from now: how long it may wait for a slot, then (anew, once
 * it's sent) how long its provider may take. */
void arm_deadline(Call &c) {
	if (c.deadline != 0)
		g_source_remove(c.deadline);
	c.deadline = g_timeout_add_full(G_PRIORITY_DEFAULT, static_cast<guint>(g->t.call_deadline.count()),
			on_deadline, new std::string(c.id), [](gpointer d) { delete static_cast<std::string *>(d); });
}

/* A Replaces= tool's file now: its digest ("absent": no file), or "" if
 * it can't be read. Its content in `text`. */
std::string replaced_digest(const std::string &path, std::string *text = nullptr) {
	struct stat st;
	if (stat(path.c_str(), &st) != 0)
		return errno == ENOENT ? "absent" : "";
	/* (a file far past what could be shown: not read) */
	if (!S_ISREG(st.st_mode) || static_cast<uint64_t>(st.st_size) > 16 * 1024 * 1024)
		return "";
	gchar *data = nullptr;
	gsize len = 0;
	if (!g_file_get_contents(path.c_str(), &data, &len, nullptr))
		return "";
	std::string s(data, len);
	g_free(data);
	if (text != nullptr)
		*text = s;
	return sha256_of(s);
}

void dispatch(Call &c) {
	c.high_impact = high_impact(c.tool);
	/* Run against what its question showed, or not at all. */
	if (c.replaced.read && replaced_digest(c.replaced.path) != c.replaced.digest) {
		deny(c, "Refused: " + c.replaced.path + " changed after the user was shown the change, so "
				"what they approved isn't what this would do. Nothing was done; read the file again "
				"if you still mean to change it.", "refused", "file-changed");
		return;
	}
	/* Recorded, synced, before it's sent: if it can't be, it isn't sent. */
	if (c.high_impact && g->audit != nullptr && !g->audit->write(line_for(c, "intent"), true)) {
		g_printerr("waybox-agent-hub: the audit couldn't record a call's intent (%s): refused\n",
				g->audit->error().c_str());
		deny(c, "Refused: the audit couldn't record this call before it ran (" + g->audit->error() +
				"), and calls like it run only once recorded. Nothing was done.", "refused", "audit");
		return;
	}
	c.state = State::Dispatched;
	c.dispatched = std::chrono::steady_clock::now();
	hub_state_call_started(meta_of(c));
	++g->by_agent[c.who.conn];
	++g->by_provider[c.tool.provider];
	c.holds_slot = true;
	arm_timeout(c);
	arm_deadline(c);
	std::string id = c.id;
	/* (its answer may come at once, ending the call: the handle is then
	 * kept only if the call still is) */
	unsigned handle = providers_call(c.tool, c.args,
			[id](bool ok, const json::Object &body) {
				if (g == nullptr)
					return;
				auto it = g->calls.find(id);
				if (it == g->calls.end())
					return;
				Call &c = *it->second;
				bool lost = body.contains("lost");
				if (body.contains("not_sent")) {
					/* Never sent (its provider isn't there or ready): refused. */
					if (c.state != State::Ended) {
						if (c.sink.fail)
							c.sink.fail(-32603, body.count("message") && body.at("message").string()
									? *body.at("message").string() : "its provider isn't ready");
						c.sink = {};
						release(c);  /* (never sent: nothing holds it) */
						c.state = State::Ended;
						if (g->audit != nullptr) {
							json::Object line = line_for(c, "call");
							line["decision"] = "refused";
							line["outcome"] = "refused";
							line["why"] = "provider";
							g->audit->write(std::move(line), c.high_impact);
						}
					}
					/* (erased by calls_begin's caller path, or here) */
					g_idle_add([](gpointer d) -> gboolean {
						std::unique_ptr<std::string> id(static_cast<std::string *>(d));
						erase(*id);
						return G_SOURCE_REMOVE;
					}, new std::string(id));
					return;
				}
				if (c.state == State::Ended) {
					/* Late: after the agent was told. Recorded, not sent. */
					if (!lost && !c.dropping && g->audit != nullptr) {
						json::Object line = line_for(c, "late");
						line.erase("args");
						line["ms"] = ms_since(c.received);
						g->audit->write(std::move(line));
					}
					erase(id);
					return;
				}
				if (lost) {
					/* Dispatched, and its answer won't come. */
					unknown(c, "the provider went away");
					erase(id);
					return;
				}
				json::Object extra;
				if (ok) {
					extra["result"] = json::Object{{"bytes", static_cast<double>(json::dump(body).size())}};
					if (c.sink.complete) {
						c.sink.complete(body);
						record_flow(c);  /* (what reached the agent) */
					}
				} else {
					/* (its text may echo the arguments: their secrets redacted) */
					std::unordered_set<std::string> secrets(c.tool.manifest.secret.begin(),
							c.tool.manifest.secret.end());
					extra["error"] = json::Object{{"message", Audit::audit_text(
							body.count("message") && body.at("message").string()
									? *body.at("message").string() : "", c.args, secrets)}};
					if (c.sink.fail) {
						/* (its message the provider's: recorded first) */
						record_flow(c);
						c.sink.fail(body.count("code") && body.at("code").number()
								? static_cast<int>(*body.at("code").number()) : -32603,
								body.count("message") && body.at("message").string()
										? *body.at("message").string() : "the call failed");
					}
				}
				const char *outcome = c.state == State::CancellationRequested ? "cancellation-requested" : "completed";
				c.sink = {};
				end(c, outcome, nullptr, std::move(extra));
				erase(id);
			},
			[id](double progress, const json::Value &total, const std::string &message) {
				if (g == nullptr)
					return;
				auto it = g->calls.find(id);
				if (it == g->calls.end() || it->second->state == State::Ended)
					return;
				/* Heard from: CallTimeout starts again (CallDeadline doesn't). */
				arm_timeout(*it->second);
				if (it->second->sink.progress) {
					/* (a note the provider wrote: recorded first, as a result is) */
					if (!message.empty())
						record_flow(*it->second);
					it->second->sink.progress(progress, total, message);
				}
			},
			c.who.binding_label,  /* (the indicator's name for it: its binding's label) */
			c.why == "ask",       /* (an ask's window grant: a private window it may take) */
			c.who.claim,          /* (what it calls itself: Agent UI shows it) */
			c.who.conn);          /* (whose: Agent UI's outputs are an agent's own) */
	if (auto it = g->calls.find(id); it != g->calls.end())
		it->second->handle = handle;
}

bool may_run(const Call &c) {
	return g->by_agent[c.who.conn] < g->t.max_in_flight &&
			g->by_provider[c.tool.provider] < g->t.max_in_flight;
}

/* Every waiting call that has a slot, in order: one whose agent or
 * provider is at MaxInFlight holds back only its own, never the others
 * behind it. */
void dispatch_waiting() {
	if (g == nullptr)
		return;
	std::erase_if(g->waiting, [](const std::string &id) {
		auto c = g->calls.find(id);
		return c == g->calls.end() || c->second->state != State::Waiting;
	});
	/* (looked for anew each time: sending one may end it at once, and
	 * bring others in line) */
	for (;;) {
		auto it = std::ranges::find_if(g->waiting, [](const std::string &id) {
			auto c = g->calls.find(id);
			return c != g->calls.end() && c->second->state == State::Waiting && may_run(*c->second);
		});
		if (it == g->waiting.end())
			return;
		std::string id = *it;
		g->waiting.erase(it);
		dispatch(*g->calls.at(id));
	}
}

constexpr const char *kLockedText = "the screen is locked: nothing is read or done until it's unlocked";

/* A call that got as far as waiting when the screen locked: answered as
 * one made while it's locked. */
void refuse_locked(Call &c) {
	std::string id = c.id;
	if (c.sink.fail)
		c.sink.fail(-32603, kLockedText);
	c.sink = {};
	end(c, "refused", "locked");
	erase(id);
}

/* Run once allowed: a slot now, or in line for one. (`c` may be gone
 * after: answered already.) */
void admit(Call &c) {
	if (g->locked) {
		refuse_locked(c);
		return;
	}
	c.state = State::Waiting;
	arm_deadline(c);
	g->waiting.push_back(c.id);
	dispatch_waiting();
}

/* What a grant or a question is scoped to: destroy's target window. */
std::string target_of(const Call &c) {
	if (c.tool.manifest.sensitivity != "destroy")
		return {};
	auto it = c.args.find("window");
	return it != c.args.end() && it->second.string() ? *it->second.string() : std::string();
}

/* The flow guard (doc/agent-tools.md, "Where data comes from"): a tool that
 * reaches out (Reach=outside; exec and input always do), called by a
 * connection that has had untrusted text, content or capture, is asked
 * about whatever its level, until the user answers "this session". The
 * reason, for the question; "" when it doesn't apply. */
/* What reached the agent from a provider, for the flow guard: a result, an
 * error's message or a progress note (each the provider's own text, as
 * much as its result). */
void record_flow(const Call &c) {
	auto &f = g->flow[c.who.conn];
	f.seen.insert(c.tool.manifest.sensitivity);
	f.providers.insert(c.tool.provider);
	if (c.tool.manifest.untrusted)
		f.untrusted = true;
	hub_state_changed();
}

std::string flow_reason(const Call &c) {
	const std::string &s = c.tool.manifest.sensitivity;
	if (!(c.tool.manifest.reach == "outside" || s == "exec" || s == "input"))
		return {};
	auto it = g->flow.find(c.who.conn);
	if (it == g->flow.end() || it->second.lifted)
		return {};
	const auto &f = it->second;
	if (f.seen.contains("capture"))
		return "This assistant has seen the screen, and this can send things out.";
	if (f.seen.contains("content"))
		return "This assistant has read window contents, and this can send things out.";
	if (f.untrusted)
		return "This assistant has read text other programs control (window titles, app ids), "
				"and this can send things out.";
	return {};
}

/* A call no grant covers, answered once at a time: its tool's OnceOnly
 * argument set (kill_window's force). */
bool once_only(const Call &c) {
	const std::string &arg = c.tool.manifest.once_only;
	if (arg.empty())
		return false;
	auto it = c.args.find(arg);
	return it != c.args.end() && it->second.boolean() != nullptr && *it->second.boolean();
}

/* The window a call names (its "window" argument), or "". */
std::string window_of(const Call &c) {
	auto it = c.args.find("window");
	return it != c.args.end() && it->second.string() ? *it->second.string() : std::string();
}

/* A window grant covers it: content or capture, on that window, for this
 * connection or its binding, still in time. */
bool window_covered(const Call &c) {
	if (!window_grant_tool(c.tool))
		return false;
	std::string w = window_of(c);
	auto now = std::chrono::steady_clock::now();
	return std::ranges::any_of(g->window_grants, [&](const Calls::WindowGrant &gr) {
		return window_grant_covers(gr, w, c.who.conn, c.who.binding_id, now);
	});
}

/* Window grants gone (expired, revoked, their connection left): agents
 * told their tools changed. */
void window_grants_changed() {
	hub_state_changed();
	if (g->on_window_grants)
		g->on_window_grants();
}

void drop_window_grants(auto &&pred) {
	size_t n = std::erase_if(g->window_grants, [&](Calls::WindowGrant &gr) {
		if (!pred(gr))
			return false;
		if (gr.timer != 0)
			g_source_remove(gr.timer);
		return true;
	});
	if (n > 0)
		window_grants_changed();
}

bool covered(const Call &c) {
	if (once_only(c))
		return false;
	auto it = g->asking.find(c.who.conn);
	if (it == g->asking.end())
		return false;
	auto now = std::chrono::steady_clock::now();
	std::string target = target_of(c);
	return std::ranges::any_of(it->second.grants, [&](const Grant &gr) {
		/* (a grant with no tool: all of its provider's, Agent UI's in "safe") */
		return gr.provider == c.tool.provider && (gr.tool.empty() || gr.tool == c.tool.tool) &&
				(gr.target.empty() || gr.target == target) && now < gr.until;
	});
}

void next_question(unsigned conn);

/* Not run: the agent told why, as a tool error it understands. */
void deny(Call &c, const std::string &text, const char *outcome, const char *why) {
	std::string id = c.id;
	unsigned conn = c.who.conn;
	bool was_up = c.state == State::Asking;
	if (c.sink.complete)
		c.sink.complete(json::Object{
			{"content", json::Array{json::Object{{"type", "text"}, {"text", text}}}},
			{"isError", true},
		});
	c.sink = {};
	end(c, outcome, why);
	erase(id);
	if (was_up)
		next_question(conn);
}

/* The arguments as shown: secrets as placeholders with their length. */
json::Value shown_value(const OfferedTool &t, const std::string &key, const json::Value &v) {
	if (std::ranges::find(t.manifest.secret, key) != t.manifest.secret.end()) {
		size_t n = v.string() != nullptr ? v.string()->size() : json::dump(v).size();
		return json::Value("<secret, " + std::to_string(n) + " characters>");
	}
	return v;
}

json::Object question_for(const Call &c) {
	const std::string &s = c.tool.manifest.sensitivity;
	json::Array summary, scopes;
	std::string arguments = "{";
	bool first = true;
	for (const auto &[k, v] : c.args) {
		std::string val = json::dump(shown_value(c.tool, k, v));
		if (c.replaced.read && k == c.tool.manifest.replaces_arg)
			val = "(the new " + c.replaced.path + ": " + std::to_string(c.replaced.added) + " lines added, " +
					std::to_string(c.replaced.removed) + " removed; the change below)";
		std::string line = k + ": " + val;
		if (line.size() > 160)
			line = std::string(wb::whole_chars(line, 157)) + "\xe2\x80\xa6";
		summary.push_back(line);
		arguments += std::string(first ? "\n" : ",\n") + "  " + json::dump(json::Value(k)) + ": " + val;
		first = false;
	}
	arguments += first ? "}" : "\n}";
	if (c.replaced.read)
		arguments += "\n\n" + (c.replaced.diff.empty() ? "(no change: the file is already this)\n" : c.replaced.diff);
	scopes.push_back("once");
	if (!c.flow.empty() && !once_only(c)) {
		scopes.push_back("session");  /* (the flow, not the command: lifted for the session) */
	} else if (s != "exec" && s != "ui" && !once_only(c)) {
		scopes.push_back("session");
		scopes.push_back("timed");
	}
	wb::GCharPtr digest(g_compute_checksum_for_string(G_CHECKSUM_SHA256, json::dump(c.args).c_str(), -1));
	json::Object q{
		{"profile", c.who.profile}, {"label", c.who.label}, {"agent_claim", c.who.claim},
		{"provider", c.tool.provider_name.empty() ? c.tool.provider : c.tool.provider_name},
		{"provider_id", c.tool.provider}, {"tool", c.tool.tool}, {"sensitivity", s},
		{"tool_title", c.tool.manifest.title_for(providers_shown_languages(c.tool.provider))},
		{"summary", summary}, {"arguments", arguments},
		{"digest", std::string("sha256:") + digest.get()},
		{"expanded", s == "exec" || s == "destroy" || s == "input" || c.tool.manifest.reach == "outside"},
		{"scopes", scopes},
		{"timed_for", static_cast<double>(g->t.timed_grant.count() / 1000)},
		{"input_pause_ms", static_cast<double>(g->t.input_pause.count())},
	};
	if (!c.purpose.empty())
		q["agent_purpose"] = c.purpose;
	if (!c.flow.empty())
		q["reason"] = c.flow;
	std::string target = target_of(c);
	if (!target.empty())
		q["window"] = target;
	return q;
}

gboolean on_question_timeout(gpointer data) {
	auto *id = static_cast<std::string *>(data);
	auto it = g != nullptr ? g->calls.find(*id) : decltype(g->calls)::iterator{};
	if (g != nullptr && it != g->calls.end() && it->second->state == State::Asking) {
		Call &c = *it->second;
		c.q_timeout = 0;
		compositor_close_question(c.question);
		g->questions.erase(c.question);
		c.decision = "asked-denied";
		deny(c, "No answer from the user in time; nothing was done.", "denied", "timeout");
	}
	return G_SOURCE_REMOVE;
}

gboolean on_question_progress(gpointer data) {
	auto *id = static_cast<std::string *>(data);
	auto it = g != nullptr ? g->calls.find(*id) : decltype(g->calls)::iterator{};
	if (g != nullptr && it != g->calls.end() && it->second->state == State::Asking &&
			it->second->sink.progress) {
		it->second->sink.progress(0, json::Value(), "waiting for the user's answer");
		return G_SOURCE_CONTINUE;
	}
	if (g != nullptr && it != g->calls.end())
		it->second->q_progress = 0;
	return G_SOURCE_REMOVE;
}

void ask(Call &c) {
	Asking &a = g->asking[c.who.conn];
	auto now = std::chrono::steady_clock::now();
	while (!a.asked.empty() && now - a.asked.front() > std::chrono::minutes(1))
		a.asked.pop_front();
	if (a.asked.size() >= g->t.question_rate) {
		deny(c, "Too many questions: at most " + std::to_string(g->t.question_rate) +
				" a minute (QuestionRate); nothing was done.", "refused", "question-rate");
		return;
	}
	a.asked.push_back(now);
	a.up = c.id;
	c.state = State::Asking;
	hub_state_changed();
	if (g->audit != nullptr) {
		json::Object line = line_for(c, "question");
		g->audit->write(std::move(line));
	}
	std::string id = c.id;
	compositor_ask(question_for(c), [id](uint32_t qid) {
		if (g == nullptr)
			return;
		auto it = g->calls.find(id);
		if (it == g->calls.end()) {
			/* Gone while it was being asked (cancelled, its agent gone, timed
			 * out): its card mustn't stay up. */
			if (qid != 0)
				compositor_close_question(qid);
			return;
		}
		Call &c = *it->second;
		if (qid == 0) {
			deny(c, "The question couldn't be shown; nothing was done.", "denied", "no-question");
			return;
		}
		c.question = qid;
		g->questions[qid] = id;
	});
	auto free_id = [](gpointer d) { delete static_cast<std::string *>(d); };
	c.q_timeout = g_timeout_add_full(G_PRIORITY_DEFAULT,
			static_cast<guint>(g->t.question_timeout.count()), on_question_timeout,
			new std::string(id), free_id);
	c.q_progress = g_timeout_add_full(G_PRIORITY_DEFAULT,
			static_cast<guint>(g->t.progress_interval.count()), on_question_progress,
			new std::string(id), free_id);
}

/* A call at "ask": granted, denied, refused, waiting, or asked. */
void decide(Call &c) {
	if (covered(c) && c.flow.empty()) {
		c.why = "grant";
		admit(c);
		return;
	}
	Asking &a = g->asking[c.who.conn];
	if (auto it = a.stop_asking.find(tool_key(c.tool)); it != a.stop_asking.end()) {
		if (it->second == 0 || it->second > static_cast<int64_t>(time(nullptr))) {
			deny(c, it->second == 0 ? "The user asked not to be asked about this tool again; nothing was done."
					: "The user asked not to be asked about this tool for a while; nothing was done.",
					"denied", "stop-asking");
			return;
		}
		a.stop_asking.erase(it);  /* (its time over: asked again) */
	}
	if (g->away) {
		deny(c, "The user is away; nothing was done.", "denied", "away");
		return;
	}
	/* A file replaced: read now, its change what's shown (and measured). */
	c.replaced = {};
	const std::string &arg = c.tool.manifest.replaces_arg;
	auto content = c.args.find(arg);
	size_t shown = json::dump(c.args).size();
	if (!arg.empty() && content != c.args.end() && content->second.string() != nullptr) {
		std::string path = replaces_file(c.tool.manifest), before;
		std::string digest = path.empty() ? "" : replaced_digest(path, &before);
		if (!digest.empty()) {
			LineDiff d = line_diff(before, *content->second.string(), path);
			c.replaced = {true, path, digest, d.text, d.added, d.removed};
			json::Object rest = c.args;
			rest.erase(arg);
			shown = json::dump(rest).size() + d.text.size();
		}
	}
	if (shown > g->t.max_shown_args) {
		deny(c, c.replaced.read ? "The change is too long to show the user (MaxShownArgs); nothing was done."
				: "The arguments are too long to show the user (MaxShownArgs); nothing was done.",
				"refused", "too-long");
		return;
	}
	if (!a.up.empty()) {
		c.state = State::AskWait;
		a.behind.push_back(c.id);
		return;
	}
	ask(c);
}

/* The question this connection had up is done: the next in line, decided
 * anew (a grant may cover it now). */
void next_question(unsigned conn) {
	auto it = g->asking.find(conn);
	if (it == g->asking.end())
		return;
	Asking &a = it->second;
	a.up.clear();
	while (a.up.empty() && !a.behind.empty()) {
		std::string id = a.behind.front();
		a.behind.pop_front();
		auto c = g->calls.find(id);
		if (c != g->calls.end() && c->second->state == State::AskWait)
			decide(*c->second);
	}
}

}  // namespace

std::string outcome_unknown_text(const std::string &why) {
	return "This call may or may not have taken effect: check before doing it again. (Its outcome "
			"is unknown: " + why + ".)";
}

void calls_init(const Tunables &t, Audit *audit) {
	calls_stop();
	g = new Calls;
	g->t = t;
	g->audit = audit;
}

void calls_stop() {
	Calls *c = g;
	g = nullptr;
	if (c != nullptr)
		for (const auto &w : c->window_grants)
			if (w.timer != 0)
				g_source_remove(w.timer);
	delete c;
}

void calls_set_locked(bool locked) {
	if (g == nullptr)
		return;
	g->locked = locked;
	if (!locked)
		return;
	/* Allowed, or about to be asked about, but not sent yet: refused, as
	 * new ones are. (Its question, if one is up, the compositor closes.) */
	std::vector<std::string> ids;
	for (const auto &[id, c] : g->calls)
		if (c->state == State::Waiting || c->state == State::AskWait)
			ids.push_back(id);
	for (const std::string &id : ids)
		if (auto it = g->calls.find(id); it != g->calls.end())
			refuse_locked(*it->second);
}

void calls_provider_changed(const std::string &provider) {
	if (g == nullptr)
		return;
	size_t grants = 0;
	for (auto &[conn, a] : g->asking) {
		grants += std::erase_if(a.grants, [&](const Grant &gr) { return gr.provider == provider; });
		std::erase_if(a.stop_asking, [&](const auto &s) { return s.first.starts_with(provider + "\n"); });
	}
	if (grants > 0 && g->audit != nullptr)
		g->audit->write(json::Object{{"event", "revoke"}, {"provider", provider},
				{"grants", static_cast<double>(grants)}, {"why", "approval"}}, true);
	/* Its calls not sent yet, for the tool as it was: refused. Those
	 * waiting first, so closing a question doesn't ask the next. */
	std::vector<std::string> waiting, up;
	for (const auto &[id, c] : g->calls)
		if (c->tool.provider == provider) {
			if (c->state == State::AskWait || c->state == State::Waiting)
				waiting.push_back(id);
			else if (c->state == State::Asking)
				up.push_back(id);
		}
	waiting.insert(waiting.end(), up.begin(), up.end());
	for (const std::string &id : waiting) {
		auto it = g->calls.find(id);
		if (it == g->calls.end())
			continue;
		Call &c = *it->second;
		if (c.state == State::Asking && c.question != 0) {
			compositor_close_question(c.question);
			g->questions.erase(c.question);
		}
		deny(c, "Refused: the user's approval of this tool's provider changed meanwhile. Nothing was done.",
				"refused", "approval");
	}
	if (grants > 0 || !waiting.empty())
		hub_state_changed();
}

void calls_refused(const Caller &who, const OfferedTool &tool, const json::Object &args,
		const std::string &why) {
	if (g == nullptr || g->audit == nullptr)
		return;
	Call c;
	c.id = "c-" + std::to_string(g->next++);
	c.who = who;
	c.tool = tool;
	c.args = args;
	c.received = std::chrono::steady_clock::now();
	end(c, "refused", why.c_str());
}

std::string calls_begin(const Caller &who, const OfferedTool &tool, const json::Object &args,
		CallSink sink, Level level, const std::string &purpose) {
	auto c = std::make_unique<Call>();
	/* An id the audit's lines share: unique for this hub, and across its
	 * restarts (a random part). */
	c->id = "c-" + std::to_string(g_random_int() & 0xffff) + "-" + std::to_string(g->next++);
	c->who = who;
	c->tool = tool;
	c->args = args;
	c->sink = std::move(sink);
	c->received = std::chrono::steady_clock::now();
	c->since_unix = g_get_real_time() / 1000000;
	c->level = level;
	c->purpose = purpose;
	std::string id = c->id;
	/* Refused before anything's sent: while locked, past CallRate. */
	auto refuse = [&](const char *why, const std::string &text, int code = -32603) {
		if (c->sink.fail)
			c->sink.fail(code, text);
		c->sink = {};
		end(*c, "refused", why);
	};
	if (g->locked) {
		refuse("locked", kLockedText);
		return id;
	}
	/* Stopped: only reading, until the user resumes. */
	if (g->stopped && tool.manifest.sensitivity != "read" && tool.manifest.sensitivity != "content") {
		if (c->sink.complete)
			c->sink.complete(json::Object{
				{"content", json::Array{json::Object{{"type", "text"}, {"text",
						"Stopped by the user (the stop key): only reading is allowed until they "
						"resume. Nothing was done."}}}},
				{"isError", true},
			});
		c->sink = {};
		end(*c, "refused", "stopped");
		return id;
	}
	auto &recent = g->recent[who.conn];
	auto now = c->received;
	while (!recent.empty() && now - recent.front() > std::chrono::minutes(1))
		recent.pop_front();
	if (recent.size() >= g->t.call_rate) {
		refuse("rate", "too many calls: at most " + std::to_string(g->t.call_rate) +
				" a minute (CallRate)");
		return id;
	}
	recent.push_back(now);
	/* The arguments against the tool's input schema (the pinned one, for
	 * another program's provider): a call that doesn't fit is refused,
	 * never sent. */
	if (auto schema = tool.definition.find("inputSchema"); schema != tool.definition.end())
		if (auto why = schema_mismatch(schema->second, json::Value(args))) {
			refuse("schema", "The arguments don't fit the tool's input schema (" + *why +
					"); nothing was done.", -32602);  /* (JSON-RPC's invalid params) */
			return id;
		}
	Call &ref = *c;
	g->calls[id] = std::move(c);
	ref.flow = flow_reason(ref);
	/* The user's click on that window: allowed unasked, whatever the
	 * profile has it at (the flow guard still asks for what reaches out). */
	if (window_covered(ref) && ref.flow.empty()) {
		ref.why = "ask";
		admit(ref);
		return id;
	}
	/* Offered only for a window grant (the profile has it off): any other
	 * window is refused, not asked about (a question would raise it). */
	if (level == Level::Off) {
		if (ref.sink.fail)
			ref.sink.fail(-32603, "Only the window the user asked about can be read or captured "
					"(the profile has this off otherwise); nothing was done.");
		ref.sink = {};
		end(ref, "refused", "not-the-window");
		return id;
	}
	if (level == Level::Ask || !ref.flow.empty())
		decide(ref);
	else
		admit(ref);
	return id;
}

void calls_answered(uint32_t question, const std::string &answer, const AnswerDetails &d) {
	if (g == nullptr)
		return;
	auto q = g->questions.find(question);
	if (q == g->questions.end())
		return;
	std::string id = q->second;
	g->questions.erase(q);
	auto it = g->calls.find(id);
	if (it == g->calls.end() || it->second->state != State::Asking)
		return;
	Call &c = *it->second;
	c.stop_question_timers();
	unsigned conn = c.who.conn;
	if (answer == "once" || answer == "session" || answer == "timed") {
		c.decision = "asked-allowed";
		c.why = "asked";
		if (!c.flow.empty()) {
			c.why = "flow-guard";  /* (asked because of it) */
			if (answer == "session")
				g->flow[conn].lifted = true;
		}
		bool grantable = c.flow.empty() || (c.level == Level::Ask &&
				c.tool.manifest.sensitivity != "exec" && c.tool.manifest.sensitivity != "ui");
		if (answer != "once" && !once_only(c) && grantable) {
			auto until = std::chrono::steady_clock::time_point::max();
			if (answer == "timed") {
				auto left = d.until > 0 ? d.until - static_cast<int64_t>(time(nullptr))
						: g->t.timed_grant.count() / 1000;
				until = std::chrono::steady_clock::now() + std::chrono::seconds(std::max<int64_t>(left, 0));
			}
			Grant gr;
			gr.provider = c.tool.provider;
			gr.tool = c.tool.tool;
			gr.target = target_of(c);
			gr.until = until;
			gr.profile = c.who.profile;
			gr.id = "g-" + std::to_string(g->next++);
			gr.sensitivity = c.tool.manifest.sensitivity;
			if (answer == "timed")
				gr.until_unix = g_get_real_time() / 1000000 +
						std::chrono::duration_cast<std::chrono::seconds>(
								until - std::chrono::steady_clock::now()).count();
			g->asking[conn].grants.push_back(std::move(gr));
			hub_state_changed();
			if (g->audit != nullptr) {
				json::Object line = line_for(c, "grant");
				line["scope"] = answer;
				line.erase("args");
				g->audit->write(std::move(line), true);
			}
		}
		/* Agent UI, asked about ("safe"): once per connection, so its next
		 * requests show unasked (they never take focus, and are marked). */
		if (c.tool.manifest.sensitivity == "ui" && c.level == Level::Ask && c.flow.empty() &&
				!covered(c)) {
			Grant gr;
			gr.provider = c.tool.provider;
			gr.until = std::chrono::steady_clock::time_point::max();
			gr.profile = c.who.profile;
			gr.id = "g-" + std::to_string(g->next++);
			gr.sensitivity = "ui";
			g->asking[conn].grants.push_back(std::move(gr));
			hub_state_changed();
			if (g->audit != nullptr) {
				json::Object line = line_for(c, "grant");
				line["scope"] = "connection";
				line.erase("args");
				g->audit->write(std::move(line), true);
			}
		}
		admit(c);
		next_question(conn);
		return;
	}
	c.decision = "asked-denied";
	if (d.stop_asking)
		g->asking[conn].stop_asking[tool_key(c.tool)] = d.stop_until;
	deny(c, d.closed.empty() ? "The user declined this call; nothing was done."
			: "The question was closed (" + d.closed + "); nothing was done.", "denied",
			d.closed.empty() ? "asked" : d.closed.c_str());
}

json::Array calls_grants_state() {
	json::Array out;
	if (g == nullptr)
		return out;
	auto now = std::chrono::steady_clock::now();
	for (const auto &[conn, a] : g->asking)
		for (const Grant &gr : a.grants) {
			if (now >= gr.until)
				continue;
			out.push_back(json::Object{{"id", gr.id}, {"agent", std::to_string(conn)},
					{"profile", gr.profile}, {"provider", gr.provider}, {"tool", gr.tool},
					{"sensitivity", gr.sensitivity}, {"until", static_cast<double>(gr.until_unix)}});
		}
	for (const auto &w : g->window_grants) {
		if (now >= w.until)
			continue;
		json::Object o{{"id", w.id}, {"window", w.window}, {"app_id", w.app_id}, {"ask", w.ask},
				{"sensitivity", "content, capture"}, {"until", static_cast<double>(w.until_unix)},
				{"since", static_cast<double>(w.since)}};
		if (w.conn != 0)
			o["agent"] = std::to_string(w.conn);
		else
			o["binding"] = w.binding;
		out.push_back(std::move(o));
	}
	return out;
}

json::Array calls_active_state() {
	json::Array out;
	if (g != nullptr)
		for (const auto &[id, c] : g->calls)
			if (c->state == State::Dispatched || c->state == State::CancellationRequested)
				out.push_back(meta_of(*c));
	return out;
}

json::Array calls_pending_state() {
	json::Array out;
	if (g != nullptr)
		for (const auto &[id, c] : g->calls)
			if (c->state == State::Asking || c->state == State::AskWait)
				out.push_back(meta_of(*c));
	return out;
}

bool calls_revoke(const std::string &grant) {
	if (g == nullptr)
		return false;
	if (std::ranges::any_of(g->window_grants, [&](const auto &w) { return w.id == grant; })) {
		drop_window_grants([&](const Calls::WindowGrant &w) { return w.id == grant; });
		return true;
	}
	for (auto &[conn, a] : g->asking) {
		auto n = std::erase_if(a.grants, [&](const Grant &gr) { return gr.id == grant; });
		if (n > 0)
			return true;
	}
	return false;
}

size_t calls_revoke_all() {
	size_t n = 0;
	if (g == nullptr)
		return n;
	for (auto &[conn, a] : g->asking) {
		n += a.grants.size();
		a.grants.clear();
	}
	n += g->window_grants.size();
	drop_window_grants([](const Calls::WindowGrant &) { return true; });
	return n;
}

void calls_set_away(bool away) {
	if (g != nullptr)
		g->away = away;
}

bool calls_stopped() {
	return g != nullptr && g->stopped;
}

void calls_set_stopped(bool stopped) {
	if (g == nullptr || g->stopped == stopped)
		return;
	g->stopped = stopped;
	if (!stopped) {
		if (g->audit != nullptr)
			g->audit->write(json::Object{{"event", "stop"}, {"what", "resumed"}}, true);
		return;
	}
	/* Every call ends: those not sent refused; those sent asked to stop,
	 * their outcome unknown (a cancellation is a request). The compositor
	 * has closed its questions (no answers come for them). Calls waiting
	 * first, so ending a question doesn't ask the next. */
	std::vector<std::string> ids;
	for (const auto &[id, c] : g->calls)
		if (c->state == State::AskWait || c->state == State::Waiting)
			ids.push_back(id);
	for (const auto &[id, c] : g->calls)
		if (c->state == State::Asking || c->state == State::Dispatched)
			ids.push_back(id);
	size_t ended = 0;
	for (const std::string &id : ids) {
		auto it = g->calls.find(id);
		if (it == g->calls.end())
			continue;
		Call &c = *it->second;
		++ended;
		if (c.state == State::Dispatched) {
			unknown(c, "stopped");
			continue;
		}
		if (c.state == State::Asking) {
			g->questions.erase(c.question);
			c.question = 0;
		}
		std::erase(g->asking[c.who.conn].behind, id);
		std::erase(g->waiting, id);
		deny(c, "Stopped by the user (the stop key). Nothing was done.", "refused", "stopped");
	}
	/* Grants revoked; no question is up. */
	size_t grants = 0;
	for (auto &[conn, a] : g->asking) {
		grants += a.grants.size();
		a.grants.clear();
		a.up.clear();
		a.behind.clear();
	}
	grants += g->window_grants.size();
	drop_window_grants([](const Calls::WindowGrant &) { return true; });
	hub_state_changed();
	if (g->audit != nullptr)
		g->audit->write(json::Object{{"event", "stop"}, {"what", "stopped"},
				{"calls", static_cast<double>(ended)}, {"grants", static_cast<double>(grants)}}, true);
}

void calls_cancel(const std::string &id) {
	if (g == nullptr)
		return;
	auto it = g->calls.find(id);
	if (it == g->calls.end())
		return;
	Call &c = *it->second;
	c.sink = {};  /* (no answer goes to an agent that cancelled) */
	if (c.state == State::Asking || c.state == State::AskWait) {
		bool up = c.state == State::Asking;
		unsigned conn = c.who.conn;
		if (up && c.question != 0) {
			compositor_close_question(c.question);
			g->questions.erase(c.question);
		}
		std::erase(g->asking[conn].behind, id);
		end(c, "cancelled", "agent");
		erase(id);
		if (up)
			next_question(conn);
	} else if (c.state == State::Waiting) {
		end(c, "cancelled", "agent");
		std::erase(g->waiting, id);
		erase(id);
	} else if (c.state == State::Dispatched) {
		c.state = State::CancellationRequested;
		providers_cancel(c.handle);  /* (asked to stop: its answer still comes) */
	}
}

void calls_end_ui(unsigned conn) {
	if (g == nullptr)
		return;
	std::vector<unsigned> handles;
	for (auto &[id, c] : g->calls)
		if (c->who.conn == conn && c->tool.provider == kUiProvider && c->state == State::Dispatched) {
			c->state = State::CancellationRequested;
			handles.push_back(c->handle);
		}
	/* (each answers the agent as cancelled) */
	for (unsigned h : handles)
		providers_cancel(h);
}

void calls_agent_left(unsigned conn) {
	if (g == nullptr)
		return;
	std::vector<std::string> ids;
	for (auto &[id, c] : g->calls)
		if (c->who.conn == conn)
			ids.push_back(id);
	/* (those waiting behind a question first: the one up last, so none
	 * is asked as it goes) */
	std::ranges::stable_partition(ids, [&](const std::string &id) {
		return g->calls.at(id)->state == State::AskWait;
	});
	for (const std::string &id : ids)
		calls_cancel(id);
	ui_agent_left(conn);
	g->recent.erase(conn);
	g->asking.erase(conn);
	g->flow.erase(conn);
	drop_window_grants([&](const Calls::WindowGrant &gr) { return gr.conn == conn; });
}

bool window_grant_tool(const OfferedTool &t) {
	const std::string &s = t.manifest.sensitivity;
	if (s != "content" && s != "capture")
		return false;
	auto schema = t.definition.find("inputSchema");
	const json::Value *props = schema != t.definition.end() ? schema->second.get("properties") : nullptr;
	return props != nullptr && props->get("window") != nullptr;
}

std::string calls_grant_window(const std::string &window, const std::string &app_id,
		const std::string &ask, unsigned conn, const std::string &binding_id,
		std::chrono::milliseconds for_) {
	if (g == nullptr || window.empty())
		return {};
	Calls::WindowGrant gr;
	gr.id = "w-" + std::to_string(g->next++);
	gr.window = window;
	gr.app_id = app_id;
	gr.since = g_get_real_time() / 1000000;
	gr.ask = ask;
	gr.conn = conn;
	gr.binding = conn != 0 ? std::string() : binding_id;
	if (conn != 0) {
		gr.until = std::chrono::steady_clock::time_point::max();  /* (while it's connected) */
	} else {
		gr.until = std::chrono::steady_clock::now() + for_;
		gr.until_unix = g_get_real_time() / 1000000 +
				std::chrono::duration_cast<std::chrono::seconds>(for_).count();
		/* At its end: gone, and agents told. */
		gr.timer = g_timeout_add_full(G_PRIORITY_DEFAULT, static_cast<guint>(for_.count()),
				[](gpointer d) -> gboolean {
			std::string id = *static_cast<std::string *>(d);
			if (g != nullptr)
				for (auto &w : g->window_grants)
					if (w.id == id)
						w.timer = 0;  /* (this source is ending) */
			if (g != nullptr)
				drop_window_grants([&](const Calls::WindowGrant &w) { return w.id == id; });
			return G_SOURCE_REMOVE;
		}, new std::string(gr.id), [](gpointer d) { delete static_cast<std::string *>(d); });
	}
	std::string id = gr.id;
	g->window_grants.push_back(std::move(gr));
	if (g->audit != nullptr) {
		json::Object line{{"event", "grant"}, {"by", "window-menu"}, {"grant", id}, {"window", window},
				{"ask", ask}, {"sensitivity", json::Array{"content", "capture"}}};
		if (conn != 0)
			line["conn"] = static_cast<double>(conn);
		else
			line["binding"] = binding_id;
		g->audit->write(std::move(line), true);
	}
	window_grants_changed();
	return id;
}

bool calls_has_window_grant(unsigned conn, const std::string &binding_id) {
	if (g == nullptr)
		return false;
	auto now = std::chrono::steady_clock::now();
	return std::ranges::any_of(g->window_grants, [&](const Calls::WindowGrant &gr) {
		return now < gr.until && (gr.conn == conn || (!gr.binding.empty() && gr.binding == binding_id));
	});
}

void calls_on_window_grants(std::function<void()> f) {
	if (g != nullptr)
		g->on_window_grants = std::move(f);
}

json::Array calls_flow_seen(unsigned conn) {
	json::Array out;
	if (g == nullptr)
		return out;
	auto it = g->flow.find(conn);
	if (it == g->flow.end())
		return out;
	/* (sorted: it's output) */
	std::vector<std::string> seen(it->second.seen.begin(), it->second.seen.end());
	std::ranges::sort(seen);
	std::ranges::copy(seen, std::back_inserter(out));
	return out;
}

}  // namespace wb::agent
