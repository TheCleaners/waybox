#include "wb_test.hpp"

#include <memory>
#include <string>

#include "waybox/listener.hpp"

/*
 * A callback that replaces or destroys its own Listener finishes on its own
 * captures. (Run under ASan too: a callable freed while it runs is a
 * use-after-free there.)
 */

namespace {

struct State {
	wb::Listener listener;
	struct wl_signal signal;
	int out = 0;
	State() { wl_signal_init(&signal); }
};

}  // namespace

/* Small captures, kept inside the std::function itself: replaced while
 * running, they would be the new callback's. */
WB_TEST(listener_reconnect_in_own_callback_small) {
	State st;
	State *p = &st;
	int tag = 41;
	st.listener.connect(&st.signal, [p, tag](void *) {
		p->listener.connect(&p->signal, [p, other = 7](void *) { p->out = other; });
		p->out = tag;
	});
	wl_signal_emit_mutable(&st.signal, nullptr);
	WB_CHECK_EQ(st.out, 41);
	/* The next one goes to the new callback, once. */
	wl_signal_emit_mutable(&st.signal, nullptr);
	WB_CHECK_EQ(st.out, 7);
	WB_CHECK(st.listener.connected());
}

/* Captures on the heap: replaced while running, freed under it. */
WB_TEST(listener_reconnect_in_own_callback_heap) {
	State st;
	State *p = &st;
	std::string text(100, 'x');
	std::string seen;
	std::string *seen_p = &seen;
	st.listener.connect(&st.signal, [p, text, seen_p](void *) {
		p->listener.connect(&p->signal, [](void *) {});
		*seen_p = text;
	});
	wl_signal_emit_mutable(&st.signal, nullptr);
	WB_CHECK(seen == std::string(100, 'x'));
}

/* Destroyed by its own callback: the callback still has its captures, and
 * the Listener isn't touched again. Others on the signal still run. */
WB_TEST(listener_destroyed_in_own_callback) {
	struct wl_signal signal;
	wl_signal_init(&signal);
	auto owned = std::make_unique<wb::Listener>();
	std::unique_ptr<wb::Listener> *owned_p = &owned;
	std::string text(100, 'y');
	std::string seen;
	std::string *seen_p = &seen;
	owned->connect(&signal, [owned_p, text, seen_p](void *) {
		owned_p->reset();
		*seen_p = text;
	});
	int after = 0;
	wb::Listener other;
	other.connect(&signal, [&after](void *) { ++after; });
	wl_signal_emit_mutable(&signal, nullptr);
	WB_CHECK(owned == nullptr);
	WB_CHECK(seen == std::string(100, 'y'));
	WB_CHECK_EQ(after, 1);
	wl_signal_emit_mutable(&signal, nullptr);
	WB_CHECK_EQ(after, 2);
}

/* Disconnected by its own callback: not called again; reconnected, it is. */
WB_TEST(listener_disconnect_in_own_callback) {
	State st;
	State *p = &st;
	st.listener.connect(&st.signal, [p](void *) {
		++p->out;
		p->listener.disconnect();
	});
	wl_signal_emit_mutable(&st.signal, nullptr);
	wl_signal_emit_mutable(&st.signal, nullptr);
	WB_CHECK_EQ(st.out, 1);
	WB_CHECK(!st.listener.connected());
	st.listener.connect(&st.signal, [p](void *data) { p->out = *static_cast<int *>(data); });
	int value = 5;
	wl_signal_emit_mutable(&st.signal, &value);
	WB_CHECK_EQ(st.out, 5);
}
