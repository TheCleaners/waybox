/*
 * Arguments against an input schema (json_schema.hpp).
 */
#include "json_schema.hpp"

#include <algorithm>
#include <cmath>
#include <format>

namespace wb::agent {

namespace {

/* Nesting past this isn't followed: a schema (or a value) that deep is
 * refused, not walked forever. */
constexpr int kMaxDepth = 32;

std::string at(const std::string &path) {
	return path.empty() ? std::string("the arguments") : path;
}

const char *kind_of(const json::Value &v) {
	if (v.is_null()) return "null";
	if (v.boolean()) return "a boolean";
	if (v.number()) return "a number";
	if (v.string()) return "a string";
	if (v.array()) return "a list";
	return "an object";
}

bool is_type(const json::Value &v, const std::string &t) {
	if (t == "null") return v.is_null();
	if (t == "boolean") return v.boolean() != nullptr;
	if (t == "number") return v.number() != nullptr;
	if (t == "integer") return v.number() != nullptr && std::isfinite(*v.number()) &&
			std::floor(*v.number()) == *v.number();
	if (t == "string") return v.string() != nullptr;
	if (t == "array") return v.array() != nullptr;
	if (t == "object") return v.object() != nullptr;
	return true;  /* (a type this doesn't know: not refused for it) */
}

size_t code_points(const std::string &s) {
	size_t n = 0;
	for (unsigned char c : s)
		n += (c & 0xc0) != 0x80;
	return n;
}

std::optional<double> num(const json::Value &schema, const char *key) {
	const json::Value *v = schema.get(key);
	return v != nullptr && v->number() != nullptr ? std::optional<double>(*v->number()) : std::nullopt;
}

std::optional<std::string> check(const json::Value &schema, const json::Value &value,
		const std::string &path, int depth) {
	if (depth > kMaxDepth)
		return at(path) + ": nested too deep to check";
	if (const bool *b = schema.boolean())
		return *b ? std::nullopt : std::optional<std::string>(at(path) + ": not allowed");
	if (schema.object() == nullptr)
		return std::nullopt;
	if (const json::Value *t = schema.get("type")) {
		std::vector<std::string> types;
		if (t->string())
			types.push_back(*t->string());
		else if (t->array())
			for (const json::Value &e : *t->array())
				if (e.string())
					types.push_back(*e.string());
		if (!types.empty() && std::ranges::none_of(types, [&](const std::string &x) { return is_type(value, x); })) {
			std::string want;
			for (size_t i = 0; i < types.size(); ++i)
				want += (i == 0 ? "" : i + 1 == types.size() ? " or " : ", ") +
						(types[i] == "integer" ? std::string("a whole number") : types[i] == "array"
						? "a list" : types[i] == "object" ? "an object" : "a " + types[i]);
			return std::format("{}: {}, not {}", at(path), want, kind_of(value));
		}
	}
	if (const json::Value *e = schema.get("enum"); e && e->array() &&
			std::ranges::none_of(*e->array(), [&](const json::Value &x) { return x == value; }))
		return at(path) + ": not one of the values it takes";
	if (const json::Value *c = schema.get("const"); c && !(*c == value))
		return at(path) + ": not the value it takes";
	if (const double *n = value.number()) {
		if (auto m = num(schema, "minimum"); m && *n < *m)
			return std::format("{}: at least {}", at(path), *m);
		if (auto m = num(schema, "maximum"); m && *n > *m)
			return std::format("{}: at most {}", at(path), *m);
		if (auto m = num(schema, "exclusiveMinimum"); m && *n <= *m)
			return std::format("{}: more than {}", at(path), *m);
		if (auto m = num(schema, "exclusiveMaximum"); m && *n >= *m)
			return std::format("{}: less than {}", at(path), *m);
	}
	if (const std::string *s = value.string()) {
		size_t len = code_points(*s);
		if (auto m = num(schema, "minLength"); m && len < *m)
			return std::format("{}: at least {} characters", at(path), *m);
		if (auto m = num(schema, "maxLength"); m && len > *m)
			return std::format("{}: at most {} characters", at(path), *m);
	}
	if (const json::Array *a = value.array()) {
		if (auto m = num(schema, "minItems"); m && a->size() < *m)
			return std::format("{}: at least {} items", at(path), *m);
		if (auto m = num(schema, "maxItems"); m && a->size() > *m)
			return std::format("{}: at most {} items", at(path), *m);
		if (const json::Value *items = schema.get("items"))
			for (size_t i = 0; i < a->size(); ++i)
				if (auto why = check(*items, (*a)[i], std::format("{}[{}]", at(path), i), depth + 1))
					return why;
	}
	if (const json::Object *o = value.object()) {
		const json::Value *props = schema.get("properties");
		if (const json::Value *req = schema.get("required"); req && req->array())
			for (const json::Value &r : *req->array())
				if (r.string() && !o->contains(*r.string()))
					return std::format("{}: {} is required", at(path), *r.string());
		const json::Value *extra = schema.get("additionalProperties");
		for (const auto &[k, v] : *o) {
			std::string sub = path.empty() ? k : path + "." + k;
			const json::Value *p = props != nullptr ? props->get(k) : nullptr;
			if (p != nullptr) {
				if (auto why = check(*p, v, sub, depth + 1))
					return why;
			} else if (extra != nullptr) {
				if (extra->boolean() && !*extra->boolean())
					return std::format("{}: not an argument it takes", sub);
				if (auto why = check(*extra, v, sub, depth + 1))
					return why;
			}
		}
	}
	if (const json::Value *all = schema.get("allOf"); all && all->array())
		for (const json::Value &s : *all->array())
			if (auto why = check(s, value, path, depth + 1))
				return why;
	if (const json::Value *any = schema.get("anyOf"); any && any->array() && !any->array()->empty() &&
			std::ranges::none_of(*any->array(), [&](const json::Value &s) { return !check(s, value, path, depth + 1); }))
		return at(path) + ": fits none of the forms it takes";
	if (const json::Value *one = schema.get("oneOf"); one && one->array() && !one->array()->empty()) {
		auto fits = std::ranges::count_if(*one->array(), [&](const json::Value &s) { return !check(s, value, path, depth + 1); });
		if (fits != 1)
			return at(path) + (fits == 0 ? ": fits none of the forms it takes" : ": fits more than one of its forms");
	}
	return std::nullopt;
}

}  // namespace

std::optional<std::string> schema_mismatch(const json::Value &schema, const json::Value &value) {
	return check(schema, value, "", 0);
}

}  // namespace wb::agent
