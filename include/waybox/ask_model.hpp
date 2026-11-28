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
 * - Input counts only InputPause after the question appeared (or after it
 *   moved up the queue), so a click meant for something else can't land.
 * - Agent-supplied text (the claim, the summary, the arguments) is kept
 *   apart from the compositor's own words, escaped (no control or
 *   bidirectional characters) and bounded.
 * A confirmation (the compositor interface's Confirm: a change that
 * raises power) is drawn and answered the same way: its kind, its lines
 * (what changes), Keep As Is (the default) or Allow.
 * Pure; unit-tested.
 */
#include <cstdint>
#include <string>
#include <vector>

namespace wb {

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
};

class AskModel {
public:
	enum class Button { ShowAll, Deny, Once, Session, Timed, Confirm };
	struct Answer {
		bool given = false;
		std::string answer;   /* "deny", "once", "session", "timed"; "yes" (a confirmation) */
		uint32_t timed_for = 0;
	};

	AskModel(AskQuestion q, double now_ms, double input_pause_ms);

	const AskQuestion &question() const { return q_; }
	/* The buttons, in order (Show all first, then the answers). */
	const std::vector<Button> &buttons() const { return buttons_; }
	size_t focus() const { return focus_; }
	bool expanded() const { return expanded_; }
	/* Input counts from this time on. */
	bool accepting(double now_ms) const { return now_ms >= accept_from_; }
	double accept_from() const { return accept_from_; }
	/* It became the shown question again (after another): the pause anew. */
	void shown(double now_ms);

	/* Keys (named, from the card: "Left", "Right", "Tab", "ISO_Left_Tab",
	 * "Return", "space", "Escape", "Up", "Down"): an answer, if one was
	 * given. Ignored before the pause is over (Escape too: one rule). */
	Answer key(const std::string &name, double now_ms);
	/* A button pressed (from a click). */
	Answer press(size_t button, double now_ms);
	/* The full arguments' view: lines scrolled past. */
	size_t scroll() const { return scroll_; }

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
	/* The full arguments as lines, escaped, each at most `width` chars
	 * (longer ones wrapped, never cut silently). */
	std::vector<std::string> argument_lines(size_t width) const;

private:
	AskQuestion q_;
	std::vector<Button> buttons_;
	size_t focus_ = 0;
	bool expanded_ = false;
	size_t scroll_ = 0;
	double pause_ms_, accept_from_;
	Answer choose(Button b);
};

}  // namespace wb

#endif /* WB_ASK_MODEL_HPP */
