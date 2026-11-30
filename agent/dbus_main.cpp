/*
 * waybox-dbus-tools: tools generated from the D-Bus interfaces the user
 * turned on ($XDG_CONFIG_HOME/agents/tools/dbus.ini), as the programs on
 * the session bus describe them (dbus_tools.hpp). An activated provider
 * (MCP on stdin and stdout); and, with --write-manifest, the writer of its
 * own manifest ($XDG_DATA_HOME/agents/tools/org.waybox.DBus.ini), so a
 * change of interfaces is a changed manifest: shown to the user, every
 * tool on the approval card, before anything is offered.
 *
 * Programs are found by walking their objects' introspection (well-known
 * names only; a few levels and objects each, short timeouts: a hung one is
 * left out). Its own process: blocking calls block only it, within the
 * hub's call timeouts.
 *
 * dbus.ini:
 *   [Interface org.mpris.MediaPlayer2.Player]
 *   Sensitivity.PlayPause=act      (a member's, the user's say)
 *   Sensitivity.(properties)=read  (its properties')
 */
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include <gio/gio.h>
#include <glib/gstdio.h>

#include "dbus_tools.hpp"
#include "provider_stdio.hpp"
#include "waybox/glib_ptr.hpp"
#include "waybox/ini_doc.hpp"

namespace dbus = wb::agent::dbus;
namespace json = wb::json;

namespace {

constexpr int kTimeoutMs = 400;
constexpr int kMaxDepth = 6;
constexpr int kMaxObjects = 64;  /* per program */

GDBusConnection *bus = nullptr;

struct Turned {
	std::string interface;
	dbus::InterfaceSettings settings;
};

std::vector<Turned> read_settings() {
	std::vector<Turned> out;
	std::string path = std::string(g_get_user_config_dir()) + "/agents/tools/dbus.ini";
	wb::GCharPtr text;
	gsize len = 0;
	if (!g_file_get_contents(path.c_str(), wb::out_ptr(text), &len, nullptr))
		return out;
	auto doc = wb::ini::Document::parse(std::string_view(text.get(), len));
	for (const std::string &sec : doc.sections()) {
		if (!sec.starts_with("Interface ") || !g_dbus_is_interface_name(sec.substr(10).c_str()))
			continue;
		Turned t{sec.substr(10), {}};
		for (const auto &[k, v] : doc.entries(sec))
			if (k.starts_with("Sensitivity."))
				t.settings.sensitivity[k.substr(12)] = v;
		out.push_back(std::move(t));
	}
	return out;
}

/* A program's object at `path`, its introspection; null if none in time. */
wb::GVariantPtr introspect(const std::string &name, const std::string &path) {
	return wb::GVariantPtr(g_dbus_connection_call_sync(bus, name.c_str(), path.c_str(),
			"org.freedesktop.DBus.Introspectable", "Introspect", nullptr, G_VARIANT_TYPE("(s)"),
			G_DBUS_CALL_FLAGS_NONE, kTimeoutMs, nullptr, nullptr));
}

/* The programs on the bus by their well-known names, sorted. */
std::vector<std::string> services() {
	std::vector<std::string> out;
	wb::GVariantPtr names(g_dbus_connection_call_sync(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
			"org.freedesktop.DBus", "ListNames", nullptr, G_VARIANT_TYPE("(as)"), G_DBUS_CALL_FLAGS_NONE,
			kTimeoutMs, nullptr, nullptr));
	if (!names)
		return out;
	wb::GVariantPtr list(g_variant_get_child_value(names.get(), 0));
	GVariantIter it;
	g_variant_iter_init(&it, list.get());
	const char *n = nullptr;
	while (g_variant_iter_next(&it, "&s", &n))
		if (n[0] != ':' && g_strcmp0(n, "org.freedesktop.DBus") != 0)
			out.emplace_back(n);
	std::ranges::sort(out);
	return out;
}

/* A program's objects from /, a few levels and objects deep, each one's
 * description to `visit` (which says whether to go on); one that doesn't
 * answer ends it. */
void walk(const std::string &service, const std::function<bool(const std::string &path,
		const std::shared_ptr<GDBusNodeInfo> &node)> &visit, gint64 deadline = 0) {
	std::vector<std::pair<std::string, int>> todo{{"/", 0}};
	int seen = 0;
	while (!todo.empty() && seen < kMaxObjects && (deadline == 0 || g_get_monotonic_time() < deadline)) {
		auto [path, depth] = todo.back();
		todo.pop_back();
		++seen;
		wb::GVariantPtr r = introspect(service, path);
		if (!r)
			return;
		const char *xml = nullptr;
		g_variant_get(r.get(), "(&s)", &xml);
		std::shared_ptr<GDBusNodeInfo> node(g_dbus_node_info_new_for_xml(xml, nullptr),
				[](GDBusNodeInfo *p) { if (p) g_dbus_node_info_unref(p); });
		if (!node)
			continue;
		if (!visit(path, node))
			return;
		if (depth < kMaxDepth)
			for (GDBusNodeInfo **c = node->nodes; c != nullptr && *c != nullptr; ++c)
				if ((*c)->path != nullptr)
					todo.emplace_back((path == "/" ? "" : path) + "/" + (*c)->path, depth + 1);
	}
}

/* Where an implementer has it: the service, the object, and the
 * interface's description as it gave it. */
struct Found {
	std::string service, path;
	std::shared_ptr<GDBusNodeInfo> node;  /* (owns the interface info) */
	GDBusInterfaceInfo *info = nullptr;
};

/* The programs providing `interface` (each the first object found). */
std::vector<Found> find(const std::string &interface) {
	std::vector<Found> out;
	for (const std::string &service : services())
		walk(service, [&](const std::string &path, const std::shared_ptr<GDBusNodeInfo> &node) {
			if (GDBusInterfaceInfo *info = g_dbus_node_info_lookup_interface(node.get(), interface.c_str())) {
				out.push_back(Found{service, path, node, info});
				return false;
			}
			return true;
		});
	return out;
}

/* Every interface the programs on the bus provide (the settings' list to
 * turn on from): by name, the programs providing it, and how many methods
 * and properties it has, as JSON on stdout. The bus's own generic ones
 * (on every object, offering nothing) left out. */
int list_interfaces() {
	static constexpr std::string_view kGeneric[] = {"org.freedesktop.DBus.Properties",
			"org.freedesktop.DBus.Introspectable", "org.freedesktop.DBus.Peer"};
	struct Seen {
		std::vector<std::string> services;
		guint methods = 0, properties = 0;
	};
	std::map<std::string, Seen> seen;
	gint64 deadline = g_get_monotonic_time() + 8 * G_USEC_PER_SEC;  /* (all of it, at most) */
	for (const std::string &service : services())
		walk(service, [&](const std::string &, const std::shared_ptr<GDBusNodeInfo> &node) {
			for (GDBusInterfaceInfo **i = node->interfaces; i != nullptr && *i != nullptr; ++i) {
				if (std::ranges::find(kGeneric, std::string_view((*i)->name)) != std::end(kGeneric))
					continue;
				Seen &s = seen[(*i)->name];
				if (std::ranges::find(s.services, service) == s.services.end())
					s.services.push_back(service);
				guint m = 0, p = 0;
				for (GDBusMethodInfo **x = (*i)->methods; x != nullptr && *x != nullptr; ++x)
					++m;
				for (GDBusPropertyInfo **x = (*i)->properties; x != nullptr && *x != nullptr; ++x)
					++p;
				s.methods = std::max(s.methods, m);
				s.properties = std::max(s.properties, p);
			}
			return true;
		}, deadline);
	json::Array out;
	for (const auto &[name, s] : seen) {
		json::Array svc;
		for (const std::string &x : s.services)
			svc.push_back(x);
		out.push_back(json::Object{{"name", name}, {"services", svc},
				{"methods", static_cast<double>(s.methods)}, {"properties", static_cast<double>(s.properties)}});
	}
	std::printf("%s\n", json::dump(json::Value(json::Object{{"interfaces", out}})).c_str());
	return 0;
}

/* Each interface's description as it was when the manifest was written
 * ($XDG_STATE_HOME/agents/tools/dbus-interfaces/NAME.xml): the tools are
 * made from it, so a program closed now (a player not started yet) doesn't
 * change them, nor withdraw their approval; its calls find no program
 * until it's back. */
std::string cache_path(const std::string &interface) {
	return std::string(g_get_user_state_dir()) + "/agents/tools/dbus-interfaces/" + interface + ".xml";
}

void save_description(const std::string &interface, GDBusInterfaceInfo *info) {
	GString *xml = g_string_new("<node>\n");
	g_dbus_interface_info_generate_xml(info, 2, xml);
	g_string_append(xml, "</node>\n");
	std::string path = cache_path(interface);
	wb::GCharPtr dir(g_path_get_dirname(path.c_str()));
	g_mkdir_with_parents(dir.get(), 0700);
	g_file_set_contents(path.c_str(), xml->str, static_cast<gssize>(xml->len), nullptr);
	g_string_free(xml, TRUE);
}

std::shared_ptr<GDBusNodeInfo> saved_description(const std::string &interface) {
	wb::GCharPtr text;
	if (!g_file_get_contents(cache_path(interface).c_str(), wb::out_ptr(text), nullptr, nullptr))
		return nullptr;
	return std::shared_ptr<GDBusNodeInfo>(g_dbus_node_info_new_for_xml(text.get(), nullptr),
			[](GDBusNodeInfo *p) { if (p) g_dbus_node_info_unref(p); });
}

/* The tools for what's turned on: from each interface's saved description
 * (live: from the programs running now, saved anew: --write-manifest). */
std::vector<dbus::Tool> current_tools(bool live, std::vector<std::string> *notes = nullptr) {
	std::vector<dbus::Tool> tools;
	for (const Turned &t : read_settings()) {
		std::shared_ptr<GDBusNodeInfo> node;
		GDBusInterfaceInfo *info = nullptr;
		if (live) {
			auto found = find(t.interface);
			if (!found.empty()) {
				node = found[0].node;
				info = found[0].info;
				save_description(t.interface, info);
			}
		} else if ((node = saved_description(t.interface))) {
			info = g_dbus_node_info_lookup_interface(node.get(), t.interface.c_str());
		}
		if (info == nullptr) {
			if (notes != nullptr)
				notes->push_back(t.interface + (live ? ": no program provides it now" : ": not described yet"));
			continue;
		}
		for (dbus::Tool &tool : dbus::tools_for(info, t.settings, notes))
			tools.push_back(std::move(tool));
	}
	return tools;
}

json::Object text_result(const std::string &text, json::Value structured = json::Value(), bool error = false) {
	json::Object r{{"content", json::Array{json::Object{{"type", "text"}, {"text", text}}}}};
	if (structured.object() != nullptr || structured.array() != nullptr)
		r["structuredContent"] = structured.object() != nullptr ? structured
				: json::Value(json::Object{{"result", structured}});
	if (error)
		r["isError"] = true;
	return r;
}

class DbusTools : public wb::agent::ToolSource {
public:
	json::Array list_tools() override {
		json::Array out;
		for (const dbus::Tool &t : current_tools(false))
			out.push_back(dbus::definition(t));
		return out;
	}

	void call(wb::agent::McpServer &server, const json::Value &id, const std::string &name,
			const json::Object &args, const json::Object &) override {
		server.complete(id, run(name, args));
	}

private:
	json::Object run(const std::string &name, const json::Object &args) {
		auto tools = current_tools(false);
		auto t = std::ranges::find(tools, name, &dbus::Tool::name);
		if (t == tools.end())
			return text_result("no tool " + name + " now (its interface turned off, or no program provides it)",
					{}, true);
		auto found = find(t->interface);
		if (t->kind == dbus::Tool::Kind::List) {
			json::Array list;
			std::string text;
			for (const Found &f : found) {
				list.push_back(json::Object{{"service", f.service}, {"path", f.path}});
				text += f.service + "\n";
			}
			return text_result(text.empty() ? "No program provides " + t->interface + " now.\n" : text,
					json::Object{{"programs", list}});
		}
		/* Which program: the one named, or the only one. */
		std::string want;
		if (auto s = args.find("service"); s != args.end() && s->second.string())
			want = *s->second.string();
		auto f = want.empty() ? (found.size() == 1 ? found.begin() : found.end())
				: std::ranges::find(found, want, &Found::service);
		if (f == found.end())
			return text_result(want.empty() && found.size() > 1
					? "several programs provide " + t->interface + ": name one (service; list_ names them)"
					: "no program " + want + " provides " + t->interface, {}, true);
		wb::GErrorPtr err;
		if (t->kind == dbus::Tool::Kind::Get) {
			wb::GVariantPtr r(g_dbus_connection_call_sync(bus, f->service.c_str(), f->path.c_str(),
					"org.freedesktop.DBus.Properties", "GetAll", g_variant_new("(s)", t->interface.c_str()),
					G_VARIANT_TYPE("(a{sv})"), G_DBUS_CALL_FLAGS_NONE, 3000, nullptr, wb::out_ptr(err)));
			if (!r)
				return text_result(std::string("it didn't answer: ") + err->message, {}, true);
			wb::GVariantPtr props(g_variant_get_child_value(r.get(), 0));
			json::Value j = dbus::json_from(props.get());
			return text_result(json::dump(j), j);
		}
		/* A method: the arguments in its order, as their D-Bus types. */
		GVariantBuilder b;
		g_variant_builder_init(&b, G_VARIANT_TYPE_TUPLE);
		for (size_t i = 0; i < t->arg_names.size(); ++i) {
			auto a = args.find(t->arg_names[i]);
			std::string why = "missing";
			GVariant *v = a != args.end() ? dbus::variant_from(a->second, t->arg_signatures[i], &why) : nullptr;
			if (v == nullptr) {
				g_variant_builder_clear(&b);
				return text_result(t->arg_names[i] + ": " + why, {}, true);
			}
			g_variant_builder_add_value(&b, v);
		}
		wb::GVariantPtr r(g_dbus_connection_call_sync(bus, f->service.c_str(), f->path.c_str(),
				t->interface.c_str(), t->member.c_str(), g_variant_builder_end(&b), nullptr,
				G_DBUS_CALL_FLAGS_NONE, 10000, nullptr, wb::out_ptr(err)));
		if (!r)
			return text_result(std::string("it refused: ") + err->message, {}, true);
		json::Value j = g_variant_n_children(r.get()) == 0 ? json::Value() : dbus::json_from(r.get());
		return text_result(j.array() != nullptr && !j.array()->empty() ? json::dump(j)
				: t->member + ": done", j);
	}
};

/* The manifest from what's turned on (none turned on, or none running:
 * no manifest, nothing to approve). */
int write_manifest(const std::string &exec, const std::string &path) {
	std::vector<std::string> notes;
	auto tools = current_tools(true, &notes);
	for (const std::string &n : notes)
		std::fprintf(stderr, "waybox-dbus-tools: %s\n", n.c_str());
	if (tools.empty()) {
		g_unlink(path.c_str());
		std::printf("no tools: %s removed\n", path.c_str());
		return 0;
	}
	std::string text = dbus::manifest_text(exec, tools);
	wb::GCharPtr dir(g_path_get_dirname(path.c_str()));
	g_mkdir_with_parents(dir.get(), 0700);
	wb::GErrorPtr err;
	if (!g_file_set_contents(path.c_str(), text.c_str(), static_cast<gssize>(text.size()), wb::out_ptr(err))) {
		std::fprintf(stderr, "waybox-dbus-tools: %s\n", err->message);
		return 1;
	}
	std::printf("%zu tools: %s\n", tools.size(), path.c_str());
	return 0;
}

}  // namespace

int main(int argc, char **argv) {
	wb::GErrorPtr err;
	bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, wb::out_ptr(err));
	if (bus == nullptr) {
		std::fprintf(stderr, "waybox-dbus-tools: no session bus: %s\n", err->message);
		return 1;
	}
	if (argc > 1 && std::string_view(argv[1]) == "--list-interfaces")
		return list_interfaces();
	if (argc > 1 && std::string_view(argv[1]) == "--write-manifest") {
		std::string path = argc > 2 ? argv[2]
				: std::string(g_get_user_data_dir()) + "/agents/tools/org.waybox.DBus.ini";
		/* (its own Exec: as it was started, its path made whole; else where
		 * it's installed) */
		std::string self = argv[0];
		if (self.find('/') == std::string::npos)
			if (wb::GCharPtr found{g_find_program_in_path(argv[0])})
				self = found.get();
		std::error_code ec;
		std::string exec = std::filesystem::canonical(self, ec).string();
		if (ec || exec.empty())
			exec = WB_DBUS_TOOLS_EXEC;
		return write_manifest(exec, path);
	}
	DbusTools tools;
	wb::agent::StdioProvider p("waybox-dbus-tools", WB_DBUS_TOOLS_VERSION, tools);
	int status = p.run();
	g_object_unref(bus);
	return status;
}
