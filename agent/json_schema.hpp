#ifndef WB_AGENT_JSON_SCHEMA_HPP
#define WB_AGENT_JSON_SCHEMA_HPP

/*
 * A call's arguments checked against its tool's input schema before it's
 * dispatched (doc/agent-tools.md, "Why a manifest at all"): the part of
 * JSON Schema tools use. type (one or a list), properties, required,
 * additionalProperties (false, or a schema), enum, const, minimum, maximum,
 * exclusiveMinimum, exclusiveMaximum, minLength, maxLength (in code
 * points), items, minItems, maxItems, anyOf, oneOf, allOf. Other keywords
 * (format, pattern, $ref...) are ignored, as JSON Schema ignores keywords
 * it doesn't know: a schema relying on them is checked as far as this
 * goes, never refused for it. Pure; unit-tested.
 */
#include <optional>
#include <string>

#include "waybox/json.hpp"

namespace wb::agent {

/* Why `value` doesn't fit `schema` ("window: a string, not a number"), or
 * nothing if it does. */
std::optional<std::string> schema_mismatch(const json::Value &schema, const json::Value &value);

}  // namespace wb::agent

#endif /* WB_AGENT_JSON_SCHEMA_HPP */
