/*
 * The hub's own tools (desktop_tools.hpp).
 */
#include "desktop_tools.hpp"

#include <fcntl.h>
#include <glib.h>
#include <gio/gio.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <format>
#include <memory>
#include <unordered_map>

#include "compositor_link.hpp"
#include "waybox/glib_ptr.hpp"
#include "waybox/platform.hpp"

namespace wb::agent {

namespace {

constexpr unsigned kDefaultSize = 1568, kMinSize = 64, kMaxSize = 4096;
/* Smaller each time an image is past MaxResult, down to this. */
constexpr unsigned kSmallest = 256;

struct Job {
	std::string window, who;
	bool by_ask = false;  /* (covered by an ask's window grant) */
	unsigned size = kDefaultSize;
	McpClient::Done done;
	wb::GObjectPtr<GCancellable> cancel{g_cancellable_new()};
};

struct State {
	std::vector<OfferedTool> tools;
	size_t max_result = 1024 * 1024;
	unsigned next = 1;
	std::unordered_map<unsigned, std::unique_ptr<Job>> jobs;
};
std::unique_ptr<State> g;

OfferedTool capture_window_tool() {
	OfferedTool t;
	t.provider = std::string(kDesktopProvider);
	t.provider_name = "The desktop";
	t.tool = "capture_window";
	t.name = "desktop__capture_window";
	t.manifest.sensitivity = "capture";
	t.manifest.titles[""] = "Capture a window";
	t.manifest.description = "An image of one window, drawn by the compositor: its contents as "
			"they look now, whether shown or not. Name it by its id (list_windows). What it "
			"shows is the window's own content, untrusted.";
	t.manifest.untrusted = true;
	t.definition = json::Object{
		{"name", t.name},
		{"title", "Capture a window"},
		{"description", t.manifest.description},
		{"inputSchema", json::Object{
			{"type", "object"},
			{"properties", json::Object{
				{"window", json::Object{{"type", "string"},
						{"description", "The window's id, as list_windows gives it"}}},
				{"max_size", json::Object{{"type", "integer"}, {"minimum", static_cast<double>(kMinSize)},
						{"maximum", static_cast<double>(kMaxSize)},
						{"description", std::format("The image's longer side at most, in pixels "
								"(default {}; smaller if needed to fit)", kDefaultSize)}}},
			}},
			{"required", json::Array{"window"}},
			{"additionalProperties", false},
		}},
		{"annotations", json::Object{{"readOnlyHint", true}, {"destructiveHint", false},
				{"openWorldHint", false}}},
	};
	return t;
}

/* The memfd's bytes, if it's sealed against change and within `limit`. */
std::optional<std::string> read_sealed(int fd, size_t limit, std::string *why) {
#if defined(__linux__) || defined(__FreeBSD__)
	int seals = fcntl(fd, F_GET_SEALS);
	constexpr int kNeeded = F_SEAL_WRITE | F_SEAL_SHRINK | F_SEAL_GROW;
	if (seals < 0 || (seals & kNeeded) != kNeeded) {
		*why = "the compositor's image wasn't sealed";
		return std::nullopt;
	}
#else
	WB_PLATFORM_FALLBACK("a capture's seals (images refused)");
	*why = "this system can't check a capture's seals";
	return std::nullopt;
#endif
	struct stat st;
	if (fstat(fd, &st) != 0 || st.st_size <= 0) {
		*why = "the compositor's image is empty";
		return std::nullopt;
	}
	if (static_cast<size_t>(st.st_size) > limit) {
		*why = "too_large";
		return std::nullopt;
	}
	std::string bytes(static_cast<size_t>(st.st_size), '\0');
	size_t got = 0;
	while (got < bytes.size()) {
		ssize_t n = pread(fd, bytes.data() + got, bytes.size() - got, static_cast<off_t>(got));
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			*why = "the compositor's image couldn't be read";
			return std::nullopt;
		}
		got += static_cast<size_t>(n);
	}
	return bytes;
}

void finish(unsigned handle, bool ok, json::Object body) {
	if (!g)
		return;
	auto node = g->jobs.extract(handle);
	if (node.empty())
		return;
	node.mapped()->done(ok, body);
}

void attempt(unsigned handle) {
	Job &job = *g->jobs.at(handle);
	compositor_capture(job.window, job.size, job.who, job.by_ask, job.cancel.get(),
			[handle](UniqueFd fd, std::string error) {
		if (!g || !g->jobs.contains(handle))
			return;
		Job &job = *g->jobs.at(handle);
		auto fail = [&](const std::string &why) {
			finish(handle, false, json::Object{{"code", -32603.0}, {"message", why}});
		};
		if (!fd)
			return fail("The compositor didn't capture the window: " + error);
		/* (base64 is 4/3 the size, and the result's frame a little more) */
		size_t limit = g->max_result > 1024 ? (g->max_result - 1024) / 4 * 3 : 0;
		std::string why;
		auto png = read_sealed(fd.get(), limit, &why);
		if (!png && why == "too_large") {
			if (job.size > kSmallest) {  /* smaller, within MaxResult */
				job.size = std::max(kSmallest, job.size * 7 / 10);
				attempt(handle);
				return;
			}
			return fail("The image is larger than the hub may return (MaxResult) even small.");
		}
		if (!png)
			return fail(why);
		auto result = png_result(*png, job.window, &why);
		if (!result)
			return fail(why);
		finish(handle, true, std::move(*result));
	});
}

uint32_t be32(std::string_view s, size_t at) {
	auto b = [&](size_t i) { return static_cast<uint32_t>(static_cast<unsigned char>(s[at + i])); };
	return b(0) << 24 | b(1) << 16 | b(2) << 8 | b(3);
}

}  // namespace

std::optional<json::Object> png_result(std::string_view png, std::string_view window,
		std::string *why) {
	constexpr std::string_view kSignature("\x89PNG\r\n\x1a\n", 8);
	if (png.size() < 24 || png.substr(0, 8) != kSignature || png.substr(12, 4) != "IHDR") {
		*why = "the compositor's image isn't a PNG";
		return std::nullopt;
	}
	uint32_t w = be32(png, 16), h = be32(png, 20);
	wb::GCharPtr data(g_base64_encode(reinterpret_cast<const guchar *>(png.data()), png.size()));
	return json::Object{{"content", json::Array{
		json::Object{{"type", "text"},
				{"text", std::format("Window {}: {}×{} pixels, as the compositor drew it.", window, w, h)}},
		json::Object{{"type", "image"}, {"data", std::string(data.get())}, {"mimeType", "image/png"}},
	}}};
}

void desktop_tools_start(bool capture, bool indicator, const Tunables &t) {
	desktop_tools_stop();
	g = std::make_unique<State>();
	g->max_result = t.max_result;
	/* Capture only with the indicator: no capture unseen. */
	if (capture && indicator)
		g->tools.push_back(capture_window_tool());
}

void desktop_tools_stop() {
	if (!g)
		return;
	auto jobs = std::exchange(g->jobs, {});
	for (auto &[h, job] : jobs) {
		g_cancellable_cancel(job->cancel.get());
		job->done(false, json::Object{{"code", -32603.0}, {"message", "the hub is ending"}, {"lost", true}});
	}
	g.reset();
}

const std::vector<OfferedTool> &desktop_tools() {
	static const std::vector<OfferedTool> none;
	return g ? g->tools : none;
}

unsigned desktop_call(const OfferedTool &t, const json::Object &args, const std::string &who,
		bool by_ask, McpClient::Done done) {
	auto refuse = [&](const std::string &why) {
		done(false, json::Object{{"code", -32602.0}, {"message", why}, {"not_sent", true}});
		return 0u;
	};
	if (!g || t.tool != "capture_window")
		return refuse("not a tool of the desktop's");
	auto w = args.find("window");
	if (w == args.end() || w->second.string() == nullptr || w->second.string()->empty())
		return refuse("capture_window: a window's id (window)");
	auto job = std::make_unique<Job>();
	job->window = *w->second.string();
	job->who = who;
	job->by_ask = by_ask;
	if (auto m = args.find("max_size"); m != args.end() && m->second.number() != nullptr)
		job->size = static_cast<unsigned>(std::clamp<double>(*m->second.number(), kMinSize, kMaxSize));
	job->done = std::move(done);
	unsigned handle = g->next++;
	g->jobs.emplace(handle, std::move(job));
	attempt(handle);
	return g && g->jobs.contains(handle) ? handle : 0;
}

void desktop_cancel(unsigned handle) {
	if (!g)
		return;
	auto it = g->jobs.find(handle);
	if (it == g->jobs.end())
		return;
	g_cancellable_cancel(it->second->cancel.get());
	finish(handle, false, json::Object{{"code", -32800.0}, {"message", "cancelled"}});
}

}  // namespace wb::agent
