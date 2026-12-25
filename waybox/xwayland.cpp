/*
 * Xwayland: X11 programs as Waybox windows.
 *
 * Xwayland starts lazily, on the first X11 connection; DISPLAY is exported
 * right away so programs Waybox starts can find it. Managed X11 windows are
 * wb_toplevels (kind Xwayland) and share mapping, placement, focus,
 * desktops, frames and actions with xdg-shell windows through the view
 * layer. Override-redirect windows (menus, tooltips, drag icons) are not
 * managed: they are drawn where the client puts them, above ordinary
 * windows, and get keyboard focus only when they ask for it.
 */
#include "waybox/wlroots.hpp"

#if WLR_HAS_XWAYLAND

#include <poll.h>
#include <xcb/xcbext.h>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <memory>
#include <unistd.h>

#include "waybox/xwayland.h"
#include "waybox/frame_view.hpp"
#include "waybox/listener.hpp"
#include "waybox/seat.h"
#include "waybox/xdg_shell.h"
#include "waybox/output.h"
#include "waybox/proc_info.hpp"
#include "waybox/socket_peer.hpp"
#include "waybox/unique_fd.hpp"
#include "config.h"
#include "decoration.h"

namespace {

/* The surface's first buffer can come (over Wayland) before Xwayland links
 * it to its window (over X11): the two aren't synchronised. wlroots 0.20.2
 * and older then only map it at its next commit, and a window that
 * doesn't redraw (a plain dialog) never shows. Map it now, as later
 * wlroots does (a no-op there: it's mapped already). True if this did. */
bool map_if_drawn(struct wlr_surface *surface) {
	if (surface->mapped || !wlr_surface_has_buffer(surface))
		return false;
	wlr_surface_map(surface);
	return true;
}

/* ---- Override-redirect (unmanaged) windows ---- */

struct Unmanaged {
	struct wb_server *server = nullptr;
	struct wlr_xwayland_surface *xsurface = nullptr;
	struct wlr_scene_tree *tree = nullptr;
	wb::Listener tree_destroy;
	wb::Listener associate;
	wb::Listener dissociate;
	wb::Listener map;
	wb::Listener unmap;
	wb::Listener set_geometry;
	wb::Listener set_override_redirect;
	wb::Listener destroy;
};

void new_managed(struct wb_server *server, struct wlr_xwayland_surface *xs);
void new_unmanaged(struct wb_server *server, struct wlr_xwayland_surface *xs);

void unmanaged_map(Unmanaged *u) {
	struct wlr_xwayland_surface *xs = u->xsurface;
	u->tree = wlr_scene_subsurface_tree_create(u->server->unmanaged_tree,
			xs->surface);
	if (u->tree != nullptr) {
		wlr_scene_node_set_position(&u->tree->node, xs->x, xs->y);
		/* wlroots frees the tree with the surface; forget it then. */
		u->tree_destroy.connect(&u->tree->node.events.destroy, [u](void *) {
			u->tree = nullptr;
			u->tree_destroy.disconnect();
		});
	}
	if (wlr_xwayland_surface_override_redirect_wants_focus(xs))
		seat_focus_surface(u->server->seat.get(), xs->surface);
}

void unmanaged_unmap(Unmanaged *u) {
	if (u->tree != nullptr) {
		u->tree_destroy.disconnect();
		wlr_scene_node_destroy(&u->tree->node);
		u->tree = nullptr;
	}
	struct wb_server *server = u->server;
	struct wlr_seat *seat = server->seat->seat;
	if (u->xsurface->surface != nullptr &&
			seat->keyboard_state.focused_surface == u->xsurface->surface) {
		/* A menu with focus went away: back to the window it came from. */
		if (struct wb_toplevel *active = first_toplevel(server))
			seat_focus_surface(server->seat.get(), view_surface(active));
		else
			seat_focus_surface(server->seat.get(), nullptr);
	}
}

/* Follow the window's wl_surface (also when it was associated, or even
 * mapped, before we got the window: see the override-redirect switch). */
void unmanaged_associate(Unmanaged *u) {
	struct wlr_surface *surface = u->xsurface->surface;
	u->map.connect(&surface->events.map, [u](void *) { unmanaged_map(u); });
	u->unmap.connect(&surface->events.unmap, [u](void *) { unmanaged_unmap(u); });
	if (!map_if_drawn(surface) && surface->mapped)  /* (mapping calls it) */
		unmanaged_map(u);
}

void new_unmanaged(struct wb_server *server, struct wlr_xwayland_surface *xs) {
	auto *u = new Unmanaged{};
	u->server = server;
	u->xsurface = xs;
	xs->data = nullptr;
	u->associate.connect(&xs->events.associate,
			[u](void *) { unmanaged_associate(u); });
	if (xs->surface != nullptr)
		unmanaged_associate(u);
	/* A window may stop being override-redirect before it is mapped (Wine
	 * does this, e.g. for game windows): it becomes an ordinary window. */
	u->set_override_redirect.connect(&xs->events.set_override_redirect,
			[u](void *) {
		if (u->xsurface->override_redirect)
			return;
		struct wb_server *server = u->server;
		struct wlr_xwayland_surface *xs = u->xsurface;
		unmanaged_unmap(u);
		delete u;  /* the Listener members disconnect themselves */
		new_managed(server, xs);
	});
	u->dissociate.connect(&xs->events.dissociate, [u](void *) {
		u->map.disconnect();
		u->unmap.disconnect();
	});
	u->set_geometry.connect(&xs->events.set_geometry, [u](void *) {
		if (u->tree != nullptr)
			wlr_scene_node_set_position(&u->tree->node, u->xsurface->x,
					u->xsurface->y);
	});
	u->destroy.connect(&xs->events.destroy, [u](void *) {
		if (u->tree != nullptr) {
			u->tree_destroy.disconnect();
			wlr_scene_node_destroy(&u->tree->node);
		}
		delete u;  /* the Listener members disconnect themselves */
	});
}

/* ---- Managed windows ---- */

/* Games often go "fullscreen" without saying so: an undecorated window
 * exactly the size of a monitor, with no _NET_WM_STATE_FULLSCREEN. Treat
 * that as fullscreen (as GNOME and KDE do), so it covers panels instead of
 * being fitted below them. Returns whether the box matches a monitor. */
bool covers_an_output(struct wb_server *server, struct wlr_xwayland_surface *xs,
		struct wlr_box want) {
	if (xs->decorations == WLR_XWAYLAND_SURFACE_DECORATIONS_ALL)
		return false;  /* a decorated window is an ordinary big window */
	struct wb_output *output;
	wl_list_for_each(output, &server->outputs, link) {
		struct wlr_box box;
		wlr_output_layout_get_box(server->output_layout, output->wlr_output, &box);
		if (!wlr_box_empty(&box) && wlr_box_equal(&box, &want))
			return true;
	}
	return false;
}

void x11_map(struct wb_toplevel *t) {
	struct wlr_xwayland_surface *xs = t->xsurface;
	/* Start from where and how big the client asked to be; map_toplevel()
	 * places it from there (and centres dialogs over their parent). */
	const struct wlr_box own = t->x11_restore && xs->width == t->geometry.width &&
			xs->height == t->geometry.height
			? *t->x11_restore  /* the size its state gave it: not its own */
			: wlr_box{xs->x, xs->y, xs->width, xs->height};
	bool screen_sized = !t->x11_restore && covers_an_output(t->server, xs, own);
	t->x11_restore.reset();
	t->geometry = own;
	if (own.width != xs->width || own.height != xs->height)
		view_set_size(t, own.width, own.height);
	t->surface_tree = wlr_scene_subsurface_tree_create(t->scene_tree, xs->surface);
	if (t->surface_tree != nullptr) {
		assign_scene_descriptor(&t->surface_tree->node,
				wb_scene_descriptor_type::Toplevel, t);
		/* wlroots frees the tree with the surface; forget it then. */
		t->surface_tree_destroy.connect(&t->surface_tree->node.events.destroy,
				[t](void *) {
			t->surface_tree = nullptr;
			t->surface_tree_destroy.disconnect();
		});
	}
	map_toplevel(t);
	/* Maximized as it was unmapped, or asked for before it mapped: its X
	 * properties say so. */
	if (xs->maximized_horz || xs->maximized_vert)
		set_toplevel_maximized(t, wb::MaxAxes{xs->maximized_horz, xs->maximized_vert});
	if (screen_sized || xs->fullscreen) {
		/* Back over the monitor it asked for, then fullscreen there. */
		t->geometry = {xs->x, xs->y, xs->width, xs->height};
		position_toplevel(t);
		set_toplevel_fullscreen(t, true);
	}
}

void x11_unmap(struct wb_toplevel *t) {
	if (!t->mapped)
		return;
	t->x11_restore.reset();
	if (t->max_horz || t->max_vert)
		t->x11_restore = t->restore_maximize;
	else if (t->tiled)
		t->x11_restore = t->restore_tile;
	else if (t->fullscreen)
		t->x11_restore = t->restore_fullscreen;
	unmap_toplevel(t);
	/* The capture scene shows the surface, which is going away. */
	drop_window_capture(t);
	/* Frames belong to a mapped window; the surface tree goes with the
	 * surface. */
	t->frame.reset();
	if (t->server->frame_pressed == t)
		t->server->frame_pressed = nullptr;
	if (t->surface_tree != nullptr) {
		t->surface_tree_destroy.disconnect();
		wlr_scene_node_destroy(&t->surface_tree->node);
		t->surface_tree = nullptr;
	}
}

void x11_commit(struct wb_toplevel *t) {
	struct wlr_xwayland_surface *xs = t->xsurface;
	/* The client may have resized itself (or acked our configure). */
	if (xs->width != t->geometry.width || xs->height != t->geometry.height) {
		t->geometry.width = xs->width;
		t->geometry.height = xs->height;
		if (t->frame)
			update_toplevel_decoration(t);
	}
}

void x11_request_configure(struct wb_toplevel *t, void *data) {
	auto *ev = static_cast<struct wlr_xwayland_surface_configure_event *>(data);
	if (!t->mapped) {
		/* Before mapping, the client chooses its own geometry; placement
		 * happens on map. */
		wlr_xwayland_surface_configure(t->xsurface, ev->x, ev->y,
				ev->width, ev->height);
		return;
	}
	struct wlr_box want = {ev->x, ev->y, ev->width, ev->height};
	if (!t->fullscreen && covers_an_output(t->server, t->xsurface, want)) {
		/* Resizing itself to cover a monitor: fullscreen there. */
		t->geometry = want;
		position_toplevel(t);
		set_toplevel_fullscreen(t, true);
		return;
	}
	if (t->fullscreen || t->max_horz || t->max_vert) {
		/* Managed size: repeat ours so the client stays in sync. */
		view_set_size(t, t->geometry.width, t->geometry.height);
		return;
	}
	/* A floating window may move and resize itself (many X11 programs
	 * restore their saved geometry this way). */
	t->geometry = {ev->x, ev->y, ev->width, ev->height};
	view_set_size(t, ev->width, ev->height);
	position_toplevel(t);
	update_toplevel_decoration(t);
}

/* Follow the window's wl_surface (also when it was associated, or even
 * mapped, before we got the window: see the override-redirect switch). */
void managed_associate(struct wb_toplevel *t) {
	struct wlr_surface *surface = t->xsurface->surface;
	t->map.connect(&surface->events.map, [t](void *) { x11_map(t); });
	t->unmap.connect(&surface->events.unmap, [t](void *) { x11_unmap(t); });
	t->commit.connect(&surface->events.commit, [t](void *) { x11_commit(t); });
	if (!map_if_drawn(surface) && surface->mapped)  /* (mapping calls it) */
		x11_map(t);
}

void new_managed(struct wb_server *server, struct wlr_xwayland_surface *xs) {
	auto *t = new wb_toplevel{};
	t->server = server;
	t->kind = wb_view_kind::Xwayland;
	t->xsurface = xs;
	t->appeared = wb::proc_clock();
	xs->data = t;
	if (!register_toplevel(t)) {
		xs->data = nullptr;
		delete t;
		wlr_xwayland_surface_close(xs);  /* not managed: asked to go */
		return;
	}

	t->associate.connect(&xs->events.associate,
			[t](void *) { managed_associate(t); });
	if (xs->surface != nullptr)
		managed_associate(t);
	/* The reverse switch: an ordinary window turning override-redirect. */
	t->set_override_redirect.connect(&xs->events.set_override_redirect,
			[t](void *) {
		if (!t->xsurface->override_redirect)
			return;
		struct wb_server *server = t->server;
		struct wlr_xwayland_surface *xs = t->xsurface;
		x11_unmap(t);
		xs->data = nullptr;
		t->xsurface = nullptr;
		destroy_toplevel(t);
		new_unmanaged(server, xs);
	});
	t->dissociate.connect(&xs->events.dissociate, [t](void *) {
		x11_unmap(t);  /* the surface is going away, mapped or not */
		t->map.disconnect();
		t->unmap.disconnect();
		t->commit.disconnect();
	});
	t->destroy.connect(&xs->events.destroy, [t](void *) {
		x11_unmap(t);
		t->xsurface->data = nullptr;
		/* Clear the pointer so the view layer treats this as gone while the
		 * shared teardown runs. */
		t->xsurface = nullptr;
		destroy_toplevel(t);
	});
	t->request_configure.connect(&xs->events.request_configure,
			[t](void *data) { x11_request_configure(t, data); });
	/* (wlroots' own timeout, 10 s: Waybox settles X11 pings at 2.5 s, as
	 * Wayland's; this only for one still out by then) */
	t->ping_timeout.connect(&xs->events.ping_timeout, [t](void *) { toplevel_ping_unanswered(t); });
	/* Only from a held button (a press on its own titlebar), and not when
	 * fullscreen: as for Wayland windows. */
	t->request_move.connect(&xs->events.request_move, [t](void *) {
		if (t->mapped && !t->fullscreen && t->server->cursor->buttons_down > 0)
			begin_interactive(t, wb_cursor_mode::Move, 0);
	});
	t->request_resize.connect(&xs->events.request_resize, [t](void *data) {
		auto *ev = static_cast<struct wlr_xwayland_resize_event *>(data);
		if (t->mapped && !t->fullscreen && t->server->cursor->buttons_down > 0)
			begin_interactive(t, wb_cursor_mode::Resize, ev->edges);
	});
	t->request_maximize.connect(&xs->events.request_maximize, [t](void *) {
		if (t->mapped)
			set_toplevel_maximized(t, wb::MaxAxes{t->xsurface->maximized_horz, t->xsurface->maximized_vert});
	});
	t->request_fullscreen.connect(&xs->events.request_fullscreen, [t](void *) {
		if (t->mapped)
			set_toplevel_fullscreen(t, t->xsurface->fullscreen);
	});
	t->request_minimize.connect(&xs->events.request_minimize, [t](void *data) {
		auto *ev = static_cast<struct wlr_xwayland_minimize_event *>(data);
		if (t->mapped)
			set_toplevel_minimized(t, ev->minimize);
	});
	/* _NET_ACTIVE_WINDOW: X11 can't show what input was behind it, so
	 * it's taken as the user's (as Sway does): focused on this desktop, on
	 * another marked urgent (smart, the default); <activation> decides. */
	t->request_activate.connect(&xs->events.request_activate, [t](void *) {
		toplevel_request_activation(t, true);
	});
	/* WM_HINTS' urgency flag: urgent while it's set. */
	t->set_hints.connect(&xs->events.set_hints, [t, xs](void *) {
		bool want = xs->hints != nullptr &&
				(xs->hints->flags & XCB_ICCCM_WM_HINT_X_URGENCY) != 0;
		if (!t->mapped)
			return;
		struct wlr_surface *s = view_surface(t);
		bool focused = s != nullptr &&
				t->server->seat->seat->keyboard_state.focused_surface == s;
		set_toplevel_urgent(t, want && !focused);
	});
	t->set_title.connect(&xs->events.set_title,
			[t](void *) { toplevel_title_changed(t); });
	t->set_app_id.connect(&xs->events.set_class,
			[t](void *) { toplevel_app_id_changed(t); });
	t->set_decorations.connect(&xs->events.set_decorations,
			[t](void *) { update_toplevel_decoration(t); });
}

void handle_new_surface(struct wb_server *server, void *data) {
	auto *xs = static_cast<struct wlr_xwayland_surface *>(data);
	if (xs->override_redirect)
		new_unmanaged(server, xs);
	else
		new_managed(server, xs);
}

/* libxcb, writing to the X server, also reads what has come, and keeps the
 * events in memory. wlroots 0.19 to 0.20.3 looks there only when more comes
 * from the server, so a window opened at that moment didn't show until some
 * X11 program did something else. Later wlroots looks after every event (its
 * 3ced153d). Here: whenever something was written, the server is asked
 * something cheap, and its answer has wlroots read, what's in memory first.
 *
 * Looked at after each round of the event loop, as a checked source is; the
 * pipe is only there to have one, and nothing is ever written to it. */
class QueuedEvents {
public:
	explicit QueuedEvents(struct wb_server *server) : server_(server) {
		int fds[2];
		if (pipe2(fds, O_CLOEXEC) != 0)
			return;
		read_.reset(fds[0]);
		write_.reset(fds[1]);
		source_ = wl_event_loop_add_fd(server->wl_event_loop, read_.get(), WL_EVENT_READABLE,
				[](int, uint32_t, void *data) {
			static_cast<QueuedEvents *>(data)->look();
			return 0;  /* (nothing more to do this round) */
		}, this);
		if (source_ != nullptr)
			wl_event_source_check(source_);
	}
	~QueuedEvents() {
		if (source_ != nullptr)
			wl_event_source_remove(source_);
	}
	QueuedEvents(const QueuedEvents &) = delete;
	QueuedEvents &operator=(const QueuedEvents &) = delete;

private:
	void look() {
		xcb_connection_t *c = wlr_xwayland_get_xwm_connection(server_->xwayland);
		if (c == nullptr || (c == connection_ && xcb_total_written(c) == written_))
			return;
		xcb_discard_reply(c, xcb_get_input_focus(c).sequence);
		xcb_flush(c);
		connection_ = c;
		written_ = xcb_total_written(c);
	}

	struct wb_server *server_;
	wb::UniqueFd read_, write_;
	struct wl_event_source *source_ = nullptr;
	xcb_connection_t *connection_ = nullptr;
	uint64_t written_ = 0;
};
std::unique_ptr<QueuedEvents> g_queued_events;

}  // namespace

void xwayland_update_cursor(struct wb_server *server) {
	if (server->xwayland == nullptr || server->cursor == nullptr ||
			server->cursor->xcursor_manager == nullptr)
		return;
	/* (loaded so far only at the scales the cursor was shown at) */
	wlr_xcursor_manager_load(server->cursor->xcursor_manager, 1);
	if (struct wlr_xcursor *xc = wlr_xcursor_manager_get_xcursor(
			server->cursor->xcursor_manager, "default", 1)) {
		struct wlr_xcursor_image *img = xc->images[0];
#if WLR_VERSION_MAJOR == 0 && WLR_VERSION_MINOR < 20
		wlr_xwayland_set_cursor(server->xwayland, img->buffer,
				img->width * 4, img->width, img->height,
				static_cast<int32_t>(img->hotspot_x),
				static_cast<int32_t>(img->hotspot_y));
#else  /* 0.20 takes a wlr_buffer */
		wlr_xwayland_set_cursor(server->xwayland,
				wlr_xcursor_image_get_buffer(img),
				static_cast<int32_t>(img->hotspot_x),
				static_cast<int32_t>(img->hotspot_y));
#endif
	}
}

void init_xwayland(struct wb_server *server) {
	if (server->config != nullptr && !server->config->xwayland) {
		wlr_log(WLR_INFO, "%s", _("Xwayland disabled in rc.xml"));
		return;
	}
	server->xwayland = wlr_xwayland_create(server->wl_display,
			server->compositor, true /* lazy: start on first X11 client */);
	if (server->xwayland == nullptr) {
		wlr_log(WLR_ERROR, "%s", _("Could not set up Xwayland; X11 programs will not run"));
		return;
	}
	server->new_xwayland_surface.connect(&server->xwayland->events.new_surface,
			[server](void *data) { handle_new_surface(server, data); });
	server->xwayland_ready.connect(&server->xwayland->events.ready,
			[server](void *) {
		wlr_xwayland_set_seat(server->xwayland, server->seat->seat);
		/* The root window's cursor (X11 programs that never set one). */
		xwayland_update_cursor(server);
		wlr_log(WLR_INFO, "Xwayland ready on DISPLAY=%s",
				server->xwayland->display_name);
	});
	g_queued_events = std::make_unique<QueuedEvents>(server);
	setenv("DISPLAY", server->xwayland->display_name, true);
	wlr_log(WLR_INFO, "Xwayland on DISPLAY=%s (starts on first use)",
			server->xwayland->display_name);
}

/* _NET_WM_PING's atom, asked of the X server once. */
static xcb_atom_t net_wm_ping(struct wb_server *server) {
	static xcb_atom_t atom = XCB_ATOM_NONE;
	if (atom != XCB_ATOM_NONE || server->xwayland == nullptr)
		return atom;
	xcb_connection_t *c = wlr_xwayland_get_xwm_connection(server->xwayland);
	if (c == nullptr)
		return atom;
	xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(c,
			xcb_intern_atom(c, 1, 12, "_NET_WM_PING"), nullptr);
	if (r != nullptr) {
		atom = r->atom;
		free(r);
	}
	return atom;
}

bool x11_ping(struct wb_toplevel *t) {
	struct wlr_xwayland_surface *xs = t->xsurface;
	if (xs == nullptr)
		return false;
	xcb_atom_t ping = net_wm_ping(t->server);
	if (ping == XCB_ATOM_NONE)
		return false;
	for (size_t i = 0; i < xs->protocols_len; ++i)
		if (xs->protocols[i] == ping) {
			wlr_xwayland_surface_ping(xs);
			return true;
		}
	return false;
}

bool x11_pinging(struct wb_toplevel *t) {
	return t->xsurface != nullptr && t->xsurface->pinging;
}

/* The window's client cut off, and the X server's word that it did: false
 * if it had none (its window gone already), or didn't answer in time (it
 * may be waiting for Waybox: never for long). */
static bool kill_client_answered(xcb_connection_t *c, xcb_window_t window) {
	using clock = std::chrono::steady_clock;
	xcb_void_cookie_t cut = xcb_kill_client_checked(c, window);
	xcb_get_input_focus_cookie_t sync = xcb_get_input_focus(c);
	xcb_flush(c);
	const auto until = clock::now() + std::chrono::milliseconds(250);
	void *reply = nullptr;
	xcb_generic_error_t *err = nullptr;
	while (xcb_poll_for_reply(c, sync.sequence, &reply, &err) == 0) {
		auto left = std::chrono::ceil<std::chrono::milliseconds>(until - clock::now()).count();
		if (left <= 0) {
			xcb_discard_reply(c, sync.sequence);
			xcb_discard_reply(c, cut.sequence);
			return false;
		}
		struct pollfd p {.fd = xcb_get_file_descriptor(c), .events = POLLIN, .revents = 0};
		poll(&p, 1, static_cast<int>(left));
	}
	bool answered = reply != nullptr;
	free(reply);
	free(err);
	if (!answered)
		return false;
	err = xcb_request_check(c, cut);  /* (answered already: it doesn't wait) */
	bool done = err == nullptr;
	free(err);
	return done;
}

/* Cut off where the X server names no process (FreeBSD's), a paused
 * program ended all the same: its process is the one whose connection
 * went (socket_peer.hpp), or nothing is signaled. (One held by a tracer
 * ends when that lets it go or exits: FreeBSD keeps a SIGKILL until then.) */
static void kill_unnamed_client(struct wb_toplevel *t, xcb_connection_t *c,
		const wb::ServerConnections &before) {
	if (!kill_client_answered(c, t->xsurface->window_id)) {
		wlr_log(WLR_INFO, "%s", "wb-kill x11: its process isn't known (the X server didn't confirm)");
		return;
	}
	wb::CutClient cut = wb::cut_client(before);
	if (!cut.holder) {
		wlr_log(WLR_INFO, "wb-kill x11: its process isn't known (%.*s)",
				static_cast<int>(cut.why.size()), cut.why.data());
		return;
	}
	pid_t pid = cut.holder->pid;
	if (wb::cut_client_paused(*cut.holder, t->appeared) && kill(pid, SIGKILL) == 0)
		wlr_log(WLR_INFO, "wb-kill x11 %d KILL (paused)", static_cast<int>(pid));
	else
		wlr_log(WLR_INFO, "wb-kill x11 %d: left alone (running, or not certainly its process)",
				static_cast<int>(pid));
}

bool x11_kill_client(struct wb_toplevel *t) {
	xcb_connection_t *c = t->xsurface != nullptr && t->server->xwayland != nullptr
			? wlr_xwayland_get_xwm_connection(t->server->xwayland) : nullptr;
	if (c == nullptr)
		return false;
	/* Its process, as the X server knows it (XRes: the connection's
	 * credentials), read before it's cut off. */
	pid_t pid = t->xsurface->pid;
	if (pid <= 1)
		if (auto before = wb::server_connections(xcb_get_file_descriptor(c))) {
			kill_unnamed_client(t, c, *before);
			return true;
		}
	xcb_kill_client(c, t->xsurface->window_id);
	xcb_flush(c);
	/* A paused program (stopped, or held by a tracer) can't end on losing
	 * its connection: it'd stay, its window gone, holding memory and
	 * locks. The user's own, and paused: ended (a proxy, ssh -X's, isn't
	 * paused while it serves). */
	if (pid <= 1 || pid == getpid()) {
		/* (the X server didn't say, nor could the system) */
		wlr_log(WLR_INFO, "%s", "wb-kill x11: its process isn't known");
	} else {
		/* (its process held first, where the system can: the signal goes
		 * to that one, whatever has the pid by then) */
		wb::UniqueFd handle = wb::proc_handle(pid);
		wb::ProcInfo p = wb::proc_info(pid);
		/* Started after the window appeared: not its process (it ended,
		 * its pid another's now): left alone. */
		bool same = wb::proc_started_by(p, t->appeared);
		if (p.found && p.uid == getuid() && p.state == "stopped" && same) {
			if (handle ? wb::proc_handle_kill(handle.get(), SIGKILL) : kill(pid, SIGKILL) == 0)
				wlr_log(WLR_INFO, "wb-kill x11 %d KILL (paused)", static_cast<int>(pid));
		} else if (p.found && !same) {
			wlr_log(WLR_INFO, "wb-kill x11 %d: started after its window, not its process", static_cast<int>(pid));
		}
	}
	return true;
}

void finish_xwayland(struct wb_server *server) {
	if (server->xwayland == nullptr)
		return;
	g_queued_events.reset();
	server->new_xwayland_surface.disconnect();
	server->xwayland_ready.disconnect();
	wlr_xwayland_destroy(server->xwayland);
	server->xwayland = nullptr;
}

#else  /* !WLR_HAS_XWAYLAND */

#include "waybox/xwayland.h"

void init_xwayland(struct wb_server *) {}
void finish_xwayland(struct wb_server *) {}
void xwayland_update_cursor(struct wb_server *) {}
bool x11_ping(struct wb_toplevel *) { return false; }
bool x11_pinging(struct wb_toplevel *) { return false; }
bool x11_kill_client(struct wb_toplevel *) { return false; }

#endif
