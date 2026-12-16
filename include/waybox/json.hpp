#ifndef WB_JSON_HPP
#define WB_JSON_HPP

/*
 * A small JSON value with a parser and a writer, for the IPC socket
 * (newline-delimited JSON). Numbers are doubles; objects are looked up
 * and walked by key, sorted, but one parsed is written back in its keys'
 * order (an agent's form, its fields as it listed them). Pure; unit-tested.
 */
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace wb::json {

struct Value;
using Array = std::vector<Value>;

/* Members by key (a map: its order sorted). `order`: the keys as the text
 * parsed had them, for dump; a key added since goes after them, sorted,
 * and one removed is skipped. Equal objects: the same members, whatever
 * their order. */
struct Object : std::map<std::string, Value> {
	using std::map<std::string, Value>::map;
	Object() = default;
	Object(std::map<std::string, Value> m) : std::map<std::string, Value>(std::move(m)) {}

	std::vector<std::string> order;

	bool operator==(const Object &o) const;
};

struct Value {
	std::variant<std::nullptr_t, bool, double, std::string, Array, Object> v = nullptr;

	Value() = default;
	Value(std::nullptr_t) {}
	Value(bool b) : v(b) {}
	Value(int i) : v(static_cast<double>(i)) {}
	Value(double d) : v(d) {}
	Value(const char *s) : v(std::string(s)) {}
	Value(std::string s) : v(std::move(s)) {}
	Value(Array a) : v(std::move(a)) {}
	Value(Object o) : v(std::move(o)) {}

	bool is_null() const { return std::holds_alternative<std::nullptr_t>(v); }
	const std::string *string() const { return std::get_if<std::string>(&v); }
	const double *number() const { return std::get_if<double>(&v); }
	const bool *boolean() const { return std::get_if<bool>(&v); }
	const Array *array() const { return std::get_if<Array>(&v); }
	const Object *object() const { return std::get_if<Object>(&v); }
	/* A member of an object, or nullptr. */
	const Value *get(const std::string &key) const;
	/* A member as a string, or `fallback`. */
	std::string str(const std::string &key, const std::string &fallback = "") const;
	bool operator==(const Value &) const = default;
};

inline bool Object::operator==(const Object &o) const {
	using Members = std::map<std::string, Value>;
	return static_cast<const Members &>(*this) == static_cast<const Members &>(o);
}

/* Parse one JSON text (nothing but whitespace after it); nullopt if invalid
 * or nested deeper than 64. */
std::optional<Value> parse(std::string_view text);
/* One line of JSON (no newlines in it). */
std::string dump(const Value &value);

}  // namespace wb::json

#endif
