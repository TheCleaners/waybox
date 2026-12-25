/*
 * What the shim keeps of an agent's MCP session (shim_session.hpp).
 */
#include "shim_session.hpp"

#include <algorithm>

#include "waybox/json.hpp"

namespace wb::agent {

namespace {

constexpr const char *kReplayInit = "\"waybox-mcp:replayed-initialize\"";
constexpr const char *kVersionKey = "io.modelcontextprotocol/protocolVersion";
constexpr const char *kSubscriptionKey = "io.modelcontextprotocol/subscriptionId";

bool has_id(const json::Value &m) {
	const json::Value *id = m.get("id");
	return id != nullptr && (id->string() != nullptr || id->number() != nullptr);
}

}  // namespace

void ShimSession::from_agent(std::string_view line) {
	auto m = json::parse(line);
	if (!m || m->object() == nullptr)
		return;
	std::string method = m->str("method");
	if (method.empty())
		return;  /* (a response of the agent's: nothing to keep) */
	if (!has_id(*m)) {
		if (method == "notifications/initialized")
			initialized_ = std::string(line);
		if (method == "notifications/cancelled")
			if (const json::Value *p = m->get("params"))
				if (const json::Value *rid = p->get("requestId")) {
					std::string key = json::dump(*rid);
					listens_.erase(key);
					tool_listens_.erase(key);
					pending_.erase(key);
				}
		return;
	}
	std::string key = json::dump(*m->get("id"));
	const json::Value *params = m->get("params");
	const json::Value *meta = params != nullptr ? params->get("_meta") : nullptr;
	bool stateless = meta != nullptr && meta->get(kVersionKey) != nullptr;
	if (method == "initialize")
		initialize_ = std::string(line);
	if (method == "subscriptions/listen") {
		listens_[key] = std::string(line);
		const json::Value *n = params != nullptr ? params->get("notifications") : nullptr;
		const json::Value *t = n != nullptr ? n->get("toolsListChanged") : nullptr;
		if (t != nullptr && t->boolean() != nullptr && *t->boolean())
			tool_listens_.insert(key);
		return;  /* (open until it ends: not a request awaiting an answer) */
	}
	pending_[key] = Pending{method, key, stateless};
}

bool ShimSession::from_hub(std::string_view line) {
	auto m = json::parse(line);
	if (!m || m->object() == nullptr)
		return true;
	std::string method = m->str("method");
	if (method.empty() && has_id(*m)) {
		std::string key = json::dump(*m->get("id"));
		if (swallow_replies_.erase(key))
			return false;
		pending_.erase(key);
		/* A listen's response: its stream ended. */
		listens_.erase(key);
		tool_listens_.erase(key);
		return true;
	}
	if (method == "notifications/subscriptions/acknowledged") {
		const json::Value *p = m->get("params");
		const json::Value *meta = p != nullptr ? p->get("_meta") : nullptr;
		const json::Value *sid = meta != nullptr ? meta->get(kSubscriptionKey) : nullptr;
		if (sid != nullptr && swallow_acks_.erase(json::dump(*sid)))
			return false;
	}
	return true;
}

std::vector<std::string> ShimSession::lost() {
	std::vector<std::string> out;
	for (const auto &[key, p] : pending_) {
		auto id = json::parse(p.id_json);
		if (!id)
			continue;
		if (p.method == "tools/call") {
			json::Object result{
				{"content", json::Array{json::Object{{"type", "text"}, {"text", kHubRestartedText}}}},
				{"isError", true},
			};
			if (p.stateless)
				result["resultType"] = "complete";
			out.push_back(json::dump(json::Object{{"jsonrpc", "2.0"}, {"id", *id},
					{"result", std::move(result)}}));
		} else if (p.method != "initialize") {
			/* Nothing was done: asking again is safe. */
			out.push_back(json::dump(json::Object{{"jsonrpc", "2.0"}, {"id", *id},
					{"error", json::Object{{"code", -32603.0},
							{"message", "the desktop's hub restarted: ask again"}}}}));
		}
	}
	std::erase_if(pending_, [](const auto &e) { return e.second.method != "initialize"; });
	return out;
}

bool ShimSession::initializing() const {
	return std::ranges::any_of(pending_, [](const auto &e) { return e.second.method == "initialize"; });
}

std::vector<std::string> ShimSession::replay() {
	std::vector<std::string> out;
	if (initializing()) {
		/* (never answered: as the agent sent it, and the answer is its) */
		out.push_back(initialize_);
		if (!initialized_.empty())
			out.push_back(initialized_);
	} else if (!initialize_.empty()) {
		/* Its initialize again, under an id of the shim's own: the answer
		 * isn't the agent's to see. */
		auto m = json::parse(initialize_);
		if (m && m->object() != nullptr) {
			json::Object msg = *m->object();
			msg["id"] = *json::parse(kReplayInit);
			swallow_replies_.insert(kReplayInit);
			out.push_back(json::dump(msg));
			if (!initialized_.empty())
				out.push_back(initialized_);
		}
	}
	for (const auto &[key, line] : listens_) {
		/* The same stream, same id: its new acknowledgement swallowed. */
		swallow_acks_.insert(key);
		out.push_back(line);
	}
	return out;
}

std::vector<std::string> ShimSession::after_replay() const {
	std::vector<std::string> out;
	if (!initialize_.empty() && !initializing())
		out.push_back(json::dump(json::Object{{"jsonrpc", "2.0"},
				{"method", "notifications/tools/list_changed"}}));
	for (const std::string &key : tool_listens_) {
		auto id = json::parse(key);
		if (!id)
			continue;
		out.push_back(json::dump(json::Object{
			{"jsonrpc", "2.0"},
			{"method", "notifications/tools/list_changed"},
			{"params", json::Object{{"_meta", json::Object{{kSubscriptionKey, *id}}}}},
		}));
	}
	return out;
}

}  // namespace wb::agent
