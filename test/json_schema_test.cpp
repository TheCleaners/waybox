/* A call's arguments against its tool's input schema (agent/json_schema.hpp). */
#include "wb_test.hpp"
#include "../agent/json_schema.hpp"

using wb::agent::schema_mismatch;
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
	/* Keywords not checked here are ignored, never refused for. */
	WB_CHECK(fits(R"({"type":"string","format":"email","pattern":"^x"})", R"("y")"));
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
