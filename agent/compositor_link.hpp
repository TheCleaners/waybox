#ifndef WB_AGENT_COMPOSITOR_LINK_HPP
#define WB_AGENT_COMPOSITOR_LINK_HPP

/*
 * The hub's calls to the compositor interface for consent (Ask,
 * CloseQuestion, Confirm) and their answers (Answered, Confirmed), on the
 * hub's GLib main loop.
 * Questions go as JSON objects here, as a{sv} there (strings, booleans,
 * whole numbers as u, lists of strings as as).
 */
#include <glib.h>

#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "waybox/json.hpp"
#include "waybox/unique_fd.hpp"

struct _GDBusConnection;
struct _GCancellable;

namespace wb::agent {

struct AnswerDetails {
	int64_t until = 0;      /* "timed": unix seconds */
	bool stop_asking = false;
	int64_t stop_until = 0;  /* stop_asking until then, unix seconds (0: for the connection) */
	std::string closed;     /* the compositor closed it (why) */
};

void compositor_link_init(struct _GDBusConnection *conn);
void compositor_link_stop();

/* Asks; `asked` with the question's id (0: it couldn't be asked). */
void compositor_ask(const json::Object &question, std::function<void(uint32_t id)> asked);
void compositor_close_question(uint32_t id);
/* Where answers go. */
void compositor_on_answered(
		std::function<void(uint32_t id, const std::string &answer, const AnswerDetails &d)> f);

/* Stop the assistants, as the stop key does (a surface's Stop). */
/* (false: no compositor to ask) */
bool compositor_stop_assistants();
/* A change that raises power, to confirm; `asked` with its id (0: it
 * couldn't be shown). Answered by `on_confirmed`. */
void compositor_confirm(const json::Object &change, std::function<void(uint32_t id)> asked);
/* The confirmations sent from now on were asked for by a program on its
 * own (by_program; not the user's own click): marked so, and the user's
 * "don't ask again" on one is told to compositor_on_mute for `program`
 * (its mute identity; "" when there's none to name: no mute offered). */
void compositor_confirm_asked_by(const std::string &program, bool by_program);
void compositor_on_mute(std::function<void(const std::string &program, int64_t until)> f);
void compositor_on_confirmed(
		std::function<void(uint32_t id, bool yes, const std::string &closed)> f);

/* What the window menu offers for "Ask AI about this window" (SetOffers'
 * "asks": id and label each, in order). */
void compositor_set_offers(const std::vector<std::pair<std::string, std::string>> &asks);
/* Whether `token` (xdg-activation) was made from the user's own act, by
 * process `pid` (RedeemActivation: once each): false if not, none given, or
 * the compositor can't say. */
void compositor_redeem_activation(const std::string &token, uint32_t pid, std::function<void(bool)> done);
/* UiRequest: a UI provider's process has a request open (its windows agent
 * UI meanwhile), or (open false) none any more. `done`: whether the
 * compositor took it (not connected: no). */
void compositor_ui_request(const std::string &conn, uint32_t pid, bool open, uint32_t input_pause_ms,
		std::function<void(bool ok, std::string why)> done);
/* The user's click on one (AskAbout): the window, the ask, its app id. */
void compositor_on_ask_about(
		std::function<void(const std::string &window, const std::string &ask, const std::string &app_id)> f);

/* Providers the compositor hosts (ListProviders: scripts' tools): each
 * one's Id and manifest text; none if it hosts none or can't say. */
void compositor_list_providers(
		std::function<void(std::vector<std::pair<std::string, std::string>> providers)> done);
/* A socket serving one hosted provider's tools (OpenProvider), or none and
 * the compositor's reason. */
void compositor_open_provider(const std::string &id, std::function<void(UniqueFd fd, std::string error)> done);
/* What it hosts changed (ProvidersChanged): list them again. */
void compositor_on_providers_changed(std::function<void()> f);

/* A window drawn by the compositor (Capture): `done` with the memfd it
 * returned, or none and the compositor's reason. `who`: the caller's label
 * for the indicator. Cancelled through `cancel` (then `done` isn't called). */
void compositor_capture(const std::string &window, unsigned max_size, const std::string &who,
		bool by_ask, struct _GCancellable *cancel, std::function<void(UniqueFd fd, std::string error)> done);

/* JSON as a D-Bus dictionary (a{sv}): strings, booleans, numbers (u),
 * objects (a{sv}), lists of strings (as) or of objects (aa{sv}). */
GVariant *to_vardict(const json::Object &o);

}  // namespace wb::agent

#endif /* WB_AGENT_COMPOSITOR_LINK_HPP */
