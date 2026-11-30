#include "dbus_tools.hpp"

#include <algorithm>
#include <cctype>
#include <format>
#include <string_view>

#include "waybox/glib_ptr.hpp"

namespace wb::agent::dbus {

namespace {

constexpr std::string_view kIntegers = "ynqiuxth";

std::string annotation(GDBusAnnotationInfo **annotations, const char *key) {
	const char *v = g_dbus_annotation_info_lookup(annotations, key);
	return v != nullptr ? v : "";
}

/* The sensitivities a manifest takes, the least guarded first. */
constexpr std::string_view kOrder[] = {"read", "content", "ui", "act", "destroy", "capture", "input", "exec"};

/* Its place in kOrder; -1 if it isn't one. */
int rank(std::string_view s) {
	auto it = std::ranges::find(kOrder, s);
	return it == std::end(kOrder) ? -1 : static_cast<int>(it - std::begin(kOrder));
}

/* The user's say; else the program's own hint where it's stricter than the
 * careful default (a program can't lower its own guard: a lower hint is
 * kept as `suggested`, for the user to take or not); else the default. */
std::string sensitivity_of(const InterfaceSettings &settings, const std::string &member,
		GDBusAnnotationInfo **annotations, const char *fallback, std::string *suggested) {
	std::string hint = annotation(annotations, kSensitivityAnnotation);
	if (rank(hint) >= 0 && rank(hint) < rank(fallback))
		*suggested = hint;
	if (auto it = settings.sensitivity.find(member); it != settings.sensitivity.end() && rank(it->second) >= 0)
		return it->second;  /* (the user's say) */
	if (rank(hint) > rank(fallback))
		return hint;  /* (stricter, by the program's own say) */
	return fallback;
}

json::Object service_arg() {
	return json::Object{{"type", "string"},
			{"description", "Which program, by its bus name (list_ names them); left out: the only one"}};
}

}  // namespace

std::optional<json::Object> schema_for(std::string_view sig) {
	if (sig.size() == 1) {
		char c = sig[0];
		if (c == 's' || c == 'o' || c == 'g')
			return json::Object{{"type", "string"}};
		if (c == 'b')
			return json::Object{{"type", "boolean"}};
		if (c == 'd')
			return json::Object{{"type", "number"}};
		if (kIntegers.find(c) != std::string_view::npos && c != 'h')
			return json::Object{{"type", "integer"}};
		return std::nullopt;  /* (v, h: not a tool's to give) */
	}
	if (sig == "a{sv}" || sig == "a{ss}")
		return json::Object{{"type", "object"}};
	if (sig.size() == 2 && sig[0] == 'a')
		if (auto item = schema_for(sig.substr(1)))
			return json::Object{{"type", "array"}, {"items", *item}};
	return std::nullopt;
}

GVariant *variant_from(const json::Value &v, std::string_view sig, std::string *why) {
	auto fail = [&](const char *what) -> GVariant * {
		*why = std::format("not {} (D-Bus type {})", what, sig);
		return nullptr;
	};
	if (sig.size() == 1) {
		char c = sig[0];
		if (c == 's' || c == 'o' || c == 'g') {
			const std::string *s = v.string();
			if (s == nullptr)
				return fail("a string");
			if (c == 'o' && !g_variant_is_object_path(s->c_str()))
				return fail("an object path");
			if (c == 'g' && !g_variant_is_signature(s->c_str()))
				return fail("a signature");
			return c == 's' ? g_variant_new_string(s->c_str())
					: c == 'o' ? g_variant_new_object_path(s->c_str()) : g_variant_new_signature(s->c_str());
		}
		if (c == 'b') {
			const bool *b = v.boolean();
			return b != nullptr ? g_variant_new_boolean(*b) : fail("true or false");
		}
		const double *n = v.number();
		if (n == nullptr)
			return fail("a number");
		if (c == 'd')
			return g_variant_new_double(*n);
		if (*n != static_cast<double>(static_cast<int64_t>(*n)))
			return fail("a whole number");
		auto i = static_cast<int64_t>(*n);
		switch (c) {
		case 'y': return i >= 0 && i <= 255 ? g_variant_new_byte(static_cast<guchar>(i)) : fail("0 to 255");
		case 'n': return i >= INT16_MIN && i <= INT16_MAX ? g_variant_new_int16(static_cast<gint16>(i)) : fail("a 16-bit number");
		case 'q': return i >= 0 && i <= UINT16_MAX ? g_variant_new_uint16(static_cast<guint16>(i)) : fail("an unsigned 16-bit number");
		case 'i': return i >= INT32_MIN && i <= INT32_MAX ? g_variant_new_int32(static_cast<gint32>(i)) : fail("a 32-bit number");
		case 'u': return i >= 0 && i <= UINT32_MAX ? g_variant_new_uint32(static_cast<guint32>(i)) : fail("an unsigned 32-bit number");
		case 'x': return g_variant_new_int64(i);
		case 't': return i >= 0 ? g_variant_new_uint64(static_cast<guint64>(i)) : fail("an unsigned number");
		default: return fail("a value a tool can give");
		}
	}
	if (sig == "a{sv}" || sig == "a{ss}") {
		const json::Object *o = v.object();
		if (o == nullptr)
			return fail("an object");
		GVariantBuilder b;
		g_variant_builder_init(&b, G_VARIANT_TYPE(std::string(sig).c_str()));
		for (const auto &[k, x] : *o) {
			if (sig == "a{ss}") {
				if (x.string() == nullptr)
					return fail("an object of strings");
				g_variant_builder_add(&b, "{ss}", k.c_str(), x.string()->c_str());
				continue;
			}
			/* (a{sv}: each value as its JSON says: string, boolean, number) */
			GVariant *inner = x.string() ? g_variant_new_string(x.string()->c_str())
					: x.boolean() ? g_variant_new_boolean(*x.boolean())
					: x.number() ? g_variant_new_double(*x.number()) : nullptr;
			if (inner == nullptr) {
				g_variant_builder_clear(&b);
				return fail("an object of strings, booleans and numbers");
			}
			g_variant_builder_add(&b, "{sv}", k.c_str(), inner);
		}
		return g_variant_builder_end(&b);
	}
	if (sig.size() == 2 && sig[0] == 'a') {
		const json::Array *a = v.array();
		if (a == nullptr)
			return fail("an array");
		GVariantBuilder b;
		g_variant_builder_init(&b, G_VARIANT_TYPE(std::string(sig).c_str()));
		for (const json::Value &x : *a) {
			GVariant *item = variant_from(x, sig.substr(1), why);
			if (item == nullptr) {
				g_variant_builder_clear(&b);
				return nullptr;
			}
			g_variant_builder_add_value(&b, item);
		}
		return g_variant_builder_end(&b);
	}
	return fail("a value a tool can give");
}

json::Value json_from(GVariant *v) {
	if (v == nullptr)
		return json::Value();
	switch (g_variant_classify(v)) {
	case G_VARIANT_CLASS_BOOLEAN: return json::Value(static_cast<bool>(g_variant_get_boolean(v)));
	case G_VARIANT_CLASS_BYTE: return json::Value(static_cast<double>(g_variant_get_byte(v)));
	case G_VARIANT_CLASS_INT16: return json::Value(static_cast<double>(g_variant_get_int16(v)));
	case G_VARIANT_CLASS_UINT16: return json::Value(static_cast<double>(g_variant_get_uint16(v)));
	case G_VARIANT_CLASS_INT32: return json::Value(static_cast<double>(g_variant_get_int32(v)));
	case G_VARIANT_CLASS_UINT32: return json::Value(static_cast<double>(g_variant_get_uint32(v)));
	case G_VARIANT_CLASS_INT64: return json::Value(static_cast<double>(g_variant_get_int64(v)));
	case G_VARIANT_CLASS_UINT64: return json::Value(static_cast<double>(g_variant_get_uint64(v)));
	case G_VARIANT_CLASS_HANDLE: return json::Value(static_cast<double>(g_variant_get_handle(v)));
	case G_VARIANT_CLASS_DOUBLE: return json::Value(g_variant_get_double(v));
	case G_VARIANT_CLASS_STRING:
	case G_VARIANT_CLASS_OBJECT_PATH:
	case G_VARIANT_CLASS_SIGNATURE: return json::Value(std::string(g_variant_get_string(v, nullptr)));
	case G_VARIANT_CLASS_VARIANT: {
		wb::GVariantPtr inner(g_variant_get_variant(v));
		return json_from(inner.get());
	}
	case G_VARIANT_CLASS_MAYBE: {
		wb::GVariantPtr inner(g_variant_get_maybe(v));
		return json_from(inner.get());
	}
	case G_VARIANT_CLASS_ARRAY: {
		/* (a dictionary with string keys: an object) */
		const GVariantType *t = g_variant_get_type(v);
		if (g_variant_type_is_dict_entry(g_variant_type_element(t)) &&
				g_variant_type_equal(g_variant_type_key(g_variant_type_element(t)), G_VARIANT_TYPE_STRING)) {
			json::Object o;
			for (gsize i = 0; i < g_variant_n_children(v); ++i) {
				wb::GVariantPtr entry(g_variant_get_child_value(v, i));
				wb::GVariantPtr key(g_variant_get_child_value(entry.get(), 0));
				wb::GVariantPtr value(g_variant_get_child_value(entry.get(), 1));
				o[g_variant_get_string(key.get(), nullptr)] = json_from(value.get());
			}
			return json::Value(std::move(o));
		}
		[[fallthrough]];
	}
	case G_VARIANT_CLASS_TUPLE:
	case G_VARIANT_CLASS_DICT_ENTRY: {
		json::Array a;
		for (gsize i = 0; i < g_variant_n_children(v); ++i) {
			wb::GVariantPtr child(g_variant_get_child_value(v, i));
			a.push_back(json_from(child.get()));
		}
		return json::Value(std::move(a));
	}
	}
	return json::Value();
}

std::string snake_case(std::string_view name) {
	std::string out;
	for (size_t i = 0; i < name.size(); ++i) {
		auto c = static_cast<unsigned char>(name[i]);
		if (std::isupper(c)) {
			/* (a word starts: after a lowercase or digit, or before a lowercase
			 * that ends an acronym: "GetURLFor" → "get_url_for") */
			bool after = i > 0 && (std::islower(static_cast<unsigned char>(name[i - 1])) ||
					std::isdigit(static_cast<unsigned char>(name[i - 1])));
			bool before = i > 0 && i + 1 < name.size() && std::isupper(static_cast<unsigned char>(name[i - 1])) &&
					std::islower(static_cast<unsigned char>(name[i + 1]));
			if ((after || before) && !out.empty() && out.back() != '_')
				out += '_';
			out += static_cast<char>(std::tolower(c));
		} else if (std::isalnum(c)) {
			out += static_cast<char>(c);
		} else if (!out.empty() && out.back() != '_') {
			out += '_';
		}
	}
	while (!out.empty() && out.back() == '_')
		out.pop_back();
	return out;
}

std::string interface_prefix(std::string_view interface) {
	size_t last = interface.rfind('.');
	size_t before = last == std::string_view::npos || last == 0 ? std::string_view::npos
			: interface.rfind('.', last - 1);
	std::string_view tail = before == std::string_view::npos ? interface : interface.substr(before + 1);
	return snake_case(tail);
}

std::vector<Tool> tools_for(const GDBusInterfaceInfo *info, const InterfaceSettings &settings,
		std::vector<std::string> *skipped) {
	std::vector<Tool> tools;
	std::string iface = info->name, prefix = interface_prefix(iface);
	/* Which programs provide it: read. */
	Tool list;
	list.name = "list_" + prefix;
	list.interface = iface;
	list.kind = Tool::Kind::List;
	list.sensitivity = "read";
	list.description = std::format("Lists the programs providing {} (their bus names)", iface);
	list.input_schema = json::Object{{"type", "object"}, {"properties", json::Object{}},
			{"additionalProperties", false}};
	tools.push_back(std::move(list));
	/* Its readable properties: content (what a program shows of itself). */
	bool readable = false;
	for (GDBusPropertyInfo **p = info->properties; p != nullptr && *p != nullptr; ++p)
		readable = readable || ((*p)->flags & G_DBUS_PROPERTY_INFO_FLAGS_READABLE);
	if (readable) {
		Tool get;
		get.name = "get_" + prefix;
		get.interface = iface;
		get.kind = Tool::Kind::Get;
		get.sensitivity = sensitivity_of(settings, "(properties)", info->annotations, "content", &get.suggested);
		get.description = std::format("Reads the properties of {} from a program providing it", iface);
		get.input_schema = json::Object{{"type", "object"}, {"properties", json::Object{{"service", service_arg()}}},
				{"additionalProperties", false}};
		tools.push_back(std::move(get));
	}
	/* Each method: destroy unless said otherwise (a method can do anything). */
	for (GDBusMethodInfo **m = info->methods; m != nullptr && *m != nullptr; ++m) {
		Tool t;
		t.name = prefix + "_" + snake_case((*m)->name);
		t.interface = iface;
		t.member = (*m)->name;
		t.kind = Tool::Kind::Call;
		t.sensitivity = sensitivity_of(settings, t.member, (*m)->annotations, "destroy", &t.suggested);
		std::string doc = annotation((*m)->annotations, kDescriptionAnnotation);
		t.description = !doc.empty() ? doc : std::format("Calls {} on {}", t.member, iface);
		json::Object props{{"service", service_arg()}};
		json::Array required;
		bool ok = true;
		int unnamed = 0;
		for (GDBusArgInfo **a = (*m)->in_args; a != nullptr && *a != nullptr; ++a) {
			auto schema = schema_for((*a)->signature);
			if (!schema) {
				ok = false;
				break;
			}
			std::string name = (*a)->name != nullptr && *(*a)->name ? (*a)->name
					: "arg" + std::to_string(unnamed++);
			props[name] = *schema;
			required.push_back(name);
			t.arg_names.push_back(name);
			t.arg_signatures.emplace_back((*a)->signature);
		}
		if (!ok) {
			if (skipped != nullptr)
				skipped->push_back(iface + "." + t.member + ": an argument no tool can give");
			continue;
		}
		t.input_schema = json::Object{{"type", "object"}, {"properties", props}, {"required", required},
				{"additionalProperties", false}};
		tools.push_back(std::move(t));
	}
	return tools;
}

json::Object definition(const Tool &t) {
	return json::Object{{"name", t.name}, {"description", t.description}, {"inputSchema", t.input_schema}};
}

std::string manifest_text(const std::string &exec, const std::vector<Tool> &tools) {
	std::string out = "# Written by waybox-dbus-tools from the interfaces turned on in\n"
			"# agents/tools/dbus.ini, as the programs on the bus describe them.\n"
			"[Provider]\nVersion=1\nId=org.waybox.DBus\nName=Programs on the session bus\n"
			"Icon=network-workgroup\nMode=activated\nExec=" + exec + "\n"
			"Description=Tools generated from the D-Bus interfaces you turned on\n";
	for (const Tool &t : tools) {
		out += std::format("\n[Tool {}]\n", t.name);
		if (!t.suggested.empty())
			out += std::format("# (the program suggests {}: dbus.ini's Sensitivity.{}= takes it)\n", t.suggested,
					t.kind == Tool::Kind::Get ? std::string("(properties)") : t.member);
		out += std::format("Sensitivity={}\nDescription={}\nUntrusted=yes\n", t.sensitivity, t.description);
	}
	return out;
}

}  // namespace wb::agent::dbus
