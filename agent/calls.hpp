#ifndef WB_AGENT_CALLS_HPP
#define WB_AGENT_CALLS_HPP

/*
 * Every call an agent makes, through one set of states (doc/agent-tools.md,
 * "Calls"), on the hub's GLib main loop:
 *
 *   received → refused | dispatched (or waiting first, past MaxInFlight)
 *   dispatched → completed | cancellation-requested | outcome-unknown
 *
 * - Refused: past CallRate, or while the screen is locked; never sent.
 * - MaxInFlight per agent and per provider: more wait, in order.
 * - High-impact calls (exec, destroy, capture, input, Reach=outside) have
 *   an intent line in the audit, synced, before they're sent.
 * - CallTimeout (reset by each progress) and CallDeadline (from dispatch,
 *   absolute) end a call as outcome unknown, the agent told it may or may
 *   not have taken effect; the provider is asked to stop. Its slot stays
 *   taken until the provider answers or goes away: one that ignores the
 *   request to stop still gets at most MaxInFlight calls.
 * - Past MaxInFlight (per agent, per provider) a call waits, at most
 *   CallDeadline; one that can't run holds back no other that can.
 * - Cancelled by the agent: waiting, it's cancelled (nothing was done);
 *   dispatched, the provider is asked to stop, and its answer, when it
 *   comes, is recorded, not sent. Likewise for an agent that leaves.
 * - At "ask" (doc/agent-tools.md, "Consent"): a grant of this connection
 *   that covers it runs it; else the compositor asks the user (Ask), one
 *   question per connection at a time, the others waiting behind it and
 *   then decided anew. Refused unasked: past QuestionRate, arguments past
 *   MaxShownArgs; denied at once while the user is away, or for a tool
 *   the user said not to ask about again. Unanswered by QuestionTimeout:
 *   withdrawn, denied; progress meanwhile every ProgressInterval. An
 *   answer approves exactly the call asked about (its arguments' digest):
 *   once runs it; the session or a set time is a grant for the connection
 *   too (per target for destroy; exec offers once only).
 * - Every call ends with a line in the audit.
 */
#include <chrono>
#include <functional>
#include <string>

#include "audit.hpp"
#include "catalog.hpp"
#include "compositor_link.hpp"
#include "tunables.hpp"
#include "waybox/json.hpp"

namespace wb::agent {

/* Who called, for the audit. */
struct Caller {
	unsigned conn = 0;
	std::string profile, label, claim;
	/* Its binding's label, as the user confirmed it ("": not bound): what
	 * the compositor's indicator names it by (label is the shim's). */
	std::string binding_label;
	std::string binding_id;  /* its binding ("": not bound) */
};

/* Where a call's end goes: the agent's endpoint (each checks the
 * connection's still there). */
struct CallSink {
	std::function<void(json::Object result)> complete;
	std::function<void(int code, const std::string &message)> fail;
	std::function<void(double progress, const json::Value &total, const std::string &message)> progress;
};

void calls_init(const Tunables &t, Audit *audit);
void calls_stop();

/* A call to an offered tool at `level` (Allow or Ask; Off isn't
 * offered); `purpose`: what the agent says it's for. Its id. */
std::string calls_begin(const Caller &who, const OfferedTool &tool, const json::Object &args,
		CallSink sink, Level level, const std::string &purpose);
/* A question's answer (the compositor's Answered). */
void calls_answered(uint32_t question, const std::string &answer, const AnswerDetails &d);
/* The user is away (the compositor's Away): questions denied at once. */
void calls_set_away(bool away);
/* The stop key (AssistantsStopped): on, every call ended (those not sent
 * refused, those sent outcome unknown), every grant revoked, recorded;
 * meanwhile, only read and content calls run. Off: resumed. */
void calls_set_stopped(bool stopped);
/* Assistants stopped (the compositor said so), till it says resumed. */
bool calls_stopped();

/* For surfaces (AgentHub1): standing grants, calls running, calls asked
 * about or waiting to be: metadata only, never arguments. */
json::Array calls_grants_state();
json::Array calls_active_state();
json::Array calls_pending_state();
/* A grant ended by its id (false: none such), or all of them (how many). */
bool calls_revoke(const std::string &grant);
size_t calls_revoke_all();
/* The agent cancelled it. */
void calls_cancel(const std::string &call);
/* Its windows muted: its agent UI calls under way (questions, notices,
 * the file chooser) end, the agent told they were cancelled. */
void calls_end_ui(unsigned conn);
/* The agent left: each of its calls as if cancelled, nothing sent to it. */
void calls_agent_left(unsigned conn);
/* The sensitivities a connection has had data from (the flow guard's
 * record), for surfaces. */
json::Array calls_flow_seen(unsigned conn);
/* A refusal by level, for the audit (the agent was told "unknown tool"). */
void calls_refused(const Caller &who, const OfferedTool &tool, const json::Object &args,
		const std::string &why);
/* A provider's approval changed (withdrawn, refused, or its manifest isn't
 * the one approved any more): what the user granted was for its tools as
 * they were, so its grants and "don't ask again"s go, and its calls not
 * sent yet are refused. */
void calls_provider_changed(const std::string &provider);
/* The screen locked or unlocked: calls are refused meanwhile, those
 * waiting to be sent when it locks included. */
void calls_set_locked(bool locked);

/* The text an agent gets for an outcome unknown. */
std::string outcome_unknown_text(const std::string &why);

/* A window grant (doc/agent-tools.md, "Asking about a window"): content
 * and capture for one window, whatever the profile has them at, made by
 * the user's click in the window menu. Held by one connection (an
 * assistant started with a ticket: while it lasts) or by a binding's
 * connections (a shared one: for `for_` ). Its id, for Revoke. */
std::string calls_grant_window(const std::string &window, const std::string &app_id,
		const std::string &ask, unsigned conn, const std::string &binding_id,
		std::chrono::milliseconds for_);
/* Whether a connection has one now (its tools that read one window are
 * offered meanwhile). */
bool calls_has_window_grant(unsigned conn, const std::string &binding_id);
/* A tool a window grant can cover: content or capture, naming a window. */
bool window_grant_tool(const OfferedTool &t);
/* Told whenever window grants come or go (agents' tool lists change). */
void calls_on_window_grants(std::function<void()> f);

}  // namespace wb::agent

#endif /* WB_AGENT_CALLS_HPP */
