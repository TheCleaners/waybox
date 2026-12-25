#ifndef WB_ASK_MODEL_HPP
#define WB_ASK_MODEL_HPP

/*
 * A consent question's content and its answering, without drawing
 * (doc/agent-tools.md, "Consent"; the compositor interface's Ask): what the
 * card shows, which answers it offers, where the keyboard's focus is, and
 * when input counts. The card (ask_card.hpp) draws it and passes it input.
 *
 * - Deny is the default: focus starts on it, so Enter denies, and Escape
 *   always denies.
 * - Input counts only InputPause after the question could be seen (the card
 *   says when: a frame with it on the screen; again when it moved up the
 *   queue or changed), by the time the key or button was pressed, not when
 *   it's handled: what was typed before then never answers, however busy
 *   Waybox was. Never seen, it takes no answer at all.
 * - Agent-supplied text (the claim, the summary, the arguments) is kept
 *   apart from the compositor's own words, escaped (no control or
 *   bidirectional characters) and bounded.
 * A confirmation (the compositor interface's Confirm: a change that
 * raises power) is drawn and answered the same way: its kind, its lines
 * (what changes), Keep As Is (the default) or Allow.
 * Pure; unit-tested.
 */
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

namespace wb {

/* A provider being approved, as fields (the compositor interface's
 * Confirm, kind provider): its texts are its own claims, escaped when
 * drawn. */
struct ProviderArg {
	std::string name, type, description, values;  /* values: an enum's, ", " between */
	int depth = 0;
	bool required = false;
};
struct ProviderTool {
	std::string name, title, sensitivity, reach, description, description_plain;
	std::vector<ProviderArg> args;
	size_t args_more = 0;  /* past those: said, and in the lines */
	/* Keywords of its input schema the hub doesn't check (", " between). */
	std::string unchecked;
};
struct ProviderFacts {
	bool given = false;
	std::string id, name, exec, icon, description, note;
	std::string description_plain;  /* what assistants read, where a translation differs */
	bool arguments_known = false;
	bool tools_changed = false;  /* since the user approved it: why it asks again */
	bool hosted = false;  /* a script's tools: `exec` is the script, run by the compositor */
	std::string sandbox;  /* "flatpak": a sandboxed app, `exec` its app id; "" for a program */
	std::vector<std::string> loads;  /* a script's: the code it loaded (paths), pinned with it */
	std::vector<ProviderTool> tools;
	/* Tools past those laid out, by their sensitivities: counted, said, and
	 * in the lines. */
	std::vector<std::string> more_tools;
	/* Its riskiest tool's sensitivity ("" without tools). */
	std::string highest() const;
};

struct AskQuestion {
	uint32_t id = 0;
	std::string profile, label, agent_claim, provider, provider_id, tool, sensitivity;
	std::string tool_title;  /* the manifest's, in the user's language; "" if none */
	std::string agent_purpose;  /* what the agent says it's for: its words */
	std::vector<std::string> summary;  /* lines, as sent (escaped here too) */
	std::string arguments;             /* the full view */
	std::string digest;
	bool expanded = false;
	std::vector<std::string> scopes;   /* "once", "session", "timed" */
	uint32_t timed_for = 0;            /* seconds, for "timed" */
	std::string window, reason;
	std::string consequence;  /* the compositor's own, what it takes with it (kill_window) */
	bool remote = false;
	/* A confirmation: its kind ("level"); summary holds its lines. */
	bool confirm = false;
	std::string kind;
	/* The compositor's own (resume, after the stop key): answered to
	 * itself, not the hub; id 0. */
	bool local = false;
	ProviderFacts provider_card;  /* (a provider's confirmation, as fields) */
	std::string role;  /* a "portal" confirmation's: "agent" or "provider" */
	bool by_program = false;  /* a program asked for this confirmation on its own */
	bool can_mute = true;     /* and there's one to mute (not a bare interpreter) */
};

class AskModel {
public:
	/* The lasting no's after the answers: a tool's (keep denying it for 15
	 * minutes, or this session) and a program's card's (don't ask again for
	 * 5 minutes, an hour, until tomorrow); a row of their own on the card,
	 * reached by a click or Tab, never Return's default. */
	enum class Button { ShowAll, Deny, Once, Session, Timed, Confirm,
		KeepDenying, KeepDenyingSession, Mute5m, Mute1h, MuteTomorrow };
	static bool lasting(Button b) { return b >= Button::KeepDenying; }
	struct Answer {
		bool given = false;
		std::string answer;   /* "deny", "once", "session", "timed"; "yes" (a confirmation) */
		uint32_t timed_for = 0;
		/* With "deny": keep denying, for these seconds (0: the session); -1: no */
		int64_t keep_for = -1;
		/* With a confirmation's no: don't ask again, for these seconds (0: no) */
		int64_t mute_for = 0;
	};
	/* "Keep denying:", "Don't ask again for:": what the row of lasting no's
	 * is ("" if the card has none). */
	std::string lasting_lead() const;

	/* Not seen yet: no input counts until seen(). */
	AskModel(AskQuestion q, double input_pause_ms);

	const AskQuestion &question() const { return q_; }
	/* The buttons, in order (Show all first, then the answers). */
	const std::vector<Button> &buttons() const { return buttons_; }
	size_t focus() const { return focus_; }
	bool expanded() const { return expanded_; }
	/* On the screen since `now_ms`: the pause starts (once, until unseen()). */
	void seen(double now_ms);
	/* Not on the screen as it is now (it changed, waits again, its monitor
	 * is off): no input counts until it's seen anew. The focus stays. */
	void unseen() { accept_from_ = kNever; }
	bool is_seen() const { return accept_from_ != kNever; }
	/* Whether input made at `at_ms` counts. */
	bool accepting(double at_ms) const { return at_ms >= accept_from_; }
	double accept_from() const { return accept_from_; }
	/* About to be shown (again, after another): unseen, Deny focused. */
	void show();
	/* When an input event was made, in the card's milliseconds, from its
	 * own 32-bit time (of the same clock, CLOCK_MONOTONIC, from libinput
	 * and nested backends). One that can't be (another clock's, as some
	 * systems' drivers give) is taken as made now if `settled`: the event
	 * loop has waited for input since the pause ended, so what it handles
	 * was made after; else as made before anything. */
	static double input_time(uint32_t time_msec, double now_ms, bool settled);

	/* Keys (named, from the card: "Left", "Right", "Tab", "ISO_Left_Tab",
	 * "Return", "space", "Escape", "Up", "Down"), pressed at `at_ms`: an
	 * answer, if one was given. Ignored before the pause is over (Escape
	 * too: one rule). */
	Answer key(const std::string &name, double at_ms);
	/* A button pressed (from a click) at `at_ms`. */
	Answer press(size_t button, double at_ms);
	/* The full view (the arguments; a provider's lines, with everything
	 * assistants get): lines scrolled past, by the keys (Up, Down, Page_Up,
	 * Page_Down) or the wheel. The card, which knows how many rows there
	 * are, keeps it within them. */
	size_t scroll() const { return scroll_; }
	void set_scroll(size_t to) { scroll_ = to; }
	static constexpr size_t kPage = 12;
	/* A provider's card as rows (its fields given, the full view not up). */
	bool provider_rows() const { return q_.provider_card.given && !expanded_; }

	/* A provider's card: its tools as rows, one selected (Up and Down),
	 * any unfolded to their arguments (Space, or a click); its program's
	 * full command unfolded or not. None of it answers; it's never held
	 * back by the pause. */
	size_t tool_selected() const { return tool_sel_; }
	bool tool_open(size_t i) const { return i < tool_open_.size() && tool_open_[i]; }
	void toggle_tool(size_t i);
	bool program_open() const { return program_open_; }
	void toggle_program() { program_open_ = !program_open_; }

	/* Display text: escaped and bounded agent text; the labels. */
	static std::string label_for(Button b, uint32_t timed_for, bool confirm = false,
			const std::string &kind = {});
	/* What the card shows once answered, in place of its buttons: the
	 * outcome in the compositor's words; `allowed` for a check mark. */
	struct Outcome {
		std::string text;
		bool allowed = false;
	};
	static Outcome outcome_of(const Answer &a, bool confirm, const std::string &kind = {});
	static std::string escaped(const std::string &agent_text, size_t max_chars);
	/* What the card leads with: the tool's title, else its name made
	 * readable ("close_window" → "Close window"). */
	static std::string heading_for(const AskQuestion &q);
	/* A confirmation's lines as its full view's text, one to a line: a line
	 * break inside one (an app's or agent's text in it) is written out, so
	 * it can't pass for a line of its own. */
	static std::string lines_text(const std::vector<std::string> &lines);
	/* The full arguments as lines, escaped, each at most `width` chars
	 * (longer ones wrapped, never cut silently). */
	std::vector<std::string> argument_lines(size_t width) const;

private:
	AskQuestion q_;
	std::vector<Button> buttons_;
	size_t focus_ = 0;
	bool expanded_ = false;
	size_t scroll_ = 0;
	size_t tool_sel_ = 0;
	std::vector<bool> tool_open_;
	bool program_open_ = false;
	static constexpr double kNever = std::numeric_limits<double>::infinity();
	double pause_ms_, accept_from_ = kNever;
	Answer choose(Button b);
};

}  // namespace wb

#endif /* WB_ASK_MODEL_HPP */
