/*
 * Consent questions from the hub (ask.hpp).
 */
#include "waybox/ask.hpp"

#include <algorithm>
#include <deque>
#include <memory>
#include <string_view>

#include <xkbcommon/xkbcommon.h>

#include "waybox/agent_compositor.hpp"
#include "waybox/agent_tools_provider.hpp"
#include "waybox/seat.h"
#include "waybox/ask_card.hpp"
#include "waybox/server.h"
#include "waybox/session_lock.h"
#include "waybox/xdg_shell.h"

namespace {

struct Asks {
	std::deque<wb::AskModel> waiting;
	std::unique_ptr<wb::AskCard> card;
	bool busy = false;  /* as last told to the hub */
	bool press_taken = false;  /* the last press was the card's (its release too) */
};

Asks &asks() {
	static Asks a;
	return a;
}

bool is_virtual(struct wlr_input_device *device) {
	return device == nullptr || wb_input_is_virtual(device);
}

constexpr double kAckMs = 1200;       /* the outcome shown after an answer, */
constexpr double kAckQueuedMs = 500;  /* shorter while more are waiting */

/* Answered: sent at once; the card shows the outcome briefly, taking no
 * input, then the next question follows. */
void answered(struct wb_server *server, const wb::AskModel::Answer &a) {
	Asks &s = asks();
	uint32_t id = s.card->id();
	bool confirm = s.card->confirm();
	wlr_log(WLR_INFO, "wb-ask answer %u %s", id, a.answer.c_str());
	if (s.card->local())
		agent_compositor_local_answer(server, s.card->kind(), a.answer);
	else if (confirm)
		agent_compositor_confirmed(server, id, a.answer == "yes", nullptr, a.mute_for);
	else
		agent_compositor_answered(server, id, a.answer, a.timed_for, nullptr, a.keep_for);
	s.card->acknowledge(a, s.waiting.empty() ? kAckMs : kAckQueuedMs, [server] {
		Asks &s = asks();
		if (s.card && s.card->acknowledged()) {
			wlr_log(WLR_INFO, "wb-ask done %u", s.card->id());
			s.card.reset();
		}
		ask_update(server);
	});
}

/* A card up and still asking (not showing an answer). */
bool asking() {
	return asks().card && !asks().card->acknowledged();
}

}  // namespace

/* The window with the keyboard focus, as the IPC finds it. */
struct wb_toplevel *focused_window(struct wb_server *server) {
	struct wlr_surface *f = server->seat->seat->keyboard_state.focused_surface;
	struct wb_toplevel *t;
	wl_list_for_each(t, &server->toplevels, link)
		if (t->mapped && f != nullptr && view_surface(t) == f)
			return t;
	return nullptr;
}

bool ask_user_busy(struct wb_server *server) {
	struct wb_toplevel *t = focused_window(server);
	return t != nullptr && t->fullscreen;
}

void ask_update(struct wb_server *server) {
	Asks &s = asks();
	bool busy = ask_user_busy(server);
	if (busy != s.busy) {
		s.busy = busy;
		agent_compositor_busy_changed(server, busy);
	}
	/* (one card at a time: Waybox's own prompt up, "Exit Waybox?", a
	 * question waits behind it, its keys and clicks never meant for it) */
	bool can_show = !busy && !session_locked(server) && server->confirm == nullptr &&
			!wl_list_empty(&server->output_layout->outputs);
	if (s.card && s.card->acknowledged())
		return;  /* (answered: it closes itself, then the next) */
	if (!can_show && s.card) {
		/* Held back (a fullscreen window took the focus, Waybox's own prompt
		 * came up, no monitor is left): it waits again,
		 * first in line, its pause anew when it's shown. */
		wlr_log(WLR_INFO, "wb-ask hold %u", s.card->id());
		s.waiting.push_front(s.card->take_model());
		s.card.reset();
		return;
	}
	if (can_show && !s.card && !s.waiting.empty()) {
		wb::AskModel m = std::move(s.waiting.front());
		s.waiting.pop_front();
		m.show();
		s.card = std::make_unique<wb::AskCard>(server, wb_osd_style(server), std::move(m));
	}
	if (s.card)
		s.card->set_waiting(s.waiting.size());
}

void ask_enqueue(struct wb_server *server, wb::AskQuestion q, double input_pause_ms) {
	/* (how many lines and scopes, never their text: a summary may hold a
	 * window's title) */
	wlr_log(WLR_INFO, "wb-ask queued %u lines=%zu scopes=%zu", q.id, q.summary.size(),
			q.scopes.size());
	/* Ending a program ends all its windows: the question names them. */
	if (q.provider_id == kCompositorProviderId && q.tool == "kill_window")
		q.consequence = agent_tools_kill_note(server, q.window);
	if (!q.consequence.empty())
		wlr_log(WLR_INFO, "wb-ask consequence %u %s", q.id, q.consequence.c_str());
	asks().waiting.emplace_back(std::move(q), input_pause_ms);
	ask_update(server);
}

void ask_close(struct wb_server *server, uint32_t id) {
	Asks &s = asks();
	if (asking() && s.card->id() == id) {
		wlr_log(WLR_INFO, "wb-ask withdrawn %u", id);
		s.card.reset();
	}
	std::erase_if(s.waiting, [id](const wb::AskModel &m) { return m.question().id == id; });
	ask_update(server);
}

void ask_close_all(struct wb_server *server, const char *why) {
	Asks &s = asks();
	std::deque<std::pair<uint32_t, bool>> ids;  /* (and whether a confirmation) */
	std::deque<std::string> local;  /* the compositor's own: their kinds */
	auto note = [&](const wb::AskQuestion &q) {
		if (q.local)
			local.push_back(q.kind);
		else
			ids.emplace_back(q.id, q.confirm);
	};
	if (asking())  /* (one showing its answer was answered already) */
		note(s.card->question());
	for (const wb::AskModel &m : s.waiting)
		note(m.question());
	s.card.reset();
	s.waiting.clear();
	for (const std::string &kind : local)
		agent_compositor_local_answer(server, kind, "deny");  /* (as no: asked again later) */
	for (auto [id, confirm] : ids) {
		wlr_log(WLR_INFO, "wb-ask closed %u (%s)", id, why);
		if (confirm)
			agent_compositor_confirmed(server, id, false, why);
		else
			agent_compositor_answered(server, id, "deny", 0, why);
	}
}

bool ask_key(struct wb_server *server, struct wlr_input_device *device, uint32_t keysym,
		uint32_t time_msec) {
	Asks &s = asks();
	if (!asking() || !s.card->has_keys())
		return false;
	/* (a virtual keyboard's keys go nowhere while the card has the keys) */
	if (is_virtual(device))
		return true;
	char name[64];
	if (xkb_keysym_get_name(keysym, name, sizeof(name)) <= 0)
		return false;
	static constexpr std::string_view kCards[] = {"Escape", "Tab", "ISO_Left_Tab", "Left", "Right",
			"Up", "Down", "Page_Up", "Page_Down", "Prior", "Next", "Return", "KP_Enter", "space"};
	if (std::ranges::find(kCards, std::string_view(name)) == std::end(kCards))
		return false;
	wb::AskModel::Answer a = s.card->on_key(name, time_msec);
	if (a.given)
		answered(server, a);
	return true;
}

bool ask_has_keys() {
	return asking() && asks().card->has_keys();
}

void ask_release_keys() {
	if (asking() && asks().card->has_keys()) {
		asks().card->set_has_keys(false);
		wlr_log(WLR_INFO, "wb-ask keys %u desktop", asks().card->id());
	}
}

bool ask_pointer(struct wb_server *server, bool physical, bool pressed, double x, double y,
		uint32_t time_msec) {
	Asks &s = asks();
	if (!asking())
		return false;
	if (!pressed) {
		bool taken = s.press_taken;
		s.press_taken = false;
		return taken;
	}
	s.press_taken = s.card->contains(x, y);
	if (!s.press_taken) {
		if (physical)
			ask_release_keys();
		return false;
	}
	if (!physical)
		return true;
	if (!s.card->has_keys()) {
		s.card->set_has_keys(true);
		wlr_log(WLR_INFO, "wb-ask keys %u card", s.card->id());
	}
	wb::AskModel::Answer a = s.card->on_press(x, y, time_msec);
	if (a.given)
		answered(server, a);
	return true;
}

bool ask_axis(double x, double y, double delta) {
	return asking() && asks().card->on_scroll(x, y, delta);
}

void ask_motion(struct wb_server *server, double x, double y) {
	(void)server;
	if (asking())
		asks().card->on_motion(x, y);
}

bool ask_showing() {
	return asking();
}

void ask_output_frame(struct wlr_output *output) {
	if (asking())
		asks().card->on_frame(output);
}

void ask_outputs_changed(struct wb_server *server) {
	Asks &s = asks();
	if (asking() && s.card->misplaced()) {
		wlr_log(WLR_INFO, "wb-ask hold %u", s.card->id());
		s.waiting.push_front(s.card->take_model());
		s.card.reset();
	}
	ask_update(server);
}

void ask_raise() {
	if (asks().card)
		asks().card->raise();
}

void ask_drop_hubs(struct wb_server *server, const char *why) {
	Asks &s = asks();
	if (asking() && !s.card->local()) {
		wlr_log(WLR_INFO, "wb-ask closed %u (%s)", s.card->id(), why);
		s.card.reset();
	}
	std::erase_if(s.waiting, [why](const wb::AskModel &m) {
		if (m.question().local)
			return false;
		wlr_log(WLR_INFO, "wb-ask closed %u (%s)", m.question().id, why);
		return true;
	});
	ask_update(server);
}

void ask_drop_local(struct wb_server *server, std::string_view kind, const char *why) {
	Asks &s = asks();
	auto is = [kind](const wb::AskQuestion &q) { return q.local && q.kind == kind; };
	if (asking() && is(s.card->question())) {
		wlr_log(WLR_INFO, "wb-ask closed %u (%s)", s.card->id(), why);
		s.card.reset();
	}
	std::erase_if(s.waiting, [&is](const wb::AskModel &m) { return is(m.question()); });
	ask_update(server);
}

void ask_finish(struct wb_server *) {
	Asks &s = asks();
	s.card.reset();
	s.waiting.clear();
	s.busy = false;
}
