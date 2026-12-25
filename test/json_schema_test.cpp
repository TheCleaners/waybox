/* A call's arguments against its tool's input schema (agent/json_schema.hpp). */
#include "wb_test.hpp"
#include "../agent/json_schema.hpp"

using wb::agent::schema_mismatch;
using wb::agent::schema_unchecked;
namespace json = wb::json;

namespace {

json::Value parse(const char *text) {
	return *json::parse(text);
}

bool fits(const char *schema, const char *value) {
	return !schema_mismatch(parse(schema), parse(value));
}

std::string why(const char *schema, const char *value) {
	return schema_mismatch(parse(schema), parse(value)).value_or("");
}

const char *kWindow = R"({"type":"object","properties":{
	"window":{"type":"string","minLength":1,"maxLength":64},
	"x":{"type":"integer","minimum":-100,"maximum":100},
	"state":{"enum":["maximized","minimized"]},
	"tags":{"type":"array","items":{"type":"string"},"maxItems":2}},
	"required":["window"],"additionalProperties":false})";

}  // namespace

WB_TEST(schema_fits) {
	WB_CHECK(fits(kWindow, R"({"window":"w-1"})"));
	WB_CHECK(fits(kWindow, R"({"window":"w-1","x":-3,"state":"minimized","tags":["a","b"]})"));
	WB_CHECK(fits(kWindow, R"({"window":"w-1","x":7.0})"));  /* (7.0 is whole) */
	/* An empty or missing schema, or true: anything. */
	WB_CHECK(fits("{}", R"({"anything":[1,2]})"));
	WB_CHECK(fits("true", "42"));
	/* Keywords not checked here are ignored, never refused for (format: a
	 * hint, in JSON Schema too). */
	WB_CHECK(fits(R"({"type":"string","format":"email"})", R"("not an address")"));
	WB_CHECK(fits(R"({"type":["string","null"]})", "null"));
}

WB_TEST(schema_mismatches_said) {
	WB_CHECK(why(kWindow, "{}") == "the arguments: window is required");
	WB_CHECK(why(kWindow, R"({"window":3})") == "window: a string, not a number");
	WB_CHECK(why(kWindow, R"({"window":""})") == "window: at least 1 characters");
	WB_CHECK(why(kWindow, R"({"window":"w","x":1.5})") == "x: a whole number, not a number");
	WB_CHECK(why(kWindow, R"({"window":"w","x":101})") == "x: at most 100");
	WB_CHECK(why(kWindow, R"({"window":"w","state":"gone"})") == "state: not one of the values it takes");
	WB_CHECK(why(kWindow, R"({"window":"w","tags":["a",1]})") == "tags[1]: a string, not a number");
	WB_CHECK(why(kWindow, R"({"window":"w","tags":["a","b","c"]})") == "tags: at most 2 items");
	WB_CHECK(why(kWindow, R"({"window":"w","colour":"red"})") == "colour: not an argument it takes");
	WB_CHECK(why(kWindow, "[]") == "the arguments: an object, not a list");
	/* Code points, not bytes: "é" is one. */
	WB_CHECK(fits(R"({"type":"string","maxLength":1})", "\"\xc3\xa9\""));
	WB_CHECK(!fits("false", "1"));
	/* anyOf, oneOf, allOf. */
	const char *either = R"({"anyOf":[{"type":"string"},{"type":"integer"}]})";
	WB_CHECK(fits(either, "3") && fits(either, R"("x")") && !fits(either, "true"));
	const char *one = R"({"oneOf":[{"type":"number"},{"type":"integer"}]})";
	WB_CHECK(fits(one, "1.5") && !fits(one, "2"));  /* (2 fits both) */
	WB_CHECK(!fits(R"({"allOf":[{"type":"integer"},{"minimum":5}]})", "3"));
	/* additionalProperties as a schema. */
	WB_CHECK(!fits(R"({"additionalProperties":{"type":"string"}})", R"({"a":1})"));
	/* Nesting past the limit: refused, not walked. */
	std::string deep_schema, deep_value;
	for (int i = 0; i < 40; ++i) {
		deep_schema += R"({"type":"array","items":)";
		deep_value += "[";
	}
	deep_schema += "{}";
	deep_value += "1";
	for (int i = 0; i < 40; ++i) {
		deep_schema += "}";
		deep_value += "]";
	}
	WB_CHECK(schema_mismatch(*json::parse(deep_schema), *json::parse(deep_value)).has_value());
}

WB_TEST(schema_more_keywords) {
	WB_CHECK(!fits(R"({"multipleOf":0.5})", "1.25") && fits(R"({"multipleOf":0.5})", "1.5"));
	WB_CHECK(fits(R"({"multipleOf":0.1})", "0.3"));  /* (not refused for rounding) */
	WB_CHECK(why(R"({"uniqueItems":true})", R"([1,{"a":2},1.0])") == "the arguments: each item once");
	WB_CHECK(fits(R"({"uniqueItems":true})", R"([1,"1",[1]])"));
	/* prefixItems: each its own; items: the rest. */
	const char *pair = R"({"prefixItems":[{"type":"string"},{"type":"integer"}],"items":false})";
	WB_CHECK(fits(pair, R"(["x",1])") && !fits(pair, R"([1,1])") && !fits(pair, R"(["x",1,2])"));
	WB_CHECK(!fits(R"({"contains":{"type":"string"}})", "[1,2]"));
	WB_CHECK(!fits(R"({"contains":{"type":"string"},"maxContains":1})", R"(["a","b"])"));
	WB_CHECK(!fits(R"({"minProperties":1})", "{}") && !fits(R"({"maxProperties":1})", R"({"a":1,"b":2})"));
	WB_CHECK(why(R"({"dependentRequired":{"to":["from"]}})", R"({"to":1})") == "the arguments: from goes with to");
	WB_CHECK(!fits(R"({"propertyNames":{"maxLength":2}})", R"({"long":1})"));
	WB_CHECK(!fits(R"({"not":{"type":"string"}})", R"("x")") && fits(R"({"not":{"type":"string"}})", "1"));
	const char *cond = R"({"if":{"properties":{"kind":{"const":"file"}}},"then":{"required":["path"]},
		"else":{"required":["url"]}})";
	WB_CHECK(fits(cond, R"({"kind":"file","path":"/x"})") && !fits(cond, R"({"kind":"file"})"));
	WB_CHECK(!fits(cond, R"({"kind":"link"})") && fits(cond, R"({"kind":"link","url":"u"})"));
	/* Local references, as Pydantic-made schemas have them. */
	const char *refs = R"({"type":"object","properties":{"at":{"$ref":"#/$defs/Point"}},
		"$defs":{"Point":{"type":"object","properties":{"x":{"type":"integer"}},"required":["x"]}}})";
	WB_CHECK(fits(refs, R"({"at":{"x":1}})"));
	WB_CHECK(why(refs, R"({"at":{"x":"1"}})") == "at.x: a whole number, not a string");
	WB_CHECK(why(refs, R"({"at":{}})") == "at: x is required");
	WB_CHECK(why(R"({"$ref":"#/$defs/Nothing"})", "1") ==
			"the arguments: its schema refers to #/$defs/Nothing, which isn't in it");
	WB_CHECK(fits(R"({"$defs":{"a~b":{"type":"string"}},"$ref":"#/$defs/a~0b"})", R"("s")"));
}

#ifdef WB_SCHEMA_GREGEX
WB_TEST(schema_patterns) {
	WB_CHECK(why(R"({"type":"string","pattern":"^x"})", R"("y")") == "the arguments: not in the form it takes (^x)");
	WB_CHECK(fits(R"({"pattern":"b"})", R"("abc")"));  /* (unanchored) */
	WB_CHECK(why(R"({"pattern":"("})", R"("a")") == "the arguments: can't be checked against its pattern");
	const char *pp = R"({"patternProperties":{"^n_":{"type":"integer"}},"additionalProperties":false})";
	WB_CHECK(fits(pp, R"({"n_a":1})") && !fits(pp, R"({"n_a":"1"})") && !fits(pp, R"({"other":1})"));
	/* A match too costly (catastrophic backtracking): refused, quickly. */
	std::string text(40, 'a');
	text += "!";
	WB_CHECK(!fits(R"({"pattern":"^(a+)+$"})", ("\"" + text + "\"").c_str()));
}
#endif

WB_TEST(schema_unchecked_named) {
	WB_CHECK(schema_unchecked(*json::parse(kWindow)).empty());
	auto u = schema_unchecked(*json::parse(R"({"properties":{"mail":{"type":"string","format":"email"},
		"format":{"type":"string"}},"$defs":{"X":{"unevaluatedProperties":false}},
		"items":{"$ref":"https://example.com/s.json"}})"));
	WB_CHECK((u == std::vector<std::string>{"$ref", "format", "unevaluatedProperties"}));
}

WB_TEST(schema_bounded_work) {
	/* Refers to itself, several ways at once: no end to it; refused with
	 * the limit named, under "not" too. */
	auto limit = [](const std::string &w) { return w.find("more than 200000 steps") != std::string::npos ||
			w.find("nested too deep") != std::string::npos; };
	WB_CHECK(limit(why(R"({"anyOf":[{"$ref":"#"},{"$ref":"#"},{"$ref":"#"},{"$ref":"#"}]})", "{}")));
	WB_CHECK(limit(why(R"({"not":{"$ref":"#"}})", "{}")));
	WB_CHECK(limit(why(R"({"not":{"allOf":[{"$ref":"#"}]}})", "{}")));
	/* It ends in each of its branches, but there are too many. */
	std::string s = R"({"$defs":{"d0":{"type":"object"})";
	for (int i = 1; i <= 12; ++i) {
		std::string r = "{\"$ref\":\"#/$defs/d" + std::to_string(i - 1) + "\"}";
		s += ",\"d" + std::to_string(i) + "\":{\"allOf\":[" + r + "," + r + "," + r + "," + r + "]}";
	}
	s += R"(},"$ref":"#/$defs/d12"})";
	WB_CHECK(why(s.c_str(), "{}").find("more than 200000 steps") != std::string::npos);
	/* A reference nowhere isn't a value that doesn't fit: "not" says no more. */
	WB_CHECK(!fits(R"({"not":{"$ref":"#/$defs/None"}})", "1"));
	WB_CHECK(!fits(R"({"anyOf":[{"$ref":"#/$defs/None"},{"type":"integer"}]})", "1"));
	/* A tree, by a schema that refers to itself: fine; and a large call. */
	const char *tree = R"({"type":"object","properties":{"kids":{"type":"array","items":{"$ref":"#"}}}})";
	WB_CHECK(fits(tree, R"({"kids":[{"kids":[{"kids":[]},{}]},{}]})"));
	std::string many = "[";
	for (int i = 0; i < 20000; ++i)
		many += (i ? "," : "") + std::string(R"({"id":)") + std::to_string(i) + R"(,"on":true})";
	many += "]";
	WB_CHECK(fits(R"({"type":"array","items":{"type":"object","properties":{"id":{"type":"integer"},
		"on":{"type":"boolean"}},"required":["id"]}})", many.c_str()));
}
