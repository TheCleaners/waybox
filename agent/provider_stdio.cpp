#include "provider_stdio.hpp"

#include <cerrno>
#include <unistd.h>

#include <gio/gio.h>
#include <gio/gunixinputstream.h>

#include "waybox/glib_ptr.hpp"

namespace wb::agent {

namespace {

/* (a line no MCP message needs to be longer than: the connection ends) */
constexpr size_t kMaxLine = 16 << 20;

struct Loop {
	StdioProvider *self;
	GMainLoop *loop;
	GInputStream *in;
	int status = 0;
	std::string buf;
};

void read_more(Loop *l);

}  // namespace

StdioProvider::StdioProvider(std::string name, std::string version, ToolSource &tools)
	: server_(std::move(name), std::move(version), kMaxListens, &tools) {}

void StdioProvider::send(const std::vector<std::string> &lines) {
	for (const std::string &line : lines) {
		std::string out = line + "\n";
		for (size_t done = 0; done < out.size();) {
			ssize_t n = write(STDOUT_FILENO, out.data() + done, out.size() - done);
			if (n < 0 && errno == EINTR)
				continue;
			if (n <= 0)
				return;  /* (the hub's gone: the read ends it) */
			done += static_cast<size_t>(n);
		}
	}
}

void StdioProvider::flush() {
	send(server_.take_output());
}

namespace {

void read_more(Loop *l) {
	g_input_stream_read_bytes_async(l->in, 65536, G_PRIORITY_DEFAULT, nullptr,
			[](GObject *src, GAsyncResult *res, gpointer d) {
		auto *l = static_cast<Loop *>(d);
		wb::GErrorPtr err;
		wb::GBytesPtr bytes(g_input_stream_read_bytes_finish(G_INPUT_STREAM(src), res, wb::out_ptr(err)));
		gsize n = 0;
		const char *data = bytes ? static_cast<const char *>(g_bytes_get_data(bytes.get(), &n)) : nullptr;
		if (n == 0) {
			l->status = err ? 1 : 0;
			g_main_loop_quit(l->loop);
			return;
		}
		l->buf.append(data, n);
		for (size_t nl; (nl = l->buf.find('\n')) != std::string::npos;) {
			std::string line = l->buf.substr(0, nl);
			l->buf.erase(0, nl + 1);
			if (!line.empty() && line.back() == '\r')
				line.pop_back();
			/* (its answers, and any given meanwhile) */
			if (!line.empty())
				l->self->send(l->self->server().receive(line));
		}
		if (l->buf.size() > kMaxLine) {
			l->status = 1;
			g_main_loop_quit(l->loop);
			return;
		}
		read_more(l);
	}, l);
}

}  // namespace

int StdioProvider::run() {
	wb::GObjectPtr<GInputStream> in(g_unix_input_stream_new(STDIN_FILENO, FALSE));
	GMainLoop *loop = g_main_loop_new(nullptr, FALSE);
	Loop l{this, loop, in.get(), 0, {}};
	read_more(&l);
	g_main_loop_run(loop);
	g_main_loop_unref(loop);
	return l.status;
}

}  // namespace wb::agent
