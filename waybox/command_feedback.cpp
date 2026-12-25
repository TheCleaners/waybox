/*
 * A notice when a command the user started fails to start
 * (command_feedback.hpp).
 */
#include "waybox/command_feedback.hpp"

#include <array>
#include <cstdlib>
#include <cstring>
#include <utility>
#include <vector>

#include "waybox/desktop_popup.hpp"
#include "waybox/key_label.hpp"
#include "waybox/mousebind.hpp"
#include "waybox/notifier.hpp"
#include "waybox/numbers.hpp"
#include "waybox/server.h"
#include "waybox/session_store.hpp"
#include "waybox/xdg_shell.h"

namespace wb {

namespace {

constexpr int kPopupMs = 4000;

HeldModifiers held(uint32_t modifiers) {
	return {.super = (modifiers & WLR_MODIFIER_LOGO) != 0,
			.alt = (modifiers & WLR_MODIFIER_ALT) != 0,
			.ctrl = (modifiers & WLR_MODIFIER_CTRL) != 0,
			.shift = (modifiers & WLR_MODIFIER_SHIFT) != 0};
}

std::string joined(const std::vector<std::string> &caps) {
	std::string out;
	for (const std::string &c : caps)
		out += (out.empty() ? "" : "+") + c;
	return out;
}

/* For the log. */
const char *kind_name(CommandFailure::Kind kind) {
	switch (kind) {
	case CommandFailure::Kind::NotStarted:
		return "not started";
	case CommandFailure::Kind::NotFound:
		return "not found";
	case CommandFailure::Kind::NotExecutable:
		return "not executable";
	case CommandFailure::Kind::Crashed:
		return "crashed";
	}
	return "";
}

/* What went wrong, after the program's name. */
std::string reason(const CommandFailure &f) {
	switch (f.kind) {
	case CommandFailure::Kind::NotStarted:
		return std::string(_("couldn't be started")) + " (" + strerror(f.code) + ")";
	case CommandFailure::Kind::NotFound:
		return _("command not found");
	case CommandFailure::Kind::NotExecutable:
		return _("can't be run (no permission, or not a program)");
	case CommandFailure::Kind::Crashed:
		return std::string(_("crashed")) + " (" + strsignal(f.code) + ")";
	}
	return {};
}

}  // namespace

/* Tests shorten the pacing (WAYBOX_TEST_NOTICE_PACE_MS). */
static std::chrono::milliseconds pace() {
	const char *ms = getenv("WAYBOX_TEST_NOTICE_PACE_MS");
	return ms != nullptr ? std::chrono::milliseconds(parse_number<int>(ms).value_or(0))
			: FailurePacer::kSame;
}

CommandFeedback::CommandFeedback(struct wb_server *server) : server_(server), pacer_(pace()) {}
CommandFeedback::~CommandFeedback() = default;

void CommandFeedback::run(const std::string &command, const std::string &action) {
	watch_.run(command, [this, action, program = shown_program(command)](const CommandFailure &f) {
		tell(action, program, f);
	});
}

void CommandFeedback::tell(const std::string &action, const std::string &program,
		const CommandFailure &f) {
	wlr_log(WLR_INFO, "wb-command failed: %s", kind_name(f.kind));
	/* (D-Bus takes only valid UTF-8; a script's text may not be) */
	const std::string what = valid_utf8(program) && !program.empty()
			? "“" + program + "”" : std::string(_("Its command"));
	const std::string name = valid_utf8(action) ? action : std::string(_("Command"));
	notice(name, what + ": " + reason(f));
}

void CommandFeedback::notice(const std::string &name, const std::string &body) {
	const std::string key = name + "\n" + body;
	if (!pacer_.allow(key, FailurePacer::Clock::now())) {
		wlr_log(WLR_INFO, "%s", "wb-command notice paced");
		return;
	}
	const std::string line = name + ": " + body;
	Notifier *notifier = wb_notifier(server_);
	if (notifier == nullptr || notifier->available() == Notifier::Availability::No) {
		show(line);
		return;
	}
	Notifier::Note note;
	note.summary = name;
	note.body = body;
	note.icon = "dialog-error";
	note.replaces = key == last_ ? last_note_ : 0;
	/* (the notifier goes before this does: its callbacks with it) */
	last_note_ = notifier->send(std::move(note), {.sent = [this, line](bool ok, const std::string &) {
		if (!ok)
			show(line);
	}, .action = {}, .closed = {}});
	last_ = key;
}

void CommandFeedback::show(const std::string &text) {
	/* (made each time: in the theme as it is now) */
	popup_ = std::make_unique<DesktopPopup>(server_, wb_osd_style(server_));
	popup_->show(text, kPopupMs);
}

UserAction::UserAction(struct wb_server *server, std::string name)
	: server_(server), before_(std::exchange(server->user_action, std::move(name))) {}

UserAction::~UserAction() {
	server_->user_action = std::move(before_);
}

std::string key_action_name(uint32_t sym, uint32_t modifiers) {
	std::array<char, 64> name{};
	xkb_keysym_get_name(sym, name.data(), name.size());
	return joined(key_caps(rc_key(held(modifiers), name.data())));
}

std::string mouse_action_name(uint32_t button, uint32_t modifiers) {
	const char *name = button == MOUSE_BUTTON_LEFT ? "Left"
			: button == MOUSE_BUTTON_MIDDLE ? "Middle"
			: button == MOUSE_BUTTON_RIGHT ? "Right"
			: button == MOUSE_BUTTON_UP ? "Up"
			: button == MOUSE_BUTTON_DOWN ? "Down" : "Mouse button";
	std::vector<std::string> caps;
	const HeldModifiers h = held(modifiers);
	for (const auto &[on, cap] : {std::pair{h.super, "Super"}, {h.alt, "Alt"},
			{h.ctrl, "Ctrl"}, {h.shift, "Shift"}})
		if (on)
			caps.emplace_back(cap);
	for (std::string &cap : button_caps(name))
		caps.push_back(std::move(cap));
	return joined(caps);
}

}  // namespace wb

void wb_tell_user(struct wb_server *server, const std::string &title, const std::string &body) {
	if (server->command_feedback == nullptr)
		server->command_feedback = std::make_unique<wb::CommandFeedback>(server);
	server->command_feedback->notice(title, body);
}

void wb_run_command(struct wb_server *server, const std::string &command) {
	if (server->user_action.empty()) {
		wb_spawn(command.c_str());
		return;
	}
	if (command.empty())
		return;
	if (server->command_feedback == nullptr)
		server->command_feedback = std::make_unique<wb::CommandFeedback>(server);
	server->command_feedback->run(command, server->user_action);
}
