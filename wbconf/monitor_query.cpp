/*
 * Which monitors are connected, asked of wlr-randr --json in the background
 * (wbconf's Monitors page), and what came of it: a list (maybe an empty
 * one), no wlr-randr, one that failed or didn't answer in time, or an answer
 * that isn't such a list.
 */
#include "wbconf_ui.hpp"

#include <algorithm>
#include <cstring>
#include <format>
#include <utility>

#include "waybox/glib_ptr.hpp"
#include "waybox/numbers.hpp"

namespace wbconf {

namespace {

constexpr int kTimeoutMs = 10000;

/* Members read only when they're of the type expected: another version's
 * answer, or a stand-in's, may hold anything. */
JsonNode *value_of(JsonObject *o, const char *key) {
	JsonNode *n = json_object_get_member(o, key);
	return n != nullptr && JSON_NODE_HOLDS_VALUE(n) ? n : nullptr;
}

std::string str(JsonObject *o, const char *key) {
	JsonNode *n = value_of(o, key);
	return n != nullptr && json_node_get_value_type(n) == G_TYPE_STRING
			? json_node_get_string(n) : "";
}

double num(JsonObject *o, const char *key, double fallback) {
	JsonNode *n = value_of(o, key);
	if (n == nullptr)
		return fallback;
	const GType t = json_node_get_value_type(n);
	return t == G_TYPE_INT64 || t == G_TYPE_DOUBLE ? json_node_get_double(n) : fallback;
}

int whole(JsonObject *o, const char *key) {
	return static_cast<int>(std::clamp(num(o, key, 0), -1e6, 1e6));
}

bool flag(JsonObject *o, const char *key, bool fallback) {
	JsonNode *n = value_of(o, key);
	return n != nullptr && json_node_get_value_type(n) == G_TYPE_BOOLEAN
			? json_node_get_boolean(n) : fallback;
}

JsonObject *object(JsonNode *n) {
	return n != nullptr && JSON_NODE_HOLDS_OBJECT(n) ? json_node_get_object(n) : nullptr;
}

MonitorInfo monitor_from(JsonObject *o) {
	MonitorInfo m;
	/* Valid UTF-8 whatever the monitor's EDID says. */
	auto valid = [](const std::string &s) {
		return std::string(wb::GCharPtr(g_utf8_make_valid(s.c_str(),
				static_cast<gssize>(s.size()))).get());
	};
	/* (a name or description that isn't doesn't matter: they don't go in
	 * a rule by the monitor's identity) */
	auto identity = [&](const char *key) {
		const std::string raw = str(o, key), out = valid(raw);
		m.identity_ok = m.identity_ok && out == raw;
		return out;
	};
	m.name = valid(str(o, "name"));
	m.description = valid(str(o, "description"));
	m.make = identity("make");
	m.model = identity("model");
	m.serial = identity("serial");
	m.adaptive_sync = flag(o, "adaptive_sync", false);
	m.enabled = flag(o, "enabled", true);
	m.scale = num(o, "scale", 1);
	if (std::string t = str(o, "transform"); !t.empty())
		m.transform = t;
	if (JsonObject *pos = object(json_object_get_member(o, "position"))) {
		m.x = whole(pos, "x");
		m.y = whole(pos, "y");
	}
	JsonNode *modes = json_object_get_member(o, "modes");
	if (modes == nullptr || !JSON_NODE_HOLDS_ARRAY(modes))
		return m;
	JsonArray *list = json_node_get_array(modes);
	for (guint i = 0; i < json_array_get_length(list); ++i) {
		JsonObject *md = object(json_array_get_element(list, i));
		if (md == nullptr)
			continue;
		const int w = whole(md, "width"), h = whole(md, "height");
		if (w <= 0 || h <= 0)
			continue;
		if (flag(md, "current", false)) {
			m.width = w;
			m.height = h;
		}
		std::string v = std::format("{}x{}", w, h);
		if (const double hz = num(md, "refresh", 0); hz > 0)
			v += "@" + format_hz(hz);
		if (std::ranges::find(m.modes, v) == m.modes.end())
			m.modes.push_back(v);
	}
	return m;
}

/* The list wlr-randr --json writes, or nullopt if `text` isn't one: an
 * array of objects, each with a name. */
std::optional<std::vector<MonitorInfo>> read_monitors(const char *text, gsize size) {
	wb::GObjectPtr<JsonParser> parser(json_parser_new());
	if (size == 0 || !json_parser_load_from_data(parser.get(), text, static_cast<gssize>(size), nullptr))
		return std::nullopt;
	JsonNode *root = json_parser_get_root(parser.get());
	if (root == nullptr || !JSON_NODE_HOLDS_ARRAY(root))
		return std::nullopt;
	std::vector<MonitorInfo> out;
	JsonArray *list = json_node_get_array(root);
	for (guint i = 0; i < json_array_get_length(list); ++i) {
		JsonObject *o = object(json_array_get_element(list, i));
		if (o == nullptr || str(o, "name").empty())
			return std::nullopt;
		out.push_back(monitor_from(o));
	}
	return out;
}

/* The first line said on stderr, or how it ended. */
std::string why_failed(GSubprocess *proc, GBytes *said) {
	gsize size = 0;
	const char *data = said != nullptr
			? static_cast<const char *>(g_bytes_get_data(said, &size)) : nullptr;
	std::string_view text(data != nullptr ? data : "", data != nullptr ? size : 0);
	while (!text.empty()) {
		const size_t end = std::min(text.find('\n'), text.size());
		const std::string_view line = text.substr(0, std::min<size_t>(end, 200));
		if (line.find_first_not_of(" \t\r") != line.npos)
			return wb::GCharPtr(g_utf8_make_valid(line.data(), static_cast<gssize>(line.size()))).get();
		text.remove_prefix(std::min(end + 1, text.size()));
	}
	if (g_subprocess_get_if_signaled(proc))
		return strsignal(g_subprocess_get_term_sig(proc));
	return wb::printf_string(_("exit status %d"), g_subprocess_get_exit_status(proc));
}

}  // namespace

/* The callback's own hold on a question. */
struct MonitorQuery::Pending {
	MonitorQuery *query;
	std::shared_ptr<Job> job;
};

/* One question: it lives until its answer is in, whoever still waits. */
struct MonitorQuery::Job {
	std::function<void(MonitorsAnswer)> done;  /* empty: no one waits */
	wb::GObjectPtr<GSubprocess> proc;
	wb::GObjectPtr<GCancellable> cancel{g_cancellable_new()};
	guint timer = 0;
	int timeout_ms = kTimeoutMs;
	bool timed_out = false;

	~Job() { stop_timer(); }
	void stop_timer() {
		if (timer != 0)
			g_source_remove(std::exchange(timer, 0));
	}
	/* Ended, and its answer no longer waited for (what it started may
	 * still hold its output open). */
	void end() {
		stop_timer();
		g_subprocess_force_exit(proc.get());
		g_cancellable_cancel(cancel.get());
	}
	MonitorsAnswer answer(GAsyncResult *result) {
		using Kind = MonitorsAnswer::Kind;
		GBytes *out = nullptr, *err = nullptr;
		wb::GErrorPtr error;
		const bool ok = g_subprocess_communicate_finish(proc.get(), result, &out, &err,
				wb::out_ptr(error));
		const wb::GBytesPtr held_out(out), held_err(err);
		if (timed_out)
			return {Kind::TimedOut, {}, std::to_string(std::max(1, timeout_ms / 1000))};
		if (!ok)
			return {Kind::Failed, {}, error ? error->message : ""};
		if (!g_subprocess_get_successful(proc.get()))
			return {Kind::Failed, {}, why_failed(proc.get(), err)};
		gsize size = 0;
		const char *text = static_cast<const char *>(g_bytes_get_data(out, &size));
		auto list = read_monitors(text, size);
		if (!list)
			return {Kind::Unreadable, {}, ""};
		return {Kind::Listed, std::move(*list), ""};
	}
};

MonitorQuery::~MonitorQuery() { cancel(); }

void MonitorQuery::cancel() {
	if (job_ == nullptr)
		return;
	job_->done = nullptr;
	job_->end();
	job_.reset();
}

void MonitorQuery::start(std::function<void(MonitorsAnswer)> done) {
	using Kind = MonitorsAnswer::Kind;
	cancel();
	const wb::GCharPtr helper(g_find_program_in_path("wlr-randr"));
	if (!helper) {
		done({Kind::NoHelper, {}, ""});
		return;
	}
	const char *argv[] = {helper.get(), "--json", nullptr};
	wb::GErrorPtr error;
	auto job = std::make_shared<Job>();
	job->proc.reset(g_subprocess_newv(argv, static_cast<GSubprocessFlags>(
			G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE), wb::out_ptr(error)));
	if (!job->proc) {
		done({Kind::Failed, {}, error ? error->message : ""});
		return;
	}
	job->done = std::move(done);
	/* Tests shorten the wait. */
	if (const char *ms = getenv("WBCONF_MONITORS_TIMEOUT_MS"))
		job->timeout_ms = std::max(1, wb::parse_number<int>(ms).value_or(kTimeoutMs));
	job->timer = g_timeout_add_once(static_cast<guint>(job->timeout_ms), [](gpointer data) {
		auto *job = static_cast<Job *>(data);
		job->timer = 0;
		job->timed_out = true;
		job->end();
	}, job.get());
	job_ = job;
	auto held = std::make_unique<Pending>(Pending{this, job});
	g_subprocess_communicate_async(job->proc.get(), nullptr, job->cancel.get(),
			[](GObject *, GAsyncResult *result, gpointer data) {
		const std::unique_ptr<Pending> held(static_cast<Pending *>(data));
		Job &job = *held->job;
		job.stop_timer();
		MonitorsAnswer answer = job.answer(result);
		if (!job.done)
			return;  /* (cancelled: the query may be gone) */
		held->query->job_.reset();
		std::exchange(job.done, nullptr)(std::move(answer));
	}, held.release());
}

std::string monitors_answer_text(const MonitorsAnswer &a) {
	using Kind = MonitorsAnswer::Kind;
	switch (a.kind) {
	case Kind::Listed:
		return a.monitors.empty() ? _("No monitors are connected.") : "";
	case Kind::NoHelper:
		return _("Monitors are listed with wlr-randr, which isn't installed. Install it to set "
				"them here.");
	case Kind::Failed:
		return wb::printf_string(_("wlr-randr couldn't list the monitors: %s"), a.why.c_str());
	case Kind::TimedOut:
		return wb::printf_string(_("wlr-randr was stopped: no answer after %s s."), a.why.c_str());
	case Kind::Unreadable:
		return _("wlr-randr answered, but not with a list of monitors that can be read here.");
	}
	return "";
}

}  // namespace wbconf
