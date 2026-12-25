/*
 * A consent question's content and its answering (ask_model.hpp).
 */
#include "waybox/ask_model.hpp"

#include <algorithm>
#include <cmath>
#include <ctime>
#include <string_view>
#include <cctype>
#include <cstdio>

#include "../agent/mcp_agent.hpp"

namespace wb {

namespace {

/* One UTF-8 character's length at `i`, 0 if it isn't one. */
size_t char_len(const std::string &s, size_t i, uint32_t &cp) {
	unsigned char b = static_cast<unsigned char>(s[i]);
	size_t len = b < 0x80 ? 1 : (b >> 5) == 0x6 ? 2 : (b >> 4) == 0xe ? 3 : (b >> 3) == 0x1e ? 4 : 0;
	if (len == 0 || i + len > s.size())
		return 0;
	cp = len == 1 ? b : b & (0xff >> (len + 1));
	for (size_t k = 1; k < len; ++k) {
		unsigned char c = static_cast<unsigned char>(s[i + k]);
		if ((c & 0xc0) != 0x80)
			return 0;
		cp = (cp << 6) | (c & 0x3f);
	}
	static const uint32_t least[] = {0, 0, 0x80, 0x800, 0x10000};
	if (cp < least[len] || (cp >= 0xd800 && cp <= 0xdfff) || cp > 0x10ffff)
		return 0;
	return len;
}

}  // namespace

std::string ProviderFacts::highest() const {
	static constexpr std::string_view kOrder[] = {"read", "content", "ui", "act", "destroy", "capture",
			"input", "exec"};
	size_t at = 0;
	bool any = false;
	auto count = [&](const std::string &s) {
		for (size_t i = 0; i < std::size(kOrder); ++i)
			if (s == kOrder[i]) {
				at = std::max(at, i);
				any = true;
			}
	};
	for (const ProviderTool &t : tools)
		count(t.sensitivity);
	for (const std::string &s : more_tools)
		count(s);
	return any ? std::string(kOrder[at]) : std::string();
}

void AskModel::toggle_tool(size_t i) {
	if (i >= q_.provider_card.tools.size())
		return;
	tool_open_.resize(q_.provider_card.tools.size());
	tool_open_[i] = !tool_open_[i];
	tool_sel_ = i;
}

AskModel::AskModel(AskQuestion q, double input_pause_ms)
	: q_(std::move(q)), expanded_(q_.expanded), pause_ms_(input_pause_ms) {
	buttons_.push_back(Button::ShowAll);
	buttons_.push_back(Button::Deny);
	if (q_.confirm)
		buttons_.push_back(Button::Confirm);  /* (a confirmation: yes or no, nothing else) */
	else for (const std::string &s : q_.scopes) {
		if (s == "once")
			buttons_.push_back(Button::Once);
		else if (s == "session")
			buttons_.push_back(Button::Session);
		else if (s == "timed" && (q_.timed_for > 0 || q_.kind == "ask_private"))  /* (its "any app") */
			buttons_.push_back(Button::Timed);
	}
	/* The lasting no's: a tool's question (not a private window's), and a
	 * confirmation a program asked for on its own. */
	if (!q_.confirm && !q_.local && q_.kind != "ask_private") {
		buttons_.push_back(Button::KeepDenying);
		buttons_.push_back(Button::KeepDenyingSession);
	} else if (q_.confirm && q_.by_program && q_.can_mute && !q_.local) {
		buttons_.push_back(Button::Mute5m);
		buttons_.push_back(Button::Mute1h);
		buttons_.push_back(Button::MuteTomorrow);
	}
	focus_ = 1;  /* Deny */
}

std::string AskModel::lasting_lead() const {
	for (Button b : buttons_) {
		if (b == Button::KeepDenying)
			return "Keep denying:";
		if (b == Button::Mute5m)
			return "Don't ask again for:";
	}
	return {};
}

namespace {

/* Seconds until the next local midnight (at least a minute). */
int64_t until_tomorrow() {
	time_t now = time(nullptr);
	struct tm t {};
	localtime_r(&now, &t);
	t.tm_hour = 24;
	t.tm_min = t.tm_sec = 0;
	t.tm_isdst = -1;
	return std::max<int64_t>(60, static_cast<int64_t>(mktime(&t) - now));
}

}  // namespace

void AskModel::seen(double now_ms) {
	if (!is_seen())
		accept_from_ = now_ms + pause_ms_;
}

void AskModel::show() {
	unseen();
	focus_ = 1;
}

double AskModel::input_time(uint32_t time_msec, double now_ms, bool settled) {
	constexpr uint32_t kOldest = 60'000;  /* (older, or later than now: another clock's) */
	double now = std::floor(now_ms);
	/* (both wrap around at 32 bits) */
	uint32_t ago = static_cast<uint32_t>(static_cast<uint64_t>(now)) - time_msec;
	if (ago <= kOldest)
		return now - ago;
	return settled ? now_ms : -kNever;
}

AskModel::Answer AskModel::choose(Button b) {
	Answer a;
	switch (b) {
	case Button::ShowAll:
		expanded_ = !expanded_;
		scroll_ = 0;
		return a;
	case Button::Deny: a.answer = "deny"; break;
	case Button::Once: a.answer = "once"; break;
	case Button::Session: a.answer = "session"; break;
	case Button::Timed: a.answer = "timed"; a.timed_for = q_.timed_for; break;
	case Button::Confirm: a.answer = "yes"; break;
	case Button::KeepDenying: a.answer = "deny"; a.keep_for = 15 * 60; break;
	case Button::KeepDenyingSession: a.answer = "deny"; a.keep_for = 0; break;
	case Button::Mute5m: a.answer = "no"; a.mute_for = 5 * 60; break;
	case Button::Mute1h: a.answer = "no"; a.mute_for = 3600; break;
	case Button::MuteTomorrow: a.answer = "no"; a.mute_for = until_tomorrow(); break;
	}
	a.given = true;
	return a;
}

AskModel::Answer AskModel::key(const std::string &name, double at_ms) {
	/* A provider's card: Up and Down move along its tools, Space unfolds
	 * one; never an answer, so not held back by the pause. */
	if (size_t n = q_.provider_card.tools.size(); provider_rows() && n > 0) {
		if (name == "Down") {
			tool_sel_ = std::min(tool_sel_ + 1, n - 1);
			return {};
		}
		if (name == "Up") {
			tool_sel_ = tool_sel_ > 0 ? tool_sel_ - 1 : 0;
			return {};
		}
		if (name == "space") {
			toggle_tool(tool_sel_);
			return {};
		}
	}
	if (!accepting(at_ms))
		return {};
	size_t n = buttons_.size();
	if (name == "Escape")
		return choose(Button::Deny);
	if (name == "Right" || name == "Tab") {
		focus_ = (focus_ + 1) % n;
	} else if (name == "Left" || name == "ISO_Left_Tab") {
		focus_ = (focus_ + n - 1) % n;
	} else if (name == "Down" && expanded_) {
		++scroll_;
	} else if (name == "Up" && expanded_ && scroll_ > 0) {
		--scroll_;
	} else if ((name == "Next" || name == "Page_Down") && expanded_) {
		scroll_ += kPage;
	} else if ((name == "Prior" || name == "Page_Up") && expanded_) {
		scroll_ -= std::min(scroll_, kPage);
	} else if (name == "Return" || name == "KP_Enter" || name == "space") {
		return choose(buttons_[focus_]);
	}
	return {};
}

AskModel::Answer AskModel::press(size_t button, double at_ms) {
	if (!accepting(at_ms) || button >= buttons_.size())
		return {};
	focus_ = button;
	return choose(buttons_[button]);
}

std::string AskModel::label_for(Button b, uint32_t timed_for, bool confirm, const std::string &kind) {
	bool resume = kind == "resume";
	if (kind == "ask_private") {  /* (asking about a private window) */
		switch (b) {
		case Button::Deny: return "Cancel";
		case Button::Once: return "Share It";
		case Button::Session: return "Share, Don't Ask for This App";
		case Button::Timed: return "Share, Don't Ask for Any App";
		default: break;
		}
	}
	switch (b) {
	case Button::ShowAll: return "Show all";
	case Button::Deny:
		return resume ? "Stay Stopped" : kind == "provider" ? "Not Now" : kind == "portal" ? "Deny"
				: confirm ? "Keep As Is" : "Deny";
	case Button::Confirm: return resume ? "Resume" : kind == "provider" ? "Approve" : "Allow";
	case Button::Once: return "Allow Once";
	case Button::Session: return "Allow This Session";
	case Button::Timed: {
		uint32_t min = (timed_for + 59) / 60;
		if (min < 60)
			return "Allow for " + std::to_string(min) + (min == 1 ? " Minute" : " Minutes");
		uint32_t h = (min + 59) / 60;
		return "Allow for " + std::to_string(h) + (h == 1 ? " Hour" : " Hours");
	}
	case Button::KeepDenying: return "15 minutes";
	case Button::KeepDenyingSession: return "this session";
	case Button::Mute5m: return "5 minutes";
	case Button::Mute1h: return "1 hour";
	case Button::MuteTomorrow: return "until tomorrow";
	}
	return {};
}

AskModel::Outcome AskModel::outcome_of(const Answer &a, bool confirm, const std::string &kind) {
	if (kind == "resume")
		return a.answer == "yes" ? Outcome{"Resumed", true} : Outcome{"Still stopped", false};
	if (kind == "ask_private")
		return a.answer == "once" ? Outcome{"Shared", true}
				: a.answer == "session" ? Outcome{"Shared; not asked again for this app", true}
				: a.answer == "timed" ? Outcome{"Shared; not asked again for any app", true}
				: Outcome{"Not shared", false};
	if (confirm && a.answer != "yes" && a.mute_for > 0)
		return {"Not now; this program isn't asked again " + std::string(a.mute_for >= 3600 * 3
				? "until tomorrow" : a.mute_for >= 3600 ? "for an hour" : "for 5 minutes"), false};
	if (confirm && kind == "provider")
		return a.answer == "yes" ? Outcome{"Approved", true} : Outcome{"Not approved", false};
	if (confirm && kind == "portal")
		return a.answer == "yes" ? Outcome{"Allowed", true} : Outcome{"Not allowed", false};
	if (confirm)
		return a.answer == "yes" ? Outcome{"Allowed", true} : Outcome{"Kept as is", false};
	if (a.answer == "once")
		return {"Allowed once", true};
	if (a.answer == "session")
		return {"Allowed for this session", true};
	if (a.answer == "timed") {
		/* "Allow for 15 Minutes" → "Allowed for 15 minutes" */
		std::string l = label_for(Button::Timed, a.timed_for).substr(6);
		for (char &c : l)
			c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		return {"Allowed " + l, true};
	}
	if (a.keep_for == 0)
		return {"Denied; not asked again this session", false};
	if (a.keep_for > 0)
		return {"Denied; not asked again for " + std::to_string(a.keep_for / 60) + " minutes", false};
	return {"Denied", false};
}

std::string AskModel::heading_for(const AskQuestion &q) {
	std::string h = escaped(q.tool_title, 60);
	if (!h.empty())
		return h;
	h = escaped(q.tool, 60);
	for (char &c : h)
		if (c == '_' || c == '-')
			c = ' ';
	if (!h.empty())
		h[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(h[0])));
	return h;
}

/* The hub's own escaping: one rule for every surface that shows an
 * agent's text. */
std::string AskModel::escaped(const std::string &s, size_t max) {
	return wb::agent::display_name(s, max);
}

std::string AskModel::lines_text(const std::vector<std::string> &lines) {
	std::string out;
	for (size_t i = 0; i < lines.size(); ++i) {
		if (i > 0)
			out += '\n';
		for (char c : lines[i]) {
			if (c == '\n')
				out += "\\x0a";
			else
				out += c;
		}
	}
	return out;
}

std::vector<std::string> AskModel::argument_lines(size_t width) const {
	std::vector<std::string> out;
	size_t start = 0;
	const std::string &a = q_.arguments;
	while (start <= a.size()) {
		size_t nl = a.find('\n', start);
		std::string line = escaped(a.substr(start, nl == std::string::npos ? std::string::npos : nl - start),
				static_cast<size_t>(-1));
		/* Wrapped by characters (UTF-8 aware), never cut. */
		for (size_t from = 0; from < line.size();) {
			size_t at = from, chars = 0;
			while (at < line.size() && chars < width) {
				uint32_t cp;
				size_t l = char_len(line, at, cp);
				at += l == 0 ? 1 : l;
				++chars;
			}
			out.push_back(line.substr(from, at - from));
			from = at;
		}
		if (nl == std::string::npos)
			break;
		start = nl + 1;
	}
	return out;
}

}  // namespace wb
