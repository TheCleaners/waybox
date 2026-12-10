#ifndef WB_AGENT_TOOL_LIST_HPP
#define WB_AGENT_TOOL_LIST_HPP

/*
 * How many tools an agent sees (doc/agent-tools.md, "How many tools an
 * agent sees"): what it's listed, and the gateway that reaches the rest.
 *
 * - The first layer, listed to every agent: the compositor's tools and the
 *   hub's own (desktop, ui); with List= naming providers, theirs too, in
 *   the order named; with List=all, every tool it may call.
 * - The rest through the gateway's three tools (tools__search,
 *   tools__describe, tools__call), listed whenever a tool is left to them.
 * - MaxListedTools caps any list, the gateway's tools counted: past it,
 *   the rest are left to the gateway, in the order above.
 *
 * settings.ini, a distribution's then the user's, each key over the one
 * before (listing grants nothing: no confirmation):
 *
 *   [Profile trusted]
 *   List=org.example.Notes;org.example.Mail
 *
 * Pure; unit-tested.
 */
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "catalog.hpp"
#include "waybox/json.hpp"

namespace wb::agent {

/* The gateway's tools (the hub's own: their short name is reserved). */
inline constexpr std::string_view kGatewayProvider = "tools";
inline constexpr std::string_view kSearchTool = "tools__search";
inline constexpr std::string_view kDescribeTool = "tools__describe";
inline constexpr std::string_view kCallTool = "tools__call";
bool gateway_tool(std::string_view name);

struct ListChoice {
	bool all = false;
	std::vector<std::string> ids;  /* providers listed besides the first layer, in order */
	bool operator==(const ListChoice &) const = default;
};

struct ListSettings {
	std::unordered_map<std::string, ListChoice> profiles;
	/* One file's [Profile NAME] List= over what's set; what's wrong in notes. */
	void apply(std::string_view ini_text, std::vector<std::string> &notes);
	/* A profile's (the first layer alone if it says nothing). */
	ListChoice for_profile(const std::string &profile) const;
	bool operator==(const ListSettings &) const = default;
};

/* What an agent is listed, of the tools it may call (`allowed`, in the
 * catalog's order): their indexes, in the order listed; `gateway`: the
 * gateway's tools listed too (some left to them). */
struct Listing {
	std::vector<size_t> listed;
	bool gateway = false;
	size_t left = 0;  /* tools reached only through the gateway */
};
Listing list_for(const std::vector<const OfferedTool *> &allowed, const ListChoice &choice, size_t cap);

/* The gateway's tools' definitions, as agents get them. */
json::Array gateway_definitions();

/* tools__search: of `allowed`, those matching `query` (each word, any case,
 * in the name, the title or the description), best first (the most words,
 * then in the name), at most `limit`; an empty query matches all. */
std::vector<size_t> search_tools(const std::vector<const OfferedTool *> &allowed, std::string_view query,
		size_t limit, size_t *matched = nullptr);
/* A tool's description as search shows it: its first line, at most 200
 * bytes (cut at a character). */
std::string short_description(const std::string &description);

}  // namespace wb::agent

#endif /* WB_AGENT_TOOL_LIST_HPP */
