#ifndef WB_AGENT_JSON_SCHEMA_HPP
#define WB_AGENT_JSON_SCHEMA_HPP

/*
 * A call's arguments checked against its tool's input schema before it's
 * dispatched (doc/agent-tools.md, "Why a manifest at all"): JSON Schema's
 * validation keywords (2020-12), the ones tools use: type, enum, const, the
 * number bounds and multipleOf, minLength and maxLength (in code points),
 * pattern, items and prefixItems, minItems, maxItems, uniqueItems,
 * contains (min/maxContains), properties, required, additionalProperties,
 * patternProperties, propertyNames, min/maxProperties, dependentRequired,
 * allOf, anyOf, oneOf, not, if/then/else, and local $ref ("#/$defs/...").
 * Patterns go by GLib's regular expressions (PCRE2: a match too costly is
 * refused, not let through), where it's built with GLib
 * (WB_SCHEMA_GREGEX: the hub is); a reference that can't be followed is
 * refused too, and so is a check that takes more than a bounded amount of
 * work (a schema that refers to itself over and over). Keywords it doesn't check (format, a hint in JSON Schema
 * itself; remote references; newer ones) are ignored, as JSON Schema
 * ignores keywords it doesn't know: schema_unchecked names them, for the
 * user reviewing the tool. Pure; unit-tested.
 */
#include <optional>
#include <string>
#include <vector>

#include "waybox/json.hpp"

namespace wb::agent {

/* Why `value` doesn't fit `schema` ("window: a string, not a number"), or
 * nothing if it does. */
std::optional<std::string> schema_mismatch(const json::Value &schema, const json::Value &value);
/* A local reference ("#/$defs/Point") in `root`, followed; nullptr if it
 * isn't one or points at nothing. */
const json::Value *schema_resolve(const json::Value &root, const std::string &ref);
/* The keywords in `schema` (anywhere in it) that schema_mismatch doesn't
 * check, sorted: "format", say. None: it checks all of it. */
std::vector<std::string> schema_unchecked(const json::Value &schema);

}  // namespace wb::agent

#endif /* WB_AGENT_JSON_SCHEMA_HPP */
