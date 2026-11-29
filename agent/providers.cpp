/*
 * The hub's providers (providers.hpp).
 */
#include "say.hpp"
#include "waybox/glib_ptr.hpp"
#include "providers.hpp"

#include <gio/gio.h>
#include <unistd.h>

#include <cstdarg>
#include <deque>
#include <map>
#include <memory>
#include <unordered_map>

namespace wb::agent {

namespace {

/* How long a provider has to answer server/discover before the older era
 * is tried (as MCP recommends: "a moment"). */
constexpr guint kDiscoverWaitMs = 2000;
constexpr gsize kReadChunk = 64 * 1024;


struct Provider {
	std::string id;
	Manifest manifest;
	wb::GObjectPtr<GSocketConnection> sc;
	wb::GObjectPtr<GCancellable> cancel{g_cancellable_new()};
	std::unique_ptr<McpClient> client;
	std::string buf;
	std::deque<std::shared_ptr<std::string>> outq;
	bool writing = false;
	guint discover_wait = 0;
	size_t max_frame = 0;
	std::unordered_map<unsigned, std::string> calls;  /* handle → the client's call id */
	~Provider() {
		if (discover_wait != 0)
			g_source_remove(discover_wait);
		g_cancellable_cancel(cancel.get());
		if (sc)
			g_io_stream_close(G_IO_STREAM(sc.get()), nullptr, nullptr);
	}
};

std::unique_ptr<Provider> g_compositor;
std::vector<OfferedTool> g_offered;  /* the compositor's */
std::vector<OfferedTool> g_all;      /* every provider's: rebuilt when either changes */

void rebuild_all() {
	g_all = g_offered;
	const auto &mine = desktop_tools();
	g_all.insert(g_all.end(), mine.begin(), mine.end());
}

/* Handles: the desktop's calls numbered apart from the compositor's
 * (the high bit), so either is cancelled where it went. */
constexpr unsigned kDesktopHandle = 1u << 31;
std::function<void()> g_on_change;
unsigned g_next_handle = 1;

void send_lines(Provider *p, std::vector<std::string> lines);

void write_next(Provider *p) {
	if (p->outq.empty()) {
		p->writing = false;
		return;
	}
	p->writing = true;
	auto data = p->outq.front();
	p->outq.pop_front();
	auto *keep = new std::shared_ptr<std::string>(data);
	g_output_stream_write_all_async(g_io_stream_get_output_stream(G_IO_STREAM(p->sc.get())),
			data->data(), data->size(), G_PRIORITY_DEFAULT, p->cancel.get(),
			[](GObject *src, GAsyncResult *res, gpointer d) {
				std::unique_ptr<std::shared_ptr<std::string>> keep(
						static_cast<std::shared_ptr<std::string> *>(d));
				wb::GErrorPtr err;
				bool ok = g_output_stream_write_all_finish(G_OUTPUT_STREAM(src), res, nullptr,
						wb::out_ptr(err));
				bool cancelled = g_error_matches(err.get(), G_IO_ERROR, G_IO_ERROR_CANCELLED);
				if (cancelled || g_compositor == nullptr)
					return;
				if (!ok) {
					g_compositor->client->lost("the provider's socket closed");
					return;
				}
				write_next(g_compositor.get());
			}, keep);
}

void send_lines(Provider *p, std::vector<std::string> lines) {
	for (std::string &l : lines) {
		l += '\n';
		p->outq.push_back(std::make_shared<std::string>(std::move(l)));
	}
	if (!p->writing)
		write_next(p);
}

/* The client's state may have moved on: a new tool list is merged with
 * the manifest and offered. */
void settle(Provider *p) {
	if (p->discover_wait != 0 && p->client->state() != McpClient::State::Discovering) {
		g_source_remove(p->discover_wait);
		p->discover_wait = 0;
	}
	if (p->client->state() == McpClient::State::Failed) {
		say("{}: {}", p->id, p->client->error());
		return;
	}
	if (!p->client->take_tools_changed())
		return;
	std::vector<std::string> notes;
	g_offered = merge_tools(p->manifest, p->client->tools(), notes, true);
	for (const std::string &n : notes)
		say("{}: {}", p->id, n);
	say("{}: {} tools (MCP {})", p->id, g_offered.size(),
			p->client->era() == McpClient::Era::Stateless ? "2026-07-28" : "with initialize");
	if (g_on_change)
		g_on_change();
}

void read_more(Provider *p);

/* The provider's connection is over: its calls end, its tools go. */
void gone(Provider *p, std::string_view why) {
	say("{}: {}", p->id, why);
	p->client->lost(std::string(why));
	g_offered.clear();
	if (g_on_change)
		g_on_change();
}

void on_read(GObject *src, GAsyncResult *res, gpointer) {
	wb::GErrorPtr err;
	wb::GBytesPtr bytes(g_input_stream_read_bytes_finish(G_INPUT_STREAM(src), res, wb::out_ptr(err)));
	if (g_error_matches(err.get(), G_IO_ERROR, G_IO_ERROR_CANCELLED) || g_compositor == nullptr)
		return;
	Provider *p = g_compositor.get();
	gsize n = 0;
	const char *data = bytes ? static_cast<const char *>(g_bytes_get_data(bytes.get(), &n)) : nullptr;
	if (n == 0) {
		gone(p, "the provider went away");
		return;
	}
	p->buf.append(data, n);
	bytes.reset();
	size_t start = 0;
	for (size_t nl; (nl = p->buf.find('\n', start)) != std::string::npos; start = nl + 1) {
		std::string_view line(p->buf.data() + start, nl - start);
		if (!line.empty())
			send_lines(p, p->client->receive(line));
		if (g_compositor.get() != p)
			return;
		settle(p);
	}
	p->buf.erase(0, start);
	if (p->buf.size() > p->max_frame) {
		gone(p, "a message longer than MaxFrame: closed");
		return;
	}
	read_more(p);
}

void read_more(Provider *p) {
	g_input_stream_read_bytes_async(g_io_stream_get_input_stream(G_IO_STREAM(p->sc.get())), kReadChunk,
			G_PRIORITY_DEFAULT, p->cancel.get(), on_read, nullptr);
}

/* The manifest `id`, from the user's data folder, else the system's. */
Manifest find_manifest(const std::string &id) {
	std::vector<std::string> dirs = {g_get_user_data_dir()};
	for (const char *const *d = g_get_system_data_dirs(); *d != nullptr; ++d)
		dirs.emplace_back(*d);
	for (const std::string &dir : dirs) {
		std::string path = dir + "/agents/tools/" + id + ".ini";
		wb::GCharPtr text;
		gsize len = 0;
		if (!g_file_get_contents(path.c_str(), wb::out_ptr(text), &len, nullptr))
			continue;
		Manifest m = read_manifest(std::string_view(text.get(), len));
		if (m.error.empty() && m.id != id)
			m.error = "its Id is " + m.id + ", not " + id;
		if (!m.error.empty())
			m.error = path + ": " + m.error;
		return m;
	}
	Manifest none;
	none.error = "no manifest " + id + ".ini in the data folders' agents/tools/";
	return none;
}

}  // namespace

void stop_compositor(const char *why);

void providers_start_compositor(int fd, const std::string &id, const std::string &hub_version,
		const Tunables &t) {
	stop_compositor("the hub is ending");
	Manifest m = find_manifest(id);
	if (!m.error.empty()) {
		say("the compositor's tools: {}: none offered", m.error);
		close(fd);
		return;
	}
	wb::GErrorPtr err;
	wb::GObjectPtr<GSocket> sock(g_socket_new_from_fd(fd, wb::out_ptr(err)));
	if (!sock) {
		close(fd);
		say("the compositor's tools socket: {}", err->message);
		return;
	}
	g_compositor = std::make_unique<Provider>();
	Provider *p = g_compositor.get();
	p->id = id;
	p->manifest = std::move(m);
	p->max_frame = t.max_frame;
	p->sc.reset(g_socket_connection_factory_create_connection(sock.get()));
	p->client = std::make_unique<McpClient>("waybox-agent-hub", hub_version, t.max_result);
	p->discover_wait = g_timeout_add(kDiscoverWaitMs, [](gpointer) -> gboolean {
		if (g_compositor != nullptr) {
			g_compositor->discover_wait = 0;
			send_lines(g_compositor.get(), g_compositor->client->timed_out());
		}
		return G_SOURCE_REMOVE;
	}, nullptr);
	send_lines(p, p->client->start());
	read_more(p);
}

/* The compositor's provider ended (the hub's own tools stay). */
void stop_compositor(const char *why) {
	/* (gone from the global before it's told: as it was) */
	if (std::unique_ptr<Provider> p = std::move(g_compositor))
		p->client->lost(why);
	g_offered.clear();
}

void providers_stop() {
	stop_compositor("the hub is ending");
	desktop_tools_stop();
	g_all.clear();
}

const std::vector<OfferedTool> &offered_tools() {
	rebuild_all();  /* (a few tools: cheaper than keeping it current by hand) */
	return g_all;
}

void providers_start_desktop(bool capture, bool indicator, const Tunables &t) {
	desktop_tools_start(capture, indicator, t);
	if (g_on_change)
		g_on_change();
}

json::Array providers_state() {
	json::Array out;
	Provider *p = g_compositor.get();
	if (p == nullptr)
		return out;
	static const char *order[] = {"read", "content", "ui", "act", "destroy", "capture", "input", "exec"};
	size_t tools = 0, highest = 0;
	for (const OfferedTool &t : g_offered) {
		if (t.provider != p->id)
			continue;
		++tools;
		for (size_t i = 0; i < std::size(order); ++i)
			if (t.manifest.sensitivity == order[i])
				highest = std::max(highest, i);
	}
	/* (the compositor's own: approved by being the compositor's) */
	out.push_back(json::Object{
		{"id", p->id}, {"name", p->manifest.name}, {"state", "approved"},
		{"connected", p->sc != nullptr}, {"tools", static_cast<double>(tools)},
		{"highest", tools > 0 ? order[highest] : ""},
	});
	/* (the hub's own: approved by being the hub's) */
	if (!desktop_tools().empty())
		out.push_back(json::Object{
			{"id", std::string(kDesktopProvider)}, {"name", "The desktop"}, {"state", "approved"},
			{"connected", true}, {"tools", static_cast<double>(desktop_tools().size())},
			{"highest", "capture"},
		});
	return out;
}

void providers_on_change(std::function<void()> f) {
	g_on_change = std::move(f);
}

unsigned providers_call(const OfferedTool &t, const json::Object &args, McpClient::Done done,
		McpClient::Progress progress, const std::string &who, bool by_ask) {
	if (t.provider == kDesktopProvider) {
		unsigned h = desktop_call(t, args, who, by_ask, std::move(done));
		return h != 0 ? (h | kDesktopHandle) : 0;
	}
	Provider *p = g_compositor.get();
	if (p == nullptr || t.provider != p->id) {
		done(false, json::Object{{"code", -32603.0}, {"message", "its provider isn't connected"},
				{"not_sent", true}});
		return 0;
	}
	unsigned handle = g_next_handle++;
	auto wrapped = [handle, done = std::move(done)](bool ok, const json::Object &body) {
		if (g_compositor != nullptr)
			g_compositor->calls.erase(handle);
		done(ok, body);
	};
	std::vector<std::string> lines = p->client->call(t.tool, args, std::move(wrapped),
			std::move(progress));
	if (lines.empty())
		return 0;  /* (answered already: not ready) */
	p->calls[handle] = p->client->last_call();
	send_lines(p, std::move(lines));
	return handle;
}

void providers_cancel(unsigned handle) {
	if ((handle & kDesktopHandle) != 0) {
		desktop_cancel(handle & ~kDesktopHandle);
		return;
	}
	Provider *p = g_compositor.get();
	if (p == nullptr)
		return;
	auto it = p->calls.find(handle);
	if (it == p->calls.end())
		return;
	/* (kept: its answer still comes, and ends it) */
	send_lines(p, p->client->cancel(it->second));
}

}  // namespace wb::agent
