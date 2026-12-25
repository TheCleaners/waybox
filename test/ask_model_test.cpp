#include "wb_test.hpp"

#include "waybox/ask_model.hpp"

using wb::AskModel;
using wb::AskQuestion;
using B = AskModel::Button;

namespace {

AskQuestion question() {
	AskQuestion q;
	q.id = 7;
	q.tool = "close_window";
	q.scopes = {"once", "session", "timed"};
	q.timed_for = 900;
	q.arguments = "window: \"abc\"";
	return q;
}

}  // namespace

WB_TEST(ask_buttons_by_scope) {
	AskModel m(question(), 500);
	m.seen(0);
	/* (then the lasting no's: keep denying 15 minutes, this session) */
	WB_CHECK((m.buttons() == std::vector<B>{B::ShowAll, B::Deny, B::Once, B::Session, B::Timed,
			B::KeepDenying, B::KeepDenyingSession}));
	AskQuestion once = question();
	once.scopes = {"once"};
	AskModel m2(once, 500);
	m2.seen(0);
	WB_CHECK((m2.buttons() == std::vector<B>{B::ShowAll, B::Deny, B::Once, B::KeepDenying,
			B::KeepDenyingSession}));
	/* "timed" without a time: not offered. */
	AskQuestion t = question();
	t.timed_for = 0;
	WB_CHECK(AskModel(t, 500).buttons().size() == 6);
	/* Unknown scopes: ignored, never a button. */
	AskQuestion u = question();
	u.scopes = {"forever"};
	WB_CHECK(AskModel(u, 500).buttons().size() == 4);
}

WB_TEST(ask_deny_is_the_default) {
	AskModel m(question(), 500);
	m.seen(0);
	WB_CHECK(m.buttons()[m.focus()] == B::Deny);
	auto a = m.key("Return", 600);
	WB_CHECK(a.given && a.answer == "deny");
	AskModel e(question(), 500);
	e.seen(0);
	WB_CHECK(e.key("Escape", 600).answer == "deny");
}

WB_TEST(ask_input_pause) {
	AskModel m(question(), 500);
	/* Not seen yet: nothing counts, however long it takes. */
	WB_CHECK(!m.is_seen() && !m.accepting(1e12));
	WB_CHECK(!m.key("Return", 1e12).given && !m.press(2, 1e12).given);
	m.seen(1000);
	/* (once: a later frame doesn't start it again) */
	m.seen(1400);
	/* Before InputPause is over: nothing counts, Escape and clicks too. */
	WB_CHECK(!m.key("Right", 1200).given && m.focus() == 1);
	WB_CHECK(!m.key("Return", 1499).given);
	WB_CHECK(!m.key("Escape", 1499).given);
	WB_CHECK(!m.press(2, 1300).given);
	WB_CHECK(m.accepting(1500));
	m.key("Right", 1500);
	/* Changed: nothing counts until it's seen anew; the focus stays. */
	m.unseen();
	WB_CHECK(!m.key("Return", 1600).given && m.focus() == 2);
	m.seen(2000);
	WB_CHECK(!m.key("Return", 2499).given);
	auto a = m.key("Return", 2501);
	WB_CHECK(a.given && a.answer == "once");
	/* Shown again (after another question): the pause again, Deny again. */
	AskModel n(question(), 500);
	n.seen(0);
	n.key("Right", 600);
	n.show();
	WB_CHECK(!n.accepting(2400) && n.buttons()[n.focus()] == B::Deny);
}

WB_TEST(ask_input_time) {
	/* The event's own time, however late it's handled. */
	WB_CHECK(AskModel::input_time(5000, 5000.7, false) == 5000);
	WB_CHECK(AskModel::input_time(3000, 5000.7, true) == 3000);
	/* The 32-bit time wrapped around (every 49.7 days), or about to. */
	double wrap = 4294967296.0;
	WB_CHECK(AskModel::input_time(100, wrap * 3 + 150, true) == wrap * 3 + 100);
	WB_CHECK(AskModel::input_time(4294967286u, wrap + 20, true) == wrap - 10);
	/* Another clock's: now, once the event loop has waited for input since
	 * the pause ended; until then, before anything. */
	for (uint32_t other : {6000u, 900000000u}) {
		WB_CHECK(AskModel::input_time(other, 5000.7, true) == 5000.7);
		WB_CHECK(AskModel::input_time(other, 5000.7, false) < 0);
	}
	AskModel m(question(), 0);
	m.seen(0);
	WB_CHECK(!m.accepting(AskModel::input_time(900000000u, 5000, false)));
}

WB_TEST(ask_keys_and_presses) {
	AskModel m(question(), 0);
	m.seen(0);
	m.key("Right", 1);
	m.key("Right", 1);
	m.key("Right", 1);
	auto a = m.key("space", 1);
	WB_CHECK(a.answer == "timed" && a.timed_for == 900);
	AskModel w(question(), 0);
	w.seen(0);
	/* Left from Deny: Show All, which opens the full view, no answer. */
	w.key("Left", 1);
	WB_CHECK(w.buttons()[w.focus()] == B::ShowAll);
	WB_CHECK(!w.key("Return", 1).given && w.expanded());
	w.key("Down", 1);
	WB_CHECK(w.scroll() == 1);
	/* A press: that button's answer. */
	AskModel p(question(), 0);
	p.seen(0);
	WB_CHECK(p.press(3, 1).answer == "session");
	WB_CHECK(!p.press(99, 1).given);
}

WB_TEST(ask_labels) {
	WB_CHECK(AskModel::label_for(B::Timed, 900) == "Allow for 15 Minutes");
	WB_CHECK(AskModel::label_for(B::Timed, 60) == "Allow for 1 Minute");
	WB_CHECK(AskModel::label_for(B::Timed, 7200) == "Allow for 2 Hours");
	/* Asking about a private window: the compositor's own card. */
	WB_CHECK(AskModel::label_for(B::Deny, 0, false, "ask_private") == "Cancel");
	WB_CHECK(AskModel::label_for(B::Once, 0, false, "ask_private") == "Share It");
	WB_CHECK(AskModel::label_for(B::Session, 0, false, "ask_private") == "Share, Don't Ask for This App");
	WB_CHECK(AskModel::label_for(B::Timed, 900, false, "ask_private") == "Share, Don't Ask for Any App");
	/* A provider's card: approve it, or not now. */
	WB_CHECK(AskModel::label_for(B::Confirm, 0, true, "provider") == "Approve");
	WB_CHECK(AskModel::label_for(B::Deny, 0, true, "provider") == "Not Now");
	WB_CHECK(AskModel::label_for(B::Deny, 0, true, "level") == "Keep As Is");
	/* A sandboxed app through the Agent portal: allow it, or deny. */
	WB_CHECK(AskModel::label_for(B::Confirm, 0, true, "portal") == "Allow");
	WB_CHECK(AskModel::label_for(B::Deny, 0, true, "portal") == "Deny");
	using A = AskModel::Answer;
	WB_CHECK(AskModel::outcome_of(A{true, "once", 0}, false, "ask_private").text == "Shared");
	WB_CHECK(AskModel::outcome_of(A{true, "yes", 0}, true, "provider").text == "Approved");
	WB_CHECK(!AskModel::outcome_of(A{true, "no", 0}, true, "provider").allowed);
	WB_CHECK(AskModel::outcome_of(A{true, "yes", 0}, true, "portal").text == "Allowed");
	WB_CHECK(AskModel::outcome_of(A{true, "no", 0}, true, "portal").text == "Not allowed");
	WB_CHECK(!AskModel::outcome_of(A{true, "deny", 0}, false, "ask_private").allowed);
	/* All four answers on its card (its "any app" has no time to show). */
	wb::AskQuestion pq;
	pq.local = true;
	pq.kind = "ask_private";
	pq.scopes = {"once", "session", "timed"};
	AskModel pm(pq, 0);
	pm.seen(0);
	WB_CHECK(pm.buttons().size() == 5 && pm.buttons().back() == B::Timed);
	WB_CHECK(AskModel::label_for(B::Deny, 0) == "Deny");
	WB_CHECK(AskModel::label_for(B::ShowAll, 0) == "Show all");
}

WB_TEST(ask_outcomes) {
	auto out = [](const char *answer, uint32_t timed_for, bool confirm) {
		AskModel::Answer a;
		a.given = true;
		a.answer = answer;
		a.timed_for = timed_for;
		return AskModel::outcome_of(a, confirm);
	};
	WB_CHECK(out("once", 0, false).text == "Allowed once" && out("once", 0, false).allowed);
	WB_CHECK(out("session", 0, false).text == "Allowed for this session");
	WB_CHECK(out("timed", 900, false).text == "Allowed for 15 minutes");
	WB_CHECK(out("timed", 3600, false).text == "Allowed for 1 hour");
	WB_CHECK(out("deny", 0, false).text == "Denied" && !out("deny", 0, false).allowed);
	WB_CHECK(out("yes", 0, true).text == "Allowed" && out("yes", 0, true).allowed);
	WB_CHECK(out("deny", 0, true).text == "Kept as is" && !out("deny", 0, true).allowed);
}

WB_TEST(ask_resume) {
	WB_CHECK(AskModel::label_for(B::Deny, 0, true, "resume") == "Stay Stopped");
	WB_CHECK(AskModel::label_for(B::Confirm, 0, true, "resume") == "Resume");
	AskModel::Answer yes{true, "yes", 0}, no{true, "deny", 0};
	WB_CHECK(AskModel::outcome_of(yes, true, "resume").text == "Resumed" &&
			AskModel::outcome_of(yes, true, "resume").allowed);
	WB_CHECK(AskModel::outcome_of(no, true, "resume").text == "Still stopped");
	/* (a settings confirmation's, unchanged) */
	WB_CHECK(AskModel::label_for(B::Deny, 0, true) == "Keep As Is");
}

WB_TEST(ask_heading) {
	AskQuestion q = question();
	WB_CHECK(AskModel::heading_for(q) == "Close window");  /* (no title: the name, readable) */
	q.tool_title = "Close a window";
	WB_CHECK(AskModel::heading_for(q) == "Close a window");
	q.tool_title = "Close\x1b[2J a\u202ewindow";  /* escaped, as any provider text */
	WB_CHECK(AskModel::heading_for(q).find('\x1b') == std::string::npos);
}

WB_TEST(ask_agent_text_escaped) {
	/* A claim that tries to look like the compositor's own words. */
	WB_CHECK(AskModel::escaped("Claude\n\xe2\x80\xae" "evil", 64) == "Claude\\x0a\\u202eevil");
	AskQuestion q = question();
	q.arguments = std::string("cmd: rm -rf ~\x1b[2K\nnext: ") + std::string(30, 'x');
	AskModel m(q, 0);
	m.seen(0);
	auto lines = m.argument_lines(20);
	/* Escaped, and wrapped (never cut): every character is there. */
	WB_CHECK(lines[0] == "cmd: rm -rf ~\\x1b[2K");
	size_t total = 0;
	for (const std::string &l : lines)
		total += l.size();
	WB_CHECK(total == std::string("cmd: rm -rf ~\\x1b[2K").size() + 6 + 30);
	/* An opened-up question starts expanded. */
	AskQuestion x = question();
	x.expanded = true;
	WB_CHECK(AskModel(x, 0).expanded());
}

WB_TEST(ask_model_provider_rows) {
	wb::AskQuestion q;
	q.confirm = true;
	q.kind = "provider";
	q.provider_card.given = true;
	q.provider_card.tools = {{"a", "", "read", "local", "", "", {}, 0, ""}, {"b", "", "act", "local", "", "", {}, 0, ""},
			{"c", "", "content", "local", "", "", {}, 0, ""}};
	WB_CHECK(q.provider_card.highest() == "act");
	wb::AskModel m(q, 500);
	m.seen(0);
	/* Up and Down move along the tools, held at the ends; never an answer,
	 * not even in the pause. */
	WB_CHECK(!m.key("Down", 10).given && m.tool_selected() == 1);
	m.key("Down", 10);
	m.key("Down", 10);
	WB_CHECK(m.tool_selected() == 2);
	m.key("Up", 10);
	WB_CHECK(m.tool_selected() == 1);
	/* Space unfolds the selected one, and folds it again. */
	WB_CHECK(!m.key("space", 10).given && m.tool_open(1) && !m.tool_open(0));
	m.key("space", 10);
	WB_CHECK(!m.tool_open(1));
	/* A click's toggle selects it too; a row past the end does nothing. */
	m.toggle_tool(2);
	WB_CHECK(m.tool_open(2) && m.tool_selected() == 2);
	m.toggle_tool(9);
	WB_CHECK(m.tool_selected() == 2);
	WB_CHECK(!m.program_open());
	m.toggle_program();
	WB_CHECK(m.program_open());
	/* Return still answers (after the pause): its focused answer, Not Now. */
	WB_CHECK(m.key("Return", 600).given);
	wb::ProviderFacts none;
	WB_CHECK(none.highest().empty());
}

WB_TEST(ask_model_keep_saying_no) {
	using B = wb::AskModel::Button;
	/* A tool's question: "keep denying", last; Deny still the default. */
	wb::AskQuestion q;
	q.scopes = {"once", "session"};
	wb::AskModel m(q, 0);
	m.seen(0);
	WB_CHECK(m.lasting_lead() == "Keep denying:");
	WB_CHECK(m.buttons().back() == B::KeepDenyingSession && m.buttons()[m.focus()] == B::Deny);
	size_t keep = 0;
	for (size_t i = 0; i < m.buttons().size(); ++i)
		if (m.buttons()[i] == B::KeepDenying)
			keep = i;
	auto a = m.press(keep, 10);
	WB_CHECK(a.given && a.answer == "deny" && a.keep_for == 900);
	WB_CHECK(wb::AskModel::outcome_of(a, false).text == "Denied; not asked again for 15 minutes");
	/* Return answers Deny, never a lasting one. */
	wb::AskModel r(q, 0);
	r.seen(0);
	auto plain = r.key("Return", 10);
	WB_CHECK(plain.answer == "deny" && plain.keep_for == -1);
	/* A program's confirmation: "don't ask again"; the user's: none. */
	wb::AskQuestion c;
	c.confirm = true;
	c.kind = "provider";
	c.by_program = true;
	wb::AskModel pm(c, 0);
	pm.seen(0);
	WB_CHECK(pm.lasting_lead() == "Don't ask again for:" && pm.buttons().back() == B::MuteTomorrow);
	auto mute = pm.press(pm.buttons().size() - 2, 10);  /* (1 hour) */
	WB_CHECK(mute.answer == "no" && mute.mute_for == 3600);
	WB_CHECK(wb::AskModel::outcome_of(mute, true, "provider").text == "Not now; this program isn't asked again for an hour");
	/* None to mute (an interpreter running inline code): no mute offered. */
	c.can_mute = false;
	WB_CHECK(wb::AskModel(c, 0).lasting_lead().empty());
	c.can_mute = true;
	c.by_program = false;
	WB_CHECK(wb::AskModel(c, 0).lasting_lead().empty());
	/* Nor a private window's, nor the compositor's own. */
	wb::AskQuestion priv;
	priv.kind = "ask_private";
	WB_CHECK(wb::AskModel(priv, 0).lasting_lead().empty());
}

WB_TEST(ask_model_provider_shows_everything) {
	wb::AskQuestion q;
	q.confirm = true;
	q.kind = "provider";
	q.provider_card.given = true;
	q.provider_card.tools = {{"a", "", "read", "local", "", "", {}, 0, ""}};
	/* A tool past those laid out still counts toward the highest. */
	q.provider_card.more_tools = {"exec"};
	WB_CHECK(q.provider_card.highest() == "exec");
	q.arguments = "one\ntwo";
	wb::AskModel m(q, 0);
	m.seen(0);
	WB_CHECK(m.provider_rows());
	m.press(0, 10);  /* (Show all) */
	WB_CHECK(!m.provider_rows() && m.expanded());
	/* The keys scroll it; Space on a row has no row to unfold. */
	m.key("Down", 10);
	m.key("Page_Down", 10);
	WB_CHECK(m.scroll() == 1 + wb::AskModel::kPage && m.tool_selected() == 0);
	m.key("Page_Up", 10);
	m.key("Page_Up", 10);
	WB_CHECK(m.scroll() == 0);
	m.press(0, 10);  /* (Show all) */
	WB_CHECK(m.provider_rows());
}

WB_TEST(ask_model_a_line_break_forges_no_line) {
	wb::AskQuestion q;
	q.confirm = true;
	q.kind = "binding";
	q.summary = {"Label: x\nProfile: safe", "Profile: full"};
	q.arguments = wb::AskModel::lines_text(q.summary);
	auto lines = wb::AskModel(q, 0).argument_lines(80);
	WB_CHECK(lines.size() == 2 && lines[0] == "Label: x\\x0aProfile: safe" && lines[1] == "Profile: full");
	WB_CHECK(wb::AskModel::lines_text({}).empty());
}
