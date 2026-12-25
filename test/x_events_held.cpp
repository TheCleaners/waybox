/* Preloaded into Waybox by integration/x_events_test.py: xcb_flush reads
 * what has come before it writes, as libxcb does whenever both are possible
 * (_xcb_conn_wait), at a moment the test picks. The events read are kept in
 * memory, as libxcb keeps them: the X connection isn't readable for them,
 * and only a call that looks at the queue finds them.
 *
 * WB_TEST_X_HOLD names a file. The first flush to find it there waits before it
 * reads and writes: it renames it to FILE.held, and goes on once that is
 * gone, or 30 s later: a killed test leaves no Waybox waiting, and its X
 * display taken. Without the file, xcb is as it is. */
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <dlfcn.h>
#include <string>
#include <unistd.h>

#include <xcb/xcb.h>

#define WB_EXPORT extern "C" __attribute__((visibility("default")))

namespace {

std::deque<xcb_generic_event_t *> g_queue;

template <typename Fn>
Fn real(const char *name) {
	return reinterpret_cast<Fn>(dlsym(RTLD_NEXT, name));
}
using EventFn = xcb_generic_event_t *(*)(xcb_connection_t *);

xcb_generic_event_t *next(const char *name, xcb_connection_t *c) {
	if (g_queue.empty())
		return real<EventFn>(name)(c);
	xcb_generic_event_t *event = g_queue.front();
	g_queue.pop_front();
	return event;
}

}  // namespace

WB_EXPORT int xcb_flush(xcb_connection_t *c) {
	const char *hold = getenv("WB_TEST_X_HOLD");
	if (hold != nullptr && access(hold, F_OK) == 0) {
		std::string held = std::string(hold) + ".held";
		if (rename(hold, held.c_str()) == 0) {
			for (int i = 0; i < 3000 && access(held.c_str(), F_OK) == 0; i++)
				usleep(10 * 1000);
			while (xcb_generic_event_t *event = real<EventFn>("xcb_poll_for_event")(c))
				g_queue.push_back(event);
		}
	}
	return real<int (*)(xcb_connection_t *)>("xcb_flush")(c);
}

WB_EXPORT xcb_generic_event_t *xcb_poll_for_event(xcb_connection_t *c) {
	return next("xcb_poll_for_event", c);
}

WB_EXPORT xcb_generic_event_t *xcb_poll_for_queued_event(xcb_connection_t *c) {
	return next("xcb_poll_for_queued_event", c);
}
