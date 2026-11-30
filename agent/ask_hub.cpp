/*
 * "Ask AI about this window", the hub's part (ask_hub.hpp).
 */
#include "ask_hub.hpp"

#include <gio/gio.h>

#include <memory>
#include <utility>

#include "bindings.hpp"
#include "calls.hpp"
#include "compositor_link.hpp"
#include "say.hpp"
#include "waybox/agent_clients.hpp"
#include "waybox/glib_ptr.hpp"

namespace wb::agent {

namespace {

struct State {
	Tunables t;
	Audit *audit = nullptr;
	bool window_menu = false;
	AskSettings settings;
	std::vector<wb::AgentClient> clients;   /* read with the settings */
	std::vector<Ask> asks;                  /* offered now */
	std::vector<std::string> not_offered;
	std::vector<std::pair<std::string, std::string>> sent;  /* last SetOffers */
	bool sent_once = false;
	AskTickets tickets;
};
std::unique_ptr<State> g;

std::vector<AskBinding> bindings_now() {
	std::vector<AskBinding> out;
	for (const json::Value &b : bindings_state())
		out.push_back({b.str("id"), b.str("label"), b.str("integration")});
	return out;
}

void audit(json::Object line) {
	if (g->audit != nullptr)
		g->audit->write(std::move(line), true);
}

/* A command started, without a shell: the question as one word, the
 * ticket (if any) in its environment (a Flatpak's through --env=, its
 * environment not the hub's to set otherwise). */
bool start_command(const Ask &a, const std::string &question, const std::string &ticket,
		std::string *why) {
	auto words = a.from ? wb::agent_command_for(*a.from, a.ask, {}, question)
			: wb::agent_command(a.ask, {}, question);
	if (!words || words->empty()) {
		*why = a.from && a.from->sandbox == wb::AgentClient::Sandbox::Snap
				? "a Snap's command can't be run in its sandbox" : "Ask= doesn't parse: " + a.ask;
		return false;
	}
	if (!ticket.empty() && words->front() == "flatpak" && words->size() > 1 && (*words)[1] == "run")
		words->insert(words->begin() + 2, "--env=AGENT_TOOLS_ASK=" + ticket);
	std::vector<char *> argv;
	for (std::string &w : *words)
		argv.push_back(w.data());
	argv.push_back(nullptr);
	wb::GStrvPtr env(g_get_environ());
	if (!ticket.empty())
		env.reset(g_environ_setenv(env.release(), "AGENT_TOOLS_ASK", ticket.c_str(), TRUE));
	wb::GErrorPtr err;
	if (!g_spawn_async(g_get_home_dir(), argv.data(), env.get(),
			GSpawnFlags(G_SPAWN_SEARCH_PATH | G_SPAWN_STDIN_FROM_DEV_NULL), nullptr, nullptr, nullptr,
			wb::out_ptr(err))) {
		*why = err->message;
		return false;
	}
	return true;
}

bool open_url(const std::string &url, std::string *why) {
	wb::GErrorPtr err;
	if (!g_app_info_launch_default_for_uri(url.c_str(), nullptr, wb::out_ptr(err))) {
		*why = err->message;
		return false;
	}
	return true;
}

}  // namespace

void ask_hub_start(const Tunables &t, Audit *audit, bool window_menu) {
	g = std::make_unique<State>();
	g->t = t;
	g->audit = audit;
	g->window_menu = window_menu;
	g->clients = wb::load_agent_clients();
	ask_hub_refresh();
}

void ask_hub_stop() {
	g.reset();
}

void ask_hub_settings(AskSettings settings) {
	if (!g)
		return;
	g->settings = std::move(settings);
	g->clients = wb::load_agent_clients();  /* (an agent installed meanwhile) */
	ask_hub_refresh();
}

void ask_hub_refresh() {
	if (!g)
		return;
	std::vector<std::string> why;
	g->asks = resolve_asks(g->settings, bindings_now(), g->clients, why);
	if (why != g->not_offered)
		for (const std::string &w : why)
			say("asks: {}", w);
	g->not_offered = std::move(why);
	std::vector<std::pair<std::string, std::string>> offers;
	for (const Ask &a : g->asks)
		offers.emplace_back(a.id, a.label);
	/* Only a compositor with the window menu's asks, and only a change. */
	if (!g->window_menu || (g->sent_once && offers == g->sent))
		return;
	compositor_set_offers(offers);
	g->sent = std::move(offers);
	g->sent_once = true;
}

void ask_hub_about(const std::string &window, const std::string &ask, const std::string &app_id) {
	if (!g)
		return;
	auto it = std::ranges::find(g->asks, ask, &Ask::id);
	if (it == g->asks.end()) {
		say("asks: AskAbout for {}, not offered now: ignored", ask);
		return;
	}
	const Ask &a = *it;
	std::string question = ask_question(window, app_id);
	/* A URL's app is already running (or opened by the desktop): no
	 * environment of the hub's to give it a ticket, so it's shared. */
	bool shared = a.shared || a.is_url();
	std::string ticket, grant;
	/* (made before the start, so the assistant finds it at once; taken back
	 * if nothing started: the grant is for what the click started) */
	if (shared) {
		grant = calls_grant_window(window, app_id, a.id, 0, a.binding_id, g->t.ask_grant);
	} else {
		g->tickets.expire(std::chrono::steady_clock::now(), g->t.ask_ticket);
		ticket = g->tickets.mint({a.binding_id, window, a.id, std::chrono::steady_clock::now(), app_id});
		if (ticket.empty()) {
			say("asks: no randomness for a ticket: {} not started", a.id);
			return;
		}
	}
	std::string why;
	bool ok = a.is_url() ? open_url(wb::agent_ask_url(a.ask, question), &why)
			: start_command(a, question, ticket, &why);
	json::Object line{{"event", "ask"}, {"ask", a.id}, {"window", window}, {"binding", a.binding_id},
			{"how", a.is_url() ? "url" : shared ? "shared" : "started"}, {"started", ok}};
	if (!ok)
		line["why"] = why;
	if (!ok && !grant.empty())
		calls_revoke(grant);
	audit(std::move(line));
	if (!ok)
		say("asks: {} couldn't be started: {}", a.id, why);
	else
		say("asks: {} for window {} ({})", a.id, window, a.is_url() ? "url" : shared ? "shared" : "started");
}

std::optional<AskTickets::Pending> ask_hub_redeem(const std::string &ticket,
		const std::string &binding_id) {
	if (!g)
		return std::nullopt;
	return g->tickets.redeem(ticket, binding_id, std::chrono::steady_clock::now(), g->t.ask_ticket);
}

void ask_hub_stopped() {
	if (g)
		g->tickets.clear();
}

const std::vector<std::string> &ask_hub_not_offered() {
	static const std::vector<std::string> none;
	return g ? g->not_offered : none;
}

}  // namespace wb::agent
