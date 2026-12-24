/*
 * The Agent portal's sessions (portal_sessions.hpp).
 */
#include "portal_sessions.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <ranges>

namespace wb::agent {

std::optional<PortalRole> portal_role(std::string_view name) {
	if (name == "agent")
		return PortalRole::Agent;
	if (name == "provider")
		return PortalRole::Provider;
	return std::nullopt;
}

const char *portal_role_name(PortalRole role) {
	switch (role) {
	case PortalRole::Agent: return "agent";
	case PortalRole::Provider: return "provider";
	case PortalRole::None: break;
	}
	return "none";
}

std::optional<std::string> portal_object_path(std::string_view kind, std::string_view sender,
		std::string_view token) {
	if (token.empty() || token.size() > 64 ||
			!std::ranges::all_of(token, [](char c) {
				return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
			}))
		return std::nullopt;
	/* (a unique name: ":" then digits and dots, as buses give them) */
	if (sender.size() < 2 || sender.front() != ':' ||
			!std::ranges::all_of(sender.substr(1), [](char c) { return (c >= '0' && c <= '9') || c == '.'; }))
		return std::nullopt;
	std::string s(sender.substr(1));
	std::ranges::replace(s, '.', '_');
	return "/org/freedesktop/portal/desktop/" + std::string(kind) + "/" + s + "/" + std::string(token);
}

PortalSession *PortalSessions::create(const std::string &handle, const std::string &sender,
		const std::string &app_id, std::string *why) {
	if (by_handle_.contains(handle)) {
		*why = "a session with that handle exists";
		return nullptr;
	}
	if (std::ranges::count(by_handle_ | std::views::values, sender, &PortalSession::sender) >=
			static_cast<std::ptrdiff_t>(per_sender_)) {
		*why = "too many sessions open on this connection";
		return nullptr;
	}
	PortalSession s;
	s.handle = handle;
	s.sender = sender;
	s.app_id = app_id;
	return &by_handle_.emplace(handle, std::move(s)).first->second;
}

PortalSession *PortalSessions::owned(const std::string &handle, const std::string &sender, std::string *why) {
	auto it = by_handle_.find(handle);
	if (it == by_handle_.end()) {
		*why = "no such session";
		return nullptr;
	}
	if (it->second.sender != sender) {
		*why = "another connection's session";
		return nullptr;
	}
	return &it->second;
}

bool PortalSessions::begin_start(PortalSession &s, PortalRole role, std::string *why) {
	if (role == PortalRole::None) {
		*why = "no role";
		return false;
	}
	if (s.state != PortalSession::State::Created) {
		*why = s.role != role && s.role != PortalRole::None
				? std::string("its role is fixed: ") + portal_role_name(s.role)
				: "started already: a session starts once";
		return false;
	}
	s.role = role;
	s.state = PortalSession::State::Starting;
	return true;
}

void PortalSessions::started(PortalSession &s, const std::string &profile, const std::string &binding) {
	s.state = PortalSession::State::Started;
	s.profile = profile;
	s.binding = binding;
}

void PortalSessions::refused(PortalSession &s) {
	s.state = PortalSession::State::Ended;
}

bool PortalSessions::may_connect(const PortalSession &s, PortalRole role, bool conn_open, std::string *why) {
	if (s.state != PortalSession::State::Started) {
		*why = "not started (Start, answered yes, comes first)";
		return false;
	}
	if (s.role != role) {
		*why = std::string("its role is ") + portal_role_name(s.role) + ", not " + portal_role_name(role);
		return false;
	}
	if (s.conn != 0 && conn_open) {
		*why = "its socket is open already: one at a time";
		return false;
	}
	return true;
}

bool PortalSessions::may_ask(const std::string &app_id, int64_t now_us, size_t per_minute) {
	auto &times = asked_[app_id];
	while (!times.empty() && now_us - times.front() >= 60'000'000)
		times.pop_front();
	if (times.size() >= per_minute)
		return false;
	times.push_back(now_us);
	return true;
}

bool PortalSessions::may_review(PortalSession &s, bool approved, int64_t now_us, size_t per_minute) {
	if (s.role != PortalRole::Provider || s.state != PortalSession::State::Started || s.reviewed ||
			!(s.answered || approved) || !may_ask(s.app_id, now_us, per_minute))
		return false;
	s.reviewed = true;
	return true;
}

std::optional<PortalSession> PortalSessions::end(const std::string &handle) {
	auto node = by_handle_.extract(handle);
	if (node.empty())
		return std::nullopt;
	return std::move(node.mapped());
}

std::vector<PortalSession> PortalSessions::end_sender(const std::string &sender) {
	std::vector<PortalSession> out;
	std::erase_if(by_handle_, [&](auto &kv) {
		if (kv.second.sender != sender)
			return false;
		out.push_back(std::move(kv.second));
		return true;
	});
	return out;
}

std::vector<PortalSession> PortalSessions::end_binding(const std::string &binding) {
	std::vector<PortalSession> out;
	if (binding.empty())
		return out;
	std::erase_if(by_handle_, [&](auto &kv) {
		if (kv.second.binding != binding)
			return false;
		out.push_back(std::move(kv.second));
		return true;
	});
	return out;
}

PortalSession *PortalSessions::find(const std::string &handle) {
	auto it = by_handle_.find(handle);
	return it != by_handle_.end() ? &it->second : nullptr;
}

std::vector<const PortalSession *> PortalSessions::all() const {
	std::vector<const PortalSession *> out;
	for (const PortalSession &s : by_handle_ | std::views::values)
		out.push_back(&s);
	return out;
}

}  // namespace wb::agent
