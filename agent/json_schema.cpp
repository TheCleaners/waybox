/*
 * Arguments against an input schema (json_schema.hpp).
 */
#include "json_schema.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <format>
#include <set>
#include <string_view>
#include <vector>

#ifdef WB_SCHEMA_GREGEX
#include <glib.h>
#endif

namespace wb::agent {

namespace {

/* Nesting past this isn't followed: a schema (or a value) that deep is
 * refused, not walked forever. */
constexpr int kMaxDepth = 32;
/* The work one check may take: a step for each value against each schema,
 * and more where one takes longer (a long list of values, a pattern). A
 * large call takes some thousands; a schema that refers to itself several
 * times over doubles at each level, and has no end of its own. */
constexpr size_t kMaxSteps = 200000;
constexpr size_t kPatternSteps = 100;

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

/* Whether `text` matches `pattern` (ECMA-262, unanchored, as JSON Schema
 * has it); nullopt if that can't be told (it doesn't compile, or the match
 * costs more than PCRE2's bound): refused, not let through. */
std::optional<bool> matches(const std::string &pattern, const std::string &text) {
#ifdef WB_SCHEMA_GREGEX
	GError *err = nullptr;
	GRegex *re = g_regex_new(pattern.c_str(), G_REGEX_DEFAULT, G_REGEX_MATCH_DEFAULT, &err);
	if (re == nullptr) {
		g_clear_error(&err);
		return std::nullopt;
	}
	gboolean hit = g_regex_match_full(re, text.c_str(), static_cast<gssize>(text.size()), 0,
			G_REGEX_MATCH_DEFAULT, nullptr, &err);
	g_regex_unref(re);
	if (err != nullptr) {
		g_clear_error(&err);
		return std::nullopt;
	}
	return hit != FALSE;
#else
	(void) pattern;
	(void) text;
	return true;  /* (not checked here: schema_unchecked says so) */
#endif
}

/* A local reference ("#/$defs/Point": a JSON pointer into the schema it's
 * in); nullptr if it isn't one or points at nothing. */
const json::Value *resolve(const json::Value &root, const std::string &ref) {
	if (ref == "#")
		return &root;
	if (!ref.starts_with("#/"))
		return nullptr;
	const json::Value *at = &root;
	size_t i = 2;
	while (at != nullptr && i <= ref.size()) {
		size_t end = ref.find('/', i);
		if (end == std::string::npos)
			end = ref.size();
		std::string part = ref.substr(i, end - i);
		for (size_t k; (k = part.find("~1")) != std::string::npos;)
			part.replace(k, 2, "/");
		for (size_t k; (k = part.find("~0")) != std::string::npos;)
			part.replace(k, 2, "~");
		if (const json::Array *a = at->array()) {
			size_t n = 0;
			auto [p, ec] = std::from_chars(part.data(), part.data() + part.size(), n);
			at = ec == std::errc() && p == part.data() + part.size() && n < a->size() ? &(*a)[n] : nullptr;
		} else {
			at = at->get(part);
		}
		i = end + 1;
	}
	return at;
}

class Checker {
public:
	explicit Checker(const json::Value &root) : root_(root) {}
	std::optional<std::string> run(const json::Value &value) {
		auto why = check(root_, value, "", 0);
		return stopped_ ? stopped_ : why;
	}

private:
	const json::Value &root_;
	size_t left_ = kMaxSteps;
	/* It can't be told whether the value fits (too much work, too deep, a
	 * pattern or a reference that can't be followed): refused whatever the
	 * rest says, under "not" and in an "anyOf" too. */
	std::optional<std::string> stopped_;

	std::string stop(std::string why) {
		if (!stopped_)
			stopped_ = std::move(why);
		return *stopped_;
	}
	/* `n` steps taken; false once there are none left. */
	bool spend(size_t n, const std::string &path) {
		if (n <= left_) {
			left_ -= n;
			return true;
		}
		left_ = 0;
		stop(std::format("{}: takes more than {} steps to check against the tool's schema", at(path), kMaxSteps));
		return false;
	}
	/* (a value that fits: nothing said) */
	bool fits(const json::Value &schema, const json::Value &value, const std::string &path, int depth) {
		return !check(schema, value, path, depth) && !stopped_;
	}
	std::optional<std::string> check(const json::Value &schema, const json::Value &value,
			const std::string &path, int depth);
};

std::optional<std::string> Checker::check(const json::Value &schema, const json::Value &value,
		const std::string &path, int depth) {
	if (stopped_ || !spend(1 + path.size() / 256, path))  /* (a long path costs too) */
		return stopped_;
	if (depth > kMaxDepth)
		return stop(at(path) + ": nested too deep to check");
	if (const bool *b = schema.boolean())
		return *b ? std::nullopt : std::optional<std::string>(at(path) + ": not allowed");
	if (schema.object() == nullptr)
		return std::nullopt;
	if (const json::Value *r = schema.get("$ref"); r && r->string()) {
		const json::Value *target = resolve(root_, *r->string());
		/* (one that can't be followed: refused, not let through) */
		if (target == nullptr)
			return stop(std::format("{}: its schema refers to {}, which isn't in it", at(path), *r->string()));
		if (auto why = check(*target, value, path, depth + 1))
			return why;
	}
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
	if (const json::Value *e = schema.get("enum"); e && e->array()) {
		if (!spend(e->array()->size(), path))
			return stopped_;
		if (std::ranges::none_of(*e->array(), [&](const json::Value &x) { return x == value; }))
			return at(path) + ": not one of the values it takes";
	}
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
		if (auto m = num(schema, "multipleOf"); m && *m > 0) {
			double q = *n / *m;
			if (!std::isfinite(q) || std::fabs(q - std::round(q)) > 1e-9 * std::max(1.0, std::fabs(q)))
				return std::format("{}: a multiple of {}", at(path), *m);
		}
	}
	if (const std::string *s = value.string()) {
		if (!spend(s->size() / 256, path))
			return stopped_;
		size_t len = code_points(*s);
		if (auto m = num(schema, "minLength"); m && len < *m)
			return std::format("{}: at least {} characters", at(path), *m);
		if (auto m = num(schema, "maxLength"); m && len > *m)
			return std::format("{}: at most {} characters", at(path), *m);
		if (const json::Value *pat = schema.get("pattern"); pat && pat->string()) {
			if (!spend(kPatternSteps, path))
				return stopped_;
			auto hit = matches(*pat->string(), *s);
			if (!hit)
				return stop(std::format("{}: can't be checked against its pattern", at(path)));
			if (!*hit)
				return std::format("{}: not in the form it takes ({})", at(path), *pat->string());
		}
	}
	if (const json::Array *a = value.array()) {
		if (auto m = num(schema, "minItems"); m && a->size() < *m)
			return std::format("{}: at least {} items", at(path), *m);
		if (auto m = num(schema, "maxItems"); m && a->size() > *m)
			return std::format("{}: at most {} items", at(path), *m);
		/* (prefixItems: the first ones, each its own; items: the rest) */
		size_t first = 0;
		if (const json::Value *pre = schema.get("prefixItems"); pre && pre->array()) {
			first = std::min(pre->array()->size(), a->size());
			for (size_t i = 0; i < first; ++i)
				if (auto why = check((*pre->array())[i], (*a)[i], std::format("{}[{}]", at(path), i), depth + 1))
					return why;
		}
		if (const json::Value *items = schema.get("items"))
			for (size_t i = first; i < a->size(); ++i)
				if (auto why = check(*items, (*a)[i], std::format("{}[{}]", at(path), i), depth + 1))
					return why;
		if (const json::Value *u = schema.get("uniqueItems"); u && u->boolean() && *u->boolean()) {
			std::set<std::string> seen;
			for (const json::Value &e : *a) {
				std::string text = json::dump(e);
				if (!spend(1 + text.size() / 256, path))
					return stopped_;
				if (!seen.insert(std::move(text)).second)
					return std::format("{}: each item once", at(path));
			}
		}
		if (const json::Value *c = schema.get("contains")) {
			auto n = static_cast<double>(std::ranges::count_if(*a, [&](const json::Value &e) {
				return fits(*c, e, path, depth + 1);
			}));
			double least = num(schema, "minContains").value_or(1);
			if (n < least)
				return std::format("{}: at least {} of the items it asks for", at(path), least);
			if (auto most = num(schema, "maxContains"); most && n > *most)
				return std::format("{}: at most {} of those items", at(path), *most);
		}
	}
	if (const json::Object *o = value.object()) {
		const json::Value *props = schema.get("properties");
		if (const json::Value *req = schema.get("required"); req && req->array())
			for (const json::Value &r : *req->array()) {
				if (!spend(1, path))
					return stopped_;
				if (r.string() && !o->contains(*r.string()))
					return std::format("{}: {} is required", at(path), *r.string());
			}
		if (auto m = num(schema, "minProperties"); m && o->size() < *m)
			return std::format("{}: at least {} arguments", at(path), *m);
		if (auto m = num(schema, "maxProperties"); m && o->size() > *m)
			return std::format("{}: at most {} arguments", at(path), *m);
		if (const json::Value *dep = schema.get("dependentRequired"); dep && dep->object())
			for (const auto &[k, needs] : *dep->object())
				if (o->contains(k) && needs.array())
					for (const json::Value &r : *needs.array())
						if (r.string() && !o->contains(*r.string()))
							return std::format("{}: {} goes with {}", at(path), *r.string(), k);
		const json::Value *extra = schema.get("additionalProperties");
		const json::Value *patterns = schema.get("patternProperties");
		const json::Value *names = schema.get("propertyNames");
		for (const auto &[k, v] : *o) {
			std::string sub = path.empty() ? k : path + "." + k;
			if (names != nullptr)
				if (auto why = check(*names, json::Value(k), sub, depth + 1))
					return std::format("{}: not a name it takes", sub);
			bool matched = false;
			const json::Value *p = props != nullptr ? props->get(k) : nullptr;
			if (p != nullptr) {
				matched = true;
				if (auto why = check(*p, v, sub, depth + 1))
					return why;
			}
			if (patterns != nullptr && patterns->object())
				for (const auto &[pat, ps] : *patterns->object()) {
					if (!spend(kPatternSteps, sub))
						return stopped_;
					auto hit = matches(pat, k);
					if (!hit)
						return stop(std::format("{}: can't be checked against its pattern", sub));
					if (!*hit)
						continue;
					matched = true;
					if (auto why = check(ps, v, sub, depth + 1))
						return why;
				}
			if (!matched && extra != nullptr) {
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
			std::ranges::none_of(*any->array(), [&](const json::Value &s) { return fits(s, value, path, depth + 1); }))
		return at(path) + ": fits none of the forms it takes";
	if (const json::Value *one = schema.get("oneOf"); one && one->array() && !one->array()->empty()) {
		auto n = std::ranges::count_if(*one->array(), [&](const json::Value &s) { return fits(s, value, path, depth + 1); });
		if (n != 1)
			return at(path) + (n == 0 ? ": fits none of the forms it takes" : ": fits more than one of its forms");
	}
	if (const json::Value *no = schema.get("not"); no && fits(*no, value, path, depth + 1))
		return at(path) + ": a form it doesn't take";
	if (const json::Value *cond = schema.get("if")) {
		const json::Value *branch = fits(*cond, value, path, depth + 1) ? schema.get("then") : schema.get("else");
		if (branch != nullptr)
			if (auto why = check(*branch, value, path, depth + 1))
				return why;
	}
	return std::nullopt;
}

/* Keywords checked here, and those that say nothing to check (notes,
 * names, where definitions are kept). */
constexpr std::string_view kChecked[] = {
	"type", "enum", "const", "minimum", "maximum", "exclusiveMinimum", "exclusiveMaximum",
	"multipleOf", "minLength", "maxLength", "items", "prefixItems", "minItems", "maxItems",
	"uniqueItems", "contains", "minContains", "maxContains", "properties", "required",
	"additionalProperties", "minProperties", "maxProperties", "dependentRequired",
	"propertyNames", "allOf", "anyOf", "oneOf", "not", "if", "then", "else", "$ref",
#ifdef WB_SCHEMA_GREGEX
	"pattern", "patternProperties",
#endif
};
constexpr std::string_view kNotes[] = {
	"title", "description", "default", "examples", "$schema", "$id", "$anchor", "$comment",
	"$defs", "definitions", "readOnly", "writeOnly", "deprecated",
};

/* Subschemas, by how a keyword holds them. */
constexpr std::string_view kOne[] = {"items", "additionalProperties", "propertyNames", "contains",
	"not", "if", "then", "else", "unevaluatedItems", "unevaluatedProperties"};
constexpr std::string_view kList[] = {"allOf", "anyOf", "oneOf", "prefixItems"};
constexpr std::string_view kByName[] = {"properties", "patternProperties", "$defs", "definitions",
	"dependentSchemas"};

void unchecked(const json::Value &schema, std::set<std::string> &out, int depth) {
	const json::Object *o = schema.object();
	if (o == nullptr || depth > kMaxDepth)
		return;
	for (const auto &[k, v] : *o) {
		bool known = std::ranges::find(kChecked, k) != std::end(kChecked) ||
				std::ranges::find(kNotes, k) != std::end(kNotes);
		/* (a remote reference: not followed) */
		if (k == "$ref" && v.string() && !v.string()->starts_with("#"))
			known = false;
		if (!known)
			out.insert(k);
		if (std::ranges::find(kOne, k) != std::end(kOne))
			unchecked(v, out, depth + 1);
		else if (std::ranges::find(kList, k) != std::end(kList) && v.array())
			for (const json::Value &e : *v.array())
				unchecked(e, out, depth + 1);
		else if (std::ranges::find(kByName, k) != std::end(kByName) && v.object())
			for (const auto &[name, e] : *v.object())
				unchecked(e, out, depth + 1);
	}
}

}  // namespace

std::optional<std::string> schema_mismatch(const json::Value &schema, const json::Value &value) {
	return Checker(schema).run(value);
}

const json::Value *schema_resolve(const json::Value &root, const std::string &ref) {
	return resolve(root, ref);
}

std::vector<std::string> schema_unchecked(const json::Value &schema) {
	std::set<std::string> out;
	unchecked(schema, out, 0);
	return {out.begin(), out.end()};
}

}  // namespace wb::agent
