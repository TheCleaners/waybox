#include "wb_test.hpp"

#include "../agent/shim_session.hpp"
#include "waybox/json.hpp"

using namespace wb;
using wb::agent::ShimSession;

namespace {

json::Value parse(const std::string &s) { return *json::parse(s); }

const std::string kMeta = R"("_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28","io.modelcontextprotocol/clientCapabilities":{}})";

}  // namespace

WB_TEST(shim_older_session_replayed) {
	ShimSession s;
	s.from_agent(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25"}})");
	WB_CHECK(s.from_hub(R"({"jsonrpc":"2.0","id":1,"result":{"protocolVersion":"2025-11-25"}})"));
	s.from_agent(R"({"jsonrpc":"2.0","method":"notifications/initialized"})");
	s.from_agent(R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"x"}})");
	s.from_agent(R"({"jsonrpc":"2.0","id":3,"method":"tools/list"})");
	WB_CHECK(s.unanswered() == 2);
	/* The hub goes: the call's outcome is unknown; the list is asked again. */
	auto owed = s.lost();
	WB_CHECK(owed.size() == 2 && s.unanswered() == 0);
	/* (in no particular order) */
	auto by_id = [&](double id) {
		for (const std::string &o : owed)
			if (*parse(o).get("id")->number() == id)
				return parse(o);
		return json::Value(nullptr);
	};
	json::Value call = by_id(2);
	WB_CHECK(*call.get("result")->get("isError")->boolean());
	WB_CHECK(call.get("result")->get("content")->array()->at(0).str("text").find("may or may not") !=
			std::string::npos);
	WB_CHECK(call.get("result")->get("resultType") == nullptr);
	WB_CHECK(by_id(3).get("error") != nullptr);
	/* The replay: its initialize under the shim's own id, then initialized. */
	auto replay = s.replay();
	WB_CHECK(replay.size() == 2 && parse(replay[0]).str("method") == "initialize" &&
			parse(replay[0]).get("id")->string() != nullptr &&
			parse(replay[1]).str("method") == "notifications/initialized");
	/* Its answer isn't the agent's; later ones are. */
	WB_CHECK(!s.from_hub(R"({"jsonrpc":"2.0","id":"waybox-mcp:replayed-initialize","result":{}})"));
	WB_CHECK(s.from_hub(R"({"jsonrpc":"2.0","id":4,"result":{}})"));
	auto told = s.after_replay();
	WB_CHECK(told.size() == 1 && parse(told[0]).str("method") == "notifications/tools/list_changed");
}

WB_TEST(shim_stateless_listens_replayed) {
	ShimSession s;
	s.from_agent(R"({"jsonrpc":"2.0","id":"l1","method":"subscriptions/listen","params":{)" + kMeta +
			R"(,"notifications":{"toolsListChanged":true}}})");
	s.from_agent(R"({"jsonrpc":"2.0","id":"l2","method":"subscriptions/listen","params":{)" + kMeta +
			R"(,"notifications":{}}})");
	WB_CHECK(s.from_hub(R"({"jsonrpc":"2.0","method":"notifications/subscriptions/acknowledged","params":{"_meta":{"io.modelcontextprotocol/subscriptionId":"l1"}}})"));
	/* A listen cancelled by the agent isn't replayed. */
	s.from_agent(R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":"l2"}})");
	s.from_agent(R"({"jsonrpc":"2.0","id":5,"method":"tools/call","params":{"name":"x",)" + kMeta + "}}");
	auto owed = s.lost();
	/* (stateless: the result carries resultType) */
	WB_CHECK(owed.size() == 1 && parse(owed[0]).get("result")->str("resultType") == "complete");
	auto replay = s.replay();
	WB_CHECK(replay.size() == 1 && parse(replay[0]).str("id") == "l1");
	/* The new acknowledgement is swallowed once; another later isn't. */
	std::string ack = R"({"jsonrpc":"2.0","method":"notifications/subscriptions/acknowledged","params":{"_meta":{"io.modelcontextprotocol/subscriptionId":"l1"}}})";
	WB_CHECK(!s.from_hub(ack));
	WB_CHECK(s.from_hub(ack));
	auto told = s.after_replay();
	WB_CHECK(told.size() == 1 && parse(told[0]).get("params")->get("_meta")->str(
			"io.modelcontextprotocol/subscriptionId") == "l1");
}

WB_TEST(shim_answered_calls_not_owed) {
	ShimSession s;
	s.from_agent(R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"x"}})");
	s.from_hub(R"({"jsonrpc":"2.0","id":1,"result":{}})");
	s.from_agent(R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"x"}})");
	s.from_agent(R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":2}})");
	WB_CHECK(s.lost().empty());
	/* A listen ended by the hub (its response) isn't replayed. */
	s.from_agent(R"({"jsonrpc":"2.0","id":"l","method":"subscriptions/listen","params":{)" + kMeta + "}}");
	s.from_hub(R"({"jsonrpc":"2.0","id":"l","result":{}})");
	WB_CHECK(s.replay().empty() && s.after_replay().empty());
}

WB_TEST(shim_unanswered_initialize_answered_by_the_next_hub) {
	ShimSession s;
	const std::string init = R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25"}})";
	s.from_agent(init);
	s.from_agent(R"({"jsonrpc":"2.0","id":2,"method":"ping"})");
	/* Nothing is owed for it yet; the ping is told to ask again. */
	auto owed = s.lost();
	WB_CHECK(owed.size() == 1 && *parse(owed[0]).get("id")->number() == 2);
	/* As it was sent, its answer the agent's. */
	auto replay = s.replay();
	WB_CHECK(replay.size() == 1 && replay[0] == init);
	WB_CHECK(s.after_replay().empty());
	/* (that hub gone too, before answering) */
	WB_CHECK(s.lost().empty());
	WB_CHECK(s.replay().size() == 1);
	WB_CHECK(s.from_hub(R"({"jsonrpc":"2.0","id":1,"result":{}})"));
	/* Answered: from here on replayed under the shim's own id. */
	s.lost();
	replay = s.replay();
	WB_CHECK(replay.size() == 1 && parse(replay[0]).get("id")->string() != nullptr);
	WB_CHECK(s.after_replay().size() == 1);
}
