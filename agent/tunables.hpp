#ifndef WB_AGENT_TUNABLES_HPP
#define WB_AGENT_TUNABLES_HPP

/*
 * The hub's tunables (doc/agent-tools.md, "Tunables"): the suggested
 * values, changed by the [Tunables] of settings.ini. A distribution's file
 * (the system's) may set any value. The user's may only tighten a guard
 * for now: weakening one needs the compositor's confirmation, which comes
 * with the confirmed settings, so until then it's ignored and noted.
 *
 * Values are a number and a unit as the spec writes them: sizes in B, KiB
 * or MiB, durations in ms, s or min, counts bare. Pure; unit-tested.
 */
#include <chrono>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace wb::agent {

struct Tunables {
	size_t max_frame = 4 * 1024 * 1024;
	size_t max_queued = 8 * 1024 * 1024;
	size_t max_agents = 32;
	size_t max_listens = 8;
	std::chrono::milliseconds handshake_wait{10000};
	/* Calls (doc/agent-tools.md, "Calls"). */
	std::chrono::milliseconds call_timeout{30000};   /* reset by progress */
	std::chrono::milliseconds call_deadline{600000}; /* from dispatch, absolute */
	size_t max_in_flight = 8;                         /* per agent, and per provider */
	size_t call_rate = 600;                           /* calls a minute per agent */
	/* Questions (doc/agent-tools.md, "Consent"). */
	std::chrono::milliseconds input_pause{500};       /* higher is the stricter */
	std::chrono::milliseconds question_timeout{120000};
	std::chrono::milliseconds progress_interval{10000};
	size_t question_rate = 6;                         /* questions a minute per agent */
	size_t propose_rate = 3;                          /* Propose calls shown a minute */
	size_t max_shown_args = 64 * 1024;
	size_t max_result = 1024 * 1024;                  /* a provider's answer to a call */
	std::chrono::milliseconds timed_grant{900000};
	/* Asking about a window (doc/agent-tools.md, "Asking about a window"). */
	std::chrono::milliseconds ask_ticket{60000};      /* a started assistant's to connect with */
	std::chrono::milliseconds ask_grant{900000};      /* a shared assistant's grant for the window */
	/* Agent UI (doc/agent-tools.md, "UI providers"): a UI provider that
	 * doesn't answer in this long gives way to the next. */
	std::chrono::milliseconds ui_timeout{5000};
	/* How many tools an agent is listed (doc/agent-tools.md, "How many
	 * tools an agent sees"): past it, the rest through the gateway. A
	 * choice, not a guard: the user's file sets it either way. */
	size_t max_listed_tools = 40;
	/* The audit (a distribution's to set: what's evidence isn't the user's
	 * to weaken unconfirmed, and the file is theirs either way). */
	size_t audit_cut = 4096;
	/* The largest an exec call's arguments are kept in full beside the
	 * audit (audit.d), when AuditCut would cut them. */
	size_t audit_keep_max = 1024 * 1024;
	size_t audit_rotate = 10 * 1024 * 1024;
	size_t audit_keep = 3;
	std::string audit_sync = "important";  /* important, all, none */
};

/* [Tunables] from one file's text, over `t`; `system`: a distribution's
 * file (any value), else the user's (tightening only). What's ignored, and
 * why, goes to `notes`. */
void apply_tunables(Tunables &t, std::string_view ini_text, bool system,
		std::vector<std::string> &notes);

}  // namespace wb::agent

#endif /* WB_AGENT_TUNABLES_HPP */
