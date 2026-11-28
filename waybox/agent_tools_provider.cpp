/*
 * The compositor's own agent tools (agent_tools_provider.hpp).
 */
#include "waybox/agent_tools_provider.hpp"

#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

#include <time.h>

#include <functional>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

#include "../agent/mcp_agent.hpp"
#include "config.h"
#include "waybox/proc_info.hpp"
#include "ipc.h"
#include "version.h"
#include "waybox/output.h"
#include "waybox/server.h"
#include "waybox/xdg_shell.h"

using wb::json::Array;
using wb::json::Object;
using wb::json::Value;

namespace {

/* What the hub may send at once (its MaxFrame). */
constexpr size_t kMaxFrame = 4 * 1024 * 1024;

/* A tool's run: its result, or "" and an error in `error` (a bad
 * argument: the call's error, not a result). */
struct Tool {
	const char *description;  /* (the hub gives agents the manifest's) */
	Object input;             /* its arguments' schema's properties */
	std::vector<std::string> required;
	std::function<Object(struct wb_server *, const Object &, std::string *)> run;
};

struct wb_toplevel *window_by_id(struct wb_server *server, const std::string &id) {
	struct wb_toplevel *t;
	wl_list_for_each(t, &server->toplevels, link)
		if (t->mapped && t->foreign_toplevel_handle != nullptr &&
				id == t->foreign_toplevel_handle->identifier)
			return t;
	return nullptr;
}

/* CPU time at the last look, by process: use since then shows what it's
 * doing now (spinning, or blocked). */
std::unordered_map<pid_t, std::pair<double, double>> &last_looks() {
	static std::unordered_map<pid_t, std::pair<double, double>> m;  /* pid → (when, cpu seconds) */
	return m;
}

double now_seconds() {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) / 1e9;
}

Object window_process(struct wb_server *server, const Object &args, std::string *error) {
	const Value *id = args.count("window") ? &args.at("window") : nullptr;
	struct wb_toplevel *t = id != nullptr && id->string() ? window_by_id(server, *id->string()) : nullptr;
	if (t == nullptr) {
		*error = "no such window (its id, from list_windows)";
		return {};
	}
	Object out{{"window", *id->string()}};
	out["answers"] = t->kind == wb_view_kind::Xwayland ? Value() : Value(!t->not_responding);
	uid_t uid = 0;
	pid_t pid = view_pid(t, &uid);
	if (pid <= 0) {
		/* (an X11 window's process is only its own say: not taken) */
		out["process"] = Value();
		out["why"] = t->kind == wb_view_kind::Xwayland ? "an X11 window: its process isn't known for certain"
				: "its process isn't known";
		return out;
	}
	wb::ProcInfo p = wb::proc_info(pid);
	if (!p.found) {
		out["process"] = Value();
		out["why"] = "its process isn't readable here";
		return out;
	}
	Object proc{{"pid", static_cast<double>(p.pid)}, {"name", p.name}, {"state", p.state},
			{"cpu_seconds", p.cpu_seconds}, {"threads", static_cast<double>(p.threads)}};
	if (!p.waiting_on.empty())
		proc["waiting_on"] = p.waiting_on;
	double now = now_seconds();
	auto &looks = last_looks();
	if (auto it = looks.find(pid); it != looks.end() && now > it->second.first)
		proc["cpu_percent_since_last_look"] =
				100.0 * (p.cpu_seconds - it->second.second) / (now - it->second.first);
	looks[pid] = {now, p.cpu_seconds};
	if (looks.size() > 256)
		looks.erase(looks.begin());
	Array children;
	for (const wb::ProcChild &c : p.children)
		children.push_back(Object{{"pid", static_cast<double>(c.pid)}, {"name", c.name},
				{"state", c.state}});
	proc["children"] = children;
	out["process"] = proc;
	return out;
}

Object windows(struct wb_server *server, bool titles) {
	Array list;
	struct wb_toplevel *t;
	wl_list_for_each(t, &server->toplevels, link) {
		if (!t->mapped)
			continue;
		Object w = *ipc_window_json(t).object();
		if (titles) {
			list.push_back(Object{{"id", w["id"]}, {"title", w["title"]}});
			continue;
		}
		w.erase("title");
		uid_t uid = 0;
		pid_t pid = view_pid(t, &uid);
		w["pid"] = pid > 0 ? Value(static_cast<double>(pid)) : Value();
		/* X11 windows aren't pinged: unknown. */
		w["answers"] = t->kind == wb_view_kind::Xwayland ? Value() : Value(!t->not_responding);
		list.push_back(std::move(w));
	}
	return Object{{"windows", list}};
}

const std::map<std::string, Tool> &tools() {
	static const std::map<std::string, Tool> t = {
		{"list_windows", {"The open windows, without their titles.",
				{}, {}, [](struct wb_server *s, const Object &, std::string *) { return windows(s, false); }}},
		{"window_titles", {"Each open window's id and title.",
				{}, {}, [](struct wb_server *s, const Object &, std::string *) { return windows(s, true); }}},
		{"list_desktops", {"The desktops and which each monitor shows.", {}, {},
				[](struct wb_server *s, const Object &, std::string *) {
					Array list;
					for (int i = 0; i < desktop_count(s); ++i)
						list.push_back(ipc_desktop_json(s, i));
					return Object{{"desktops", list}, {"monitors", ipc_monitors_json(s)}};
				}}},
		{"list_outputs", {"The monitors.", {}, {},
				[](struct wb_server *s, const Object &, std::string *) {
					Array list;
					struct wb_output *o;
					wl_list_for_each(o, &s->outputs, link) {
						struct wlr_output *wo = o->wlr_output;
						list.push_back(Object{
							{"name", wo->name},
							{"description", wo->description ? wo->description : ""},
							{"enabled", wo->enabled || o->powered_off},
							{"powered", wo->enabled},
							{"x", o->geometry.x}, {"y", o->geometry.y},
							{"width", o->geometry.width}, {"height", o->geometry.height},
							{"scale", static_cast<double>(wo->scale)},
							{"mode", Object{{"width", wo->width}, {"height", wo->height},
									{"refresh_mhz", wo->refresh}}},
						});
					}
					return Object{{"outputs", list}};
				}}},
		{"get_version", {"The compositor's name and version.", {}, {},
				[](struct wb_server *, const Object &, std::string *) {
					return Object{{"name", "waybox"}, {"version", WB_BUILD_VERSION},
							{"release", PACKAGE_VERSION}};
				}}},
		{"window_process", {"What a window's process is doing.",
				Object{{"window", Object{{"type", "string"},
						{"description", "the window's id, from list_windows"}}}},
				{"window"}, window_process}},
		{"check_config", {"Waybox's parser on a proposed rc.xml, nothing applied.",
				Object{{"rc_xml", Object{{"type", "string"},
						{"description", "the whole rc.xml, as it would be written"}}}},
				{"rc_xml"},
				[](struct wb_server *, const Object &args, std::string *) {
					std::string problem;
					bool ok = check_config_text(*args.at("rc_xml").string(), &problem);
					Object out{{"ok", ok}};
					if (!ok)
						out["problem"] = problem;
					return out;
				}}},
	};
	return t;
}

/* The tools, on the main thread: each answered at once. */
class Tools : public wb::agent::ToolSource {
public:
	explicit Tools(struct wb_server *server) : server_(server) {}
	Array list_tools() override {
		Array out;
		for (const auto &[name, tool] : tools()) {
			Array required;
			for (const std::string &r : tool.required)
				required.push_back(r);
			Object schema{{"type", "object"}, {"properties", tool.input},
					{"additionalProperties", false}};
			if (!required.empty())
				schema["required"] = required;
			out.push_back(Object{{"name", name}, {"description", tool.description},
					{"inputSchema", schema}});
		}
		return out;
	}
	void call(wb::agent::McpServer &server, const Value &id, const std::string &name,
			const Object &args, const Object &) override {
		auto it = tools().find(name);
		if (it == tools().end()) {
			server.fail(id, -32602, "unknown tool: " + name);
			return;
		}
		/* The arguments its schema names, as their type: nothing else. */
		const Tool &tool = it->second;
		for (const auto &[k, v] : args)
			if (!tool.input.count(k)) {
				server.fail(id, -32602, name + ": no argument " + k);
				return;
			}
		for (const std::string &r : tool.required)
			if (!args.count(r) || args.at(r).string() == nullptr) {
				server.fail(id, -32602, name + ": " + r + " (a string) is needed");
				return;
			}
		std::string error;
		Object result = tool.run(server_, args, &error);
		if (!error.empty()) {
			/* A result marked as an error: the tool ran, and says why not. */
			server.complete(id, Object{
				{"content", Array{Object{{"type", "text"}, {"text", error}}}},
				{"isError", true},
			});
			return;
		}
		server.complete(id, Object{
			{"content", Array{Object{{"type", "text"}, {"text", wb::json::dump(result)}}}},
			{"structuredContent", std::move(result)},
		});
	}

private:
	struct wb_server *server_;
};

}  // namespace

struct AgentToolsProvider {
	struct wb_server *server = nullptr;
	int fd = -1;
	struct wl_event_source *source = nullptr;
	Tools tools{nullptr};
	wb::agent::McpServer mcp{"waybox", WB_BUILD_VERSION, 8, &tools};
	std::string in, out;
};

namespace {

void stop_reading(AgentToolsProvider *p) {
	if (p->source != nullptr) {
		wl_event_source_remove(p->source);
		p->source = nullptr;
	}
}

/* What's queued, written as far as the socket takes it; the rest waits for
 * it to be writable. */
void flush(AgentToolsProvider *p) {
	while (!p->out.empty()) {
		ssize_t n = write(p->fd, p->out.data(), p->out.size());
		if (n < 0) {
			if (errno == EINTR)
				continue;
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				break;
			wlr_log_errno(WLR_ERROR, "agent tools: the hub's tools socket");
			p->out.clear();
			stop_reading(p);
			return;
		}
		p->out.erase(0, static_cast<size_t>(n));
	}
	if (p->source != nullptr)
		wl_event_source_fd_update(p->source,
				WL_EVENT_READABLE | (p->out.empty() ? 0 : WL_EVENT_WRITABLE));
}

int on_fd(int, uint32_t mask, void *data) {
	auto *p = static_cast<AgentToolsProvider *>(data);
	if (mask & WL_EVENT_WRITABLE)
		flush(p);
	if (mask & WL_EVENT_READABLE) {
		char buf[65536];
		for (;;) {
			ssize_t n = read(p->fd, buf, sizeof(buf));
			if (n < 0 && errno == EINTR)
				continue;
			if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
				break;
			if (n <= 0) {
				stop_reading(p);  /* the hub went (its supervision sees it) */
				return 0;
			}
			p->in.append(buf, static_cast<size_t>(n));
			size_t start = 0;
			for (size_t nl; (nl = p->in.find('\n', start)) != std::string::npos; start = nl + 1) {
				std::string_view line(p->in.data() + start, nl - start);
				if (!line.empty())
					for (std::string &o : p->mcp.receive(line))
						p->out += o + '\n';
			}
			p->in.erase(0, start);
			if (p->in.size() > kMaxFrame) {
				wlr_log(WLR_ERROR, "agent tools: a message from the hub past MaxFrame");
				stop_reading(p);
				return 0;
			}
		}
		flush(p);
	}
	if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR))
		stop_reading(p);
	return 0;
}

}  // namespace

AgentToolsProvider *agent_tools_provider_start(struct wb_server *server, int fd) {
	int flags = fcntl(fd, F_GETFL);
	if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
		close(fd);
		return nullptr;
	}
	auto *p = new AgentToolsProvider;
	p->server = server;
	p->tools = Tools(server);
	p->fd = fd;
	p->source = wl_event_loop_add_fd(wl_display_get_event_loop(server->wl_display), fd,
			WL_EVENT_READABLE, on_fd, p);
	return p;
}

void agent_tools_provider_stop(AgentToolsProvider *p) {
	if (p == nullptr)
		return;
	stop_reading(p);
	if (p->fd >= 0)
		close(p->fd);
	delete p;
}
