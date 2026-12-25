#include <algorithm>
#include <set>
#include <unistd.h>
#include "script.h"
#include "bell.h"
#include "toplevel_drag.h"
#include "waybox/session_lock.h"
#include "waybox/window_icon.h"
#include "waybox/desktop_popup.hpp"
#include "waybox/wlroots.hpp"

#include "idle.h"
#include "layer_shell.h"
#include "waybox/frame_view.hpp"
#include "waybox/geometry.hpp"
#include "waybox/xdg_shell.h"
#include "waybox/ask_card.hpp"
#include "waybox/agent_compositor.hpp"
#include "waybox/xwayland.h"
#include "waybox/xdg_session.h"
#include "waybox/ask.hpp"
#include "ipc.h"
#include "decoration.h"
#include "waybox/workspace.h"
#include "waybox/menu_widget.hpp"
#include "waybox/contains.hpp"

static void log_geometry(struct wb_toplevel *toplevel, const char *tag);
void update_agent_ui_ring(struct wb_toplevel *t);

wb::FrameInsets toplevel_insets(struct wb_toplevel *toplevel) {
	if (toplevel != nullptr && toplevel->frame)
		return toplevel->frame->insets();
	return wb::FrameInsets{};
}

static void follow_monitor_desktop(struct wb_toplevel *t);

/* The monitor its middle is on, and where on it (for coming back to it). */
static void note_output(struct wb_toplevel *t) {
	struct wlr_output *out = wlr_output_layout_output_at(t->server->output_layout,
			t->geometry.x + t->geometry.width / 2.0, t->geometry.y + t->geometry.height / 2.0);
	if (out == nullptr)
		return;
	struct wlr_box box;
	wlr_output_layout_get_box(t->server->output_layout, out, &box);
	t->on_output = out->name;
	t->on_dx = t->geometry.x - box.x;
	t->on_dy = t->geometry.y - box.y;
}

/* A taskbar told which monitors it's on (each it's partly on, whether it's
 * shown there now or not; one off every monitor, the nearest). wlroots sends
 * only what changed. */
static void update_foreign_outputs(struct wb_toplevel *t) {
	if (t->wlr_foreign_handle == nullptr)
		return;
	struct wlr_output *nearest = get_active_output(t);
	struct wb_output *o;
	wl_list_for_each(o, &t->server->outputs, link) {
		struct wlr_box box, on;
		wlr_output_layout_get_box(t->server->output_layout, o->wlr_output, &box);
		if (!wlr_box_empty(&box) && (o->wlr_output == nearest ||
				wlr_box_intersection(&on, &box, &t->geometry)))
			wlr_foreign_toplevel_handle_v1_output_enter(t->wlr_foreign_handle, o->wlr_output);
		else
			wlr_foreign_toplevel_handle_v1_output_leave(t->wlr_foreign_handle, o->wlr_output);
	}
}

void position_toplevel(struct wb_toplevel *toplevel) {
	if (toplevel == nullptr || toplevel->scene_tree == nullptr)
		return;
	xdg_session_toplevel_changed(toplevel);
	/* The container holds the decorations; the client surface sits inside it at
	 * the insets, so to land the client at geometry.x/y the container goes up
	 * and left by the inset amount. With no frame the insets are zero. */
	wb::FrameInsets in = toplevel_insets(toplevel);
	wlr_scene_node_set_position(&toplevel->scene_tree->node,
			toplevel->geometry.x - in.left, toplevel->geometry.y - in.top);
	note_output(toplevel);
	update_foreign_outputs(toplevel);
	follow_monitor_desktop(toplevel);
	view_moved(toplevel);
}

/* A scene node's wb_toplevel, via its tagged wb_scene_descriptor, or NULL if
 * the node does not belong to a toplevel (e.g. a layer-shell node). */
struct wb_toplevel *toplevel_from_node(struct wlr_scene_node *node) {
	if (node == nullptr || node->data == nullptr)
		return nullptr;
	auto *desc = static_cast<struct wb_scene_descriptor *>(node->data);
	if (desc->type != wb_scene_descriptor_type::Toplevel)
		return nullptr;
	return static_cast<struct wb_toplevel *>(desc->data);
}

/* zwlr-foreign-toplevel-management (taskbar) integration. A handle exists
 * while the toplevel is mapped; these helpers keep it in sync and translate
 * taskbar requests into the canonical state setters. */
static void update_foreign_activation(struct wb_server *server,
		struct wb_toplevel *focused) {
	struct wb_toplevel *t;
	wl_list_for_each(t, &server->toplevels, link) {
		if (t->wlr_foreign_handle != nullptr)
			wlr_foreign_toplevel_handle_v1_set_activated(
					t->wlr_foreign_handle, t == focused);
	}
}

static void create_foreign_handle(struct wb_toplevel *toplevel) {
	struct wb_server *server = toplevel->server;
	auto *handle = wlr_foreign_toplevel_handle_v1_create(
			server->foreign_toplevel_manager);
	toplevel->wlr_foreign_handle = handle;

	wlr_foreign_toplevel_handle_v1_set_app_id(handle, view_app_id(toplevel));
	wlr_foreign_toplevel_handle_v1_set_title(handle, view_title(toplevel));
	update_foreign_outputs(toplevel);

	/* While the screen is locked, a taskbar (any client outside a sandbox
	 * may bind this) changes nothing behind the lock screen. */
	toplevel->foreign_request_activate.connect(&handle->events.request_activate,
			[toplevel](void *) {
		if (!session_locked(toplevel->server))
			focus_toplevel(toplevel);
	});
	toplevel->foreign_request_close.connect(&handle->events.request_close,
			[toplevel](void *) {
		if (!session_locked(toplevel->server))
			wb_close_window(toplevel);
	});
	toplevel->foreign_request_maximize.connect(&handle->events.request_maximize,
			[toplevel](void *data) {
		if (session_locked(toplevel->server))
			return;
		auto *e = static_cast<
				struct wlr_foreign_toplevel_handle_v1_maximized_event *>(data);
		set_toplevel_maximized(toplevel, wb::MaxAxes::both(e->maximized));
	});
	toplevel->foreign_request_fullscreen.connect(
			&handle->events.request_fullscreen, [toplevel](void *data) {
		if (session_locked(toplevel->server))
			return;
		auto *e = static_cast<
				struct wlr_foreign_toplevel_handle_v1_fullscreen_event *>(data);
		set_toplevel_fullscreen(toplevel, e->fullscreen, e->output);
	});
	toplevel->foreign_request_minimize.connect(&handle->events.request_minimize,
			[toplevel](void *data) {
		if (session_locked(toplevel->server))
			return;
		auto *e = static_cast<
				struct wlr_foreign_toplevel_handle_v1_minimized_event *>(data);
		set_toplevel_minimized(toplevel, e->minimized);
	});
}

static void destroy_foreign_handle(struct wb_toplevel *toplevel) {
	if (toplevel->wlr_foreign_handle == nullptr)
		return;
	/* Disconnect before destroying the handle, whose signals would otherwise
	 * be freed while our listeners are still attached. */
	toplevel->foreign_request_activate.disconnect();
	toplevel->foreign_request_close.disconnect();
	toplevel->foreign_request_maximize.disconnect();
	toplevel->foreign_request_minimize.disconnect();
	toplevel->foreign_request_fullscreen.disconnect();
	wlr_foreign_toplevel_handle_v1_destroy(toplevel->wlr_foreign_handle);
	toplevel->wlr_foreign_handle = nullptr;
}

/* What's under a point, for input: the scene's topmost node there,
 * leaving out what is only drawn (bell flashes). */
static struct wlr_scene_node *input_node_at(struct wb_server *server, double lx,
		double ly, double *sx, double *sy) {
	bell_flashes_set_enabled(false);
	struct wlr_scene_node *node =
		wlr_scene_node_at(&server->scene->tree.node, lx, ly, sx, sy);
	bell_flashes_set_enabled(true);
	return node;
}

struct wb_toplevel *get_toplevel_at(
		struct wb_server *server, double lx, double ly,
		struct wlr_surface **surface, double *sx, double *sy) {
	/* This returns the topmost node in the scene at the given layout coords.
	 * we only care about surface nodes as we are specifically looking for a
	 * surface in the surface tree of a wb_toplevel. */
	struct wlr_scene_node *node = input_node_at(server, lx, ly, sx, sy);
	if (node == nullptr || node->type != WLR_SCENE_NODE_BUFFER) {
		return nullptr;
	}
	struct wlr_scene_buffer *scene_buffer = wlr_scene_buffer_from_node(node);
	struct wlr_scene_surface *scene_surface =
		wlr_scene_surface_try_from_buffer(scene_buffer);
	if (!scene_surface) {
		return nullptr;
	}

	*surface = scene_surface->surface;
	/* Walk up to the nearest node carrying a data pointer. Both toplevels and
	 * layer-shell surfaces/popups set node.data, but to different types, so we
	 * must confirm the result is actually one of our toplevels before
	 * returning it -- otherwise clicking a panel (e.g. Waybar) would hand back
	 * a wb_scene_descriptor reinterpreted as a wb_toplevel. */
	struct wlr_scene_tree *tree = node->parent;
	while (tree != nullptr && tree->node.data == nullptr) {
		tree = tree->node.parent;
	}
	if (tree == nullptr) {
		return nullptr;
	}
	/* The descriptor tags the node type, so a layer-shell node yields NULL
	 * here. We still confirm the candidate is a live toplevel (guarding against
	 * a descriptor that briefly outlives its deleted toplevel). */
	struct wb_toplevel *candidate = toplevel_from_node(&tree->node);
	if (candidate == nullptr) {
		return nullptr;
	}
	struct wb_toplevel *toplevel;
	wl_list_for_each(toplevel, &server->toplevels, link) {
		if (toplevel == candidate) {
			return candidate;
		}
	}
	return nullptr;
}

struct wb_toplevel *toplevel_frame_at(struct wb_server *server, double lx,
		double ly, wb::FrameHit *hit) {
	double sx, sy;
	struct wlr_scene_node *node = input_node_at(server, lx, ly, &sx, &sy);
	if (node == nullptr)
		return nullptr;

	/* Walk up (inclusive) to the nearest node carrying a toplevel descriptor —
	 * a decoration node resolves to its container, a client buffer to its
	 * surface tree. */
	struct wb_toplevel *toplevel = nullptr;
	for (struct wlr_scene_node *n = node; n != nullptr;
			n = n->parent != nullptr ? &n->parent->node : nullptr) {
		if (n->data != nullptr) {
			toplevel = toplevel_from_node(n);
			if (toplevel != nullptr)
				break;
		}
	}
	if (toplevel == nullptr || !toplevel->frame)
		return nullptr;

	/* Confirm it is a live toplevel, then hit-test against the frame in
	 * frame-local coordinates (the container sits at geometry - insets). */
	bool live = false;
	struct wb_toplevel *t;
	wl_list_for_each(t, &server->toplevels, link) {
		if (t == toplevel) { live = true; break; }
	}
	if (!live)
		return nullptr;

	wb::FrameInsets in = toplevel->frame->insets();
	int ox = static_cast<int>(lx) - (toplevel->geometry.x - in.left);
	int oy = static_cast<int>(ly) - (toplevel->geometry.y - in.top);
	wb::FrameHit h = wb::frame_part_at(ox, oy, toplevel->frame->outer_width(),
			toplevel->frame->outer_height(), toplevel->frame->metrics(),
			toplevel->frame->buttons(), toplevel->frame->left_buttons());
	if (h.part == wb::FramePart::Client || h.part == wb::FramePart::None)
		return nullptr;  /* the client surface (or outside) — let normal handling run */
	if (hit != nullptr)
		*hit = h;
	return toplevel;
}

/* Returns the active (most recently focused) toplevel, or NULL if there are
 * none. This is the head of the focus order, which is independent of the
 * stacking order (server->toplevels). */
struct wb_toplevel *first_toplevel(struct wb_server *server) {
	if (wl_list_empty(&server->focus_order)) {
		return nullptr;
	}
	/* The most recently focused window that is shown: new windows join
	 * the focus order before they map. */
	struct wb_toplevel *toplevel = nullptr, *t;
	wl_list_for_each(t, &server->focus_order, focus_link)
		if (t->mapped) {
			toplevel = t;
			break;
		}
	/* The last window focused on another desktop is not the active one. */
	if (toplevel == nullptr || !toplevel_on_current_desktop(toplevel))
		return nullptr;
	return toplevel;
}

/* Update every framed toplevel's active styling to match the current focus. */
static void sync_frame_active(struct wb_server *server) {
	struct wb_toplevel *active = first_toplevel(server);
	struct wb_toplevel *t;
	wl_list_for_each(t, &server->toplevels, link) {
		if (t->frame)
			t->frame->set_active(t == active);
	}
}

/* Raise a toplevel to the top of the stacking order (z-order), without
 * touching focus. */
static void raise_with_children(struct wb_toplevel *toplevel, int depth) {
	/* A dialog lives in its window's layer (the fullscreen layer, for a
	 * fullscreen window), so it is drawn above it. */
	if (depth > 0 && !toplevel->fullscreen) {
		struct wb_toplevel *parent = view_parent(toplevel);
		if (parent != nullptr && toplevel->scene_tree->node.parent !=
				parent->scene_tree->node.parent)
			wlr_scene_node_reparent(&toplevel->scene_tree->node,
					parent->scene_tree->node.parent);
	}
	wlr_scene_node_raise_to_top(&toplevel->scene_tree->node);
	wl_list_remove(&toplevel->link);
	wl_list_insert(&toplevel->server->toplevels, &toplevel->link);
	if (depth >= 8)
		return;  /* parent cycles can't loop */
	/* Its dialogs stay above it, in the order they were (bottom first). */
	std::vector<struct wb_toplevel *> children;
	struct wb_toplevel *c;
	wl_list_for_each_reverse(c, &toplevel->server->toplevels, link)
		if (c != toplevel && c->mapped && view_parent(c) == toplevel)
			children.push_back(c);
	for (struct wb_toplevel *child : children)
		raise_with_children(child, depth + 1);
}

void raise_toplevel(struct wb_toplevel *toplevel) {
	if (toplevel == nullptr)
		return;
	raise_with_children(toplevel, 0);
}

/* The window a dialog (of a dialog...) belongs to; the window itself if it
 * isn't one. */
static struct wb_toplevel *family_root(struct wb_toplevel *t) {
	for (int depth = 0; t != nullptr && depth < 8; ++depth) {
		struct wb_toplevel *parent = view_parent(t);
		if (parent == nullptr)
			break;
		t = parent;
	}
	return t;
}

/* As in Openbox: a fullscreen window (with its dialogs) is above panels and
 * other windows only while it is the active window. Once another window is
 * focused (one that just opened, one picked with Alt+Tab), the fullscreen
 * one is stacked with ordinary windows, so the focused window is seen;
 * focused again, it is back on top. */
struct wlr_scene_tree *toplevel_layer_tree(struct wb_server *server, int layer) {
	return server->toplevel_layers[std::clamp(layer, -1, 1) + 1];
}

static void update_fullscreen_layers(struct wb_server *server);

void set_toplevel_layer(struct wb_toplevel *toplevel, int layer) {
	layer = std::clamp(layer, -1, 1);
	if (toplevel == nullptr || toplevel->scene_tree == nullptr || toplevel->layer == layer)
		return;
	toplevel->layer = layer;
	struct wb_server *server = toplevel->server;
	/* Out of the fullscreen layer it stays put: update_fullscreen_layers
	 * puts it in its own layer when it's no longer the active fullscreen. */
	bool in_fullscreen = false;
	struct wb_output *o;
	wl_list_for_each(o, &server->outputs, link)
		if (toplevel->scene_tree->node.parent == o->layers.shell_fullscreen)
			in_fullscreen = true;
	if (!in_fullscreen) {
		wlr_scene_node_reparent(&toplevel->scene_tree->node, toplevel_layer_tree(server, layer));
		wlr_scene_node_raise_to_top(&toplevel->scene_tree->node);
	}
	update_fullscreen_layers(server);
	ipc_window_event(toplevel, "state");
}

static void update_fullscreen_layers(struct wb_server *server) {
	struct wb_toplevel *root = family_root(first_toplevel(server));
	bool moved = false;
	struct wb_toplevel *t;
	wl_list_for_each(t, &server->toplevels, link) {
		if (!t->mapped || t->scene_tree == nullptr)
			continue;
		struct wb_toplevel *r = family_root(t);
		struct wlr_scene_tree *target = toplevel_layer_tree(server, t->layer);
		if (r != nullptr && r == root && r->fullscreen) {
			struct wlr_output *wo = get_active_output(r);
			if (wo != nullptr && wo->data != nullptr)
				target = static_cast<struct wb_output *>(wo->data)->layers.shell_fullscreen;
		}
		if (t->scene_tree->node.parent != target) {
			wlr_scene_node_reparent(&t->scene_tree->node, target);
			moved = true;
		}
	}
	/* A window moved down lands on top of the ordinary ones: the active
	 * window (and its dialogs) back above it. */
	if (moved && root != nullptr)
		raise_with_children(root, 0);
}

/* Lower a toplevel to the bottom of the stacking order, without touching
 * focus. */
void lower_toplevel(struct wb_toplevel *toplevel) {
	if (toplevel == nullptr)
		return;
	wlr_scene_node_lower_to_bottom(&toplevel->scene_tree->node);
	wl_list_remove(&toplevel->link);
	wl_list_insert(toplevel->server->toplevels.prev, &toplevel->link);
}

void toggle_show_desktop(struct wb_server *server, struct wb_output *only) {
	auto here = [only](struct wb_toplevel *t) {
		return only == nullptr || get_active_output(t) == only->wlr_output;
	};
	server->show_desktop_busy = true;
	struct wb_toplevel *t;
	/* Shown already (those here hidden by it): back; else hide them. */
	bool shown_already = false;
	wl_list_for_each(t, &server->toplevels, link)
		if (t->hidden_by_show_desktop && here(t))
			shown_already = true;
	if (!shown_already) {
		/* Collected first: minimizing moves a window in the list. */
		std::vector<struct wb_toplevel *> shown;
		wl_list_for_each(t, &server->toplevels, link)
			if (t->mapped && !t->minimized && toplevel_on_current_desktop(t) && here(t))
				shown.push_back(t);
		for (struct wb_toplevel *w : shown) {
			w->hidden_by_show_desktop = true;
			set_toplevel_minimized(w, true);
		}
		wlr_log(WLR_INFO, "wb-showdesktop on %zu", shown.size());
	} else {
		std::vector<struct wb_toplevel *> back;
		wl_list_for_each(t, &server->toplevels, link)
			if (t->hidden_by_show_desktop && here(t))
				back.push_back(t);
		/* Bottom to top, so they stack as they were. */
		for (auto it = back.rbegin(); it != back.rend(); ++it) {
			(*it)->hidden_by_show_desktop = false;
			if ((*it)->mapped && (*it)->minimized)
				set_toplevel_minimized(*it, false);
		}
		wlr_log(WLR_INFO, "wb-showdesktop off %zu", back.size());
	}
	/* Showing the desktop while any window anywhere is hidden by it. */
	server->showing_desktop = false;
	wl_list_for_each(t, &server->toplevels, link)
		if (t->hidden_by_show_desktop)
			server->showing_desktop = true;
	server->show_desktop_busy = false;
}

/* A window focused while the desktop is shown: that ends it, the others
 * left minimized. */
static void end_show_desktop(struct wb_server *server) {
	if (!server->showing_desktop || server->show_desktop_busy)
		return;
	struct wb_toplevel *t;
	wl_list_for_each(t, &server->toplevels, link)
		t->hidden_by_show_desktop = false;
	server->showing_desktop = false;
	wlr_log(WLR_INFO, "%s", "wb-showdesktop ended");
}

/* Agent UI's own frame: a ring just outside the whole window (its frame,
 * if any), violet between white lines, unlike the theme's frames and the
 * compositor's cards; it follows the window's size. */
void update_agent_ui_ring(struct wb_toplevel *t) {
	if (!t->agent_ui && t->agent_ui_ring != nullptr) {  /* (mapped again, not as agent UI) */
		wlr_scene_node_destroy(&t->agent_ui_ring->node);
		t->agent_ui_ring = nullptr;
	}
	if (!t->agent_ui || t->scene_tree == nullptr)
		return;
	if (t->agent_ui_ring == nullptr)
		t->agent_ui_ring = wlr_scene_tree_create(t->scene_tree);
	if (t->agent_ui_ring == nullptr)
		return;
	struct wlr_scene_node *child, *tmp;
	wl_list_for_each_safe(child, tmp, &t->agent_ui_ring->children, link)
		wlr_scene_node_destroy(child);
	wb::FrameInsets in = toplevel_insets(t);
	int w = t->geometry.width + in.left + in.right, h = t->geometry.height + in.top + in.bottom;
	static const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
	static const float violet[4] = {0.486f, 0.227f, 0.929f, 1.0f};
	auto ring = [&](int x, int y, int bw, int bh, int b, const float *c) {
		if (bw <= 2 * b || bh <= 2 * b)
			return;
		const int r[4][4] = {{x, y, bw, b}, {x, y + bh - b, bw, b}, {x, y + b, b, bh - 2 * b},
				{x + bw - b, y + b, b, bh - 2 * b}};
		for (const auto &s : r)
			if (struct wlr_scene_rect *rect = wlr_scene_rect_create(t->agent_ui_ring, s[2], s[3], c))
				wlr_scene_node_set_position(&rect->node, s[0], s[1]);
	};
	/* (just outside it: none of the window's own drawing hidden) */
	ring(-5, -5, w + 10, h + 10, 1, white);
	ring(-4, -4, w + 8, h + 8, 3, violet);
	ring(-1, -1, w + 2, h + 2, 1, white);
	wlr_scene_node_raise_to_top(&t->agent_ui_ring->node);
}

bool agent_ui_paused(struct wb_toplevel *t) {
	return t != nullptr && t->agent_ui && wb::ask_now_ms() < t->agent_ui_from_ms;
}

pid_t view_pid(struct wb_toplevel *t, uid_t *uid) {
	*uid = static_cast<uid_t>(-1);
#if WLR_HAS_XWAYLAND
	if (t->kind == wb_view_kind::Xwayland)
		return -1;  /* (its connection's process can be a proxy's: ssh -X) */
#endif
	struct wlr_surface *s = view_surface(t);
	if (s == nullptr || s->resource == nullptr)
		return -1;
	pid_t pid = -1;
	gid_t gid;
	wl_client_get_credentials(wl_resource_get_client(s->resource), &pid, uid, &gid);
	return pid;
}

static void show_desktop_of(struct wb_toplevel *toplevel);

void unfocus_toplevel(struct wb_toplevel *toplevel) {
	struct wb_server *server = toplevel->server;
	struct wlr_surface *s = view_surface(toplevel);
	if (s == nullptr || server->seat->seat->keyboard_state.focused_surface != s)
		return;
	seat_focus_surface(server->seat.get(), nullptr);
	sync_frame_active(server);
	wlr_log(WLR_INFO, "wb-focus none (unfocused %s)", view_app_id(toplevel));
}

void focus_order_to_bottom(struct wb_toplevel *toplevel) {
	wl_list_remove(&toplevel->focus_link);
	wl_list_insert(toplevel->server->focus_order.prev, &toplevel->focus_link);
}

void set_toplevel_urgent(struct wb_toplevel *toplevel, bool urgent) {
	if (toplevel == nullptr || toplevel->urgent == urgent)
		return;
	toplevel->urgent = urgent;
	wlr_log(WLR_INFO, "wb-urgent %s %s", urgent ? "on" : "off",
			view_app_id(toplevel) ? view_app_id(toplevel) : "");
	ipc_window_event(toplevel, "state");
	workspace_schedule_sync(toplevel->server);
}

void toplevel_request_activation(struct wb_toplevel *toplevel, bool from_user) {
	if (toplevel == nullptr || !toplevel->mapped)
		return;
	struct wb_server *server = toplevel->server;
	using A = wb_config::Activation;
	A mode = server->config != nullptr ? server->config->activation : A::Smart;
	/* While locked: marked (urgent, seen after unlock), not focused,
	 * raised or brought over (which would change what unlock focuses). */
	bool focus = from_user && !session_locked(server) && (mode == A::Always ||
			(mode == A::Smart && toplevel_on_current_desktop(toplevel) && !toplevel->minimized));
	struct wlr_surface *s = view_surface(toplevel);
	if (focus) {
		focus_toplevel(toplevel);
		/* Focused, unless something keeps the keyboard (a launcher's layer
		 * surface): then marked, not lost. */
		if (s == nullptr || server->seat->seat->keyboard_state.focused_surface == s)
			return;
	}
	if (s != nullptr && server->seat->seat->keyboard_state.focused_surface == s)
		return;  /* it has focus already */
	set_toplevel_urgent(toplevel, true);
}

void focus_toplevel(struct wb_toplevel *toplevel) {
	/* Note: this function only deals with keyboard focus (plus the stacking
	 * raise that conventionally accompanies it). */
	if (toplevel == nullptr)
		return;
	if (toplevel->kind == wb_view_kind::Xdg &&
			toplevel->xdg_toplevel->base->role != WLR_XDG_SURFACE_ROLE_TOPLEVEL)
		return;
	/* Never activate a surface that has not completed its initial commit:
	 * wlr_xdg_toplevel_set_activated() schedules a configure, which asserts on
	 * an uninitialized surface. Toplevels live in the focus order from creation
	 * (before they map), so cycling/refocus can reach one this early. (An X11
	 * window is ready once it has a surface.) */
	if (!view_ready(toplevel))
		return;
	/* A window with a modal dialog in front of it: the dialog gets focus. */
	if (struct wb_toplevel *modal = view_modal_child(toplevel)) {
		wlr_log(WLR_INFO, "wb-focus %s -> modal %s", view_app_id(toplevel),
				view_app_id(modal));
		/* The window comes up too (its dialogs with it), not just the
		 * dialog over whatever covers the window. */
		raise_toplevel(toplevel);
		toplevel = modal;
		if (!view_ready(toplevel))
			return;
	}

	/* Activating a minimized window (a taskbar, an activation request)
	 * brings it back, as in Openbox: focus on a hidden window is lost. */
	if (toplevel->mapped && toplevel->minimized)
		set_toplevel_minimized(toplevel, false);

	/* Focusing a window on another desktop (taskbar, activation request,
	 * Alt+Tab) goes to that desktop, as in Openbox. */
	if (toplevel->mapped && !toplevel_on_current_desktop(toplevel))
		show_desktop_of(toplevel);

	struct wlr_surface *surface = view_surface(toplevel);
	wlr_log(WLR_INFO, "%s: %s", _("Keyboard focus is now on surface"),
			view_app_id(toplevel)[0] ? view_app_id(toplevel) : "(unnamed)");

	struct wb_server *server = toplevel->server;
	if (server->seat->focused_layer != nullptr) {
		/* If a layer is focused, don't focus a toplevel. */
		return;
	}
	struct wlr_seat *seat = server->seat->seat;
	struct wlr_surface *prev_surface = seat->keyboard_state.focused_surface;
	/* Pinged (a click on it too): one that doesn't answer is marked not
	 * responding (its title says so). */
	if (!session_locked(server))
		toplevel_ping(toplevel);
	if (prev_surface == surface) {
		/* Already focused: still promote it in the focus order and raise it,
		 * so repeated focus requests keep the MRU/stacking invariants. */
		wl_list_remove(&toplevel->focus_link);
		wl_list_insert(&server->focus_order, &toplevel->focus_link);
		raise_toplevel(toplevel);
		return;
	}
	if (prev_surface != nullptr) {
		/*
		 * Deactivate the previously focused surface. This lets the client know
		 * it no longer has focus and the client will repaint accordingly, e.g.
		 * stop displaying a caret.
		 */
		if (struct wb_toplevel *prev =
				toplevel_from_surface(server, prev_surface))
			view_set_activated(prev, false);
	}
	/* Promote to the head of the focus order and raise to the top of the
	 * stacking order (focusing conventionally raises). */
	wl_list_remove(&toplevel->focus_link);
	wl_list_insert(&server->focus_order, &toplevel->focus_link);
	raise_toplevel(toplevel);
	update_fullscreen_layers(server);
	/* Activate the new surface */
	view_set_activated(toplevel, true);
	update_foreign_activation(server, toplevel);
	/*
	 * Tell the seat to have the keyboard enter this surface. wlroots will keep
	 * track of this and automatically send key events to the appropriate
	 * clients without additional work on your part.
	 */
	seat_focus_surface(server->seat.get(), surface);
	sync_frame_active(server);
	set_toplevel_urgent(toplevel, false);  /* attention given */
	end_show_desktop(server);
	if (toplevel->mapped)
		ipc_window_event(toplevel, "focus");
	ask_update(server);  /* (a fullscreen window focused, or no longer) */
}

/* ---- Virtual desktops ---- */

int desktop_count(struct wb_server *server) {
	return server->config ? server->config->desktops.number : 1;
}

bool toplevel_on_desktop(struct wb_toplevel *toplevel, wb::DesktopIndex desktop) {
	return toplevel->omnipresent || toplevel->desktop == desktop;
}

wb::DesktopIndex output_desktop(struct wb_server *server, struct wlr_output *output) {
	auto *o = output != nullptr ? static_cast<struct wb_output *>(output->data) : nullptr;
	return o != nullptr ? o->desktop : server->current_desktop;
}

/* Shown where it is: on the desktop its own monitor shows (with shared
 * desktops, the one every monitor shows). */
bool toplevel_on_current_desktop(struct wb_toplevel *toplevel) {
	return toplevel_on_desktop(toplevel,
			output_desktop(toplevel->server, get_active_output(toplevel)));
}

bool desktops_per_monitor(struct wb_server *server) {
	return server->config != nullptr && server->config->desktops.per_monitor;
}

struct wb_output *desktop_action_output(struct wb_server *server) {
	struct wlr_output *out = nullptr;
	struct wlr_surface *s = server->seat->seat->keyboard_state.focused_surface;
	if (struct wb_toplevel *t = s != nullptr ? toplevel_from_surface(server, s) : nullptr)
		out = get_active_output(t);
	if (out == nullptr)
		out = wlr_output_layout_output_at(server->output_layout, server->cursor->cursor->x,
				server->cursor->cursor->y);
	return out != nullptr ? static_cast<struct wb_output *>(out->data) : nullptr;
}

void desktop_action_state(struct wb_server *server, wb::DesktopIndex *current,
		wb::DesktopIndex *last) {
	struct wb_output *o = desktops_per_monitor(server) ? desktop_action_output(server) : nullptr;
	*current = o != nullptr ? o->desktop : server->current_desktop;
	*last = o != nullptr ? o->last_desktop : server->last_desktop;
}

/* Desktops per monitor: a window moved onto another monitor while in
 * sight (on the desktop its monitor showed) takes the desktop the new one
 * shows, so it stays in sight (dragged across, sent there). One that
 * wasn't (on another of its monitor's desktops), or whose monitor is gone
 * (unplugged), keeps its desktop's number: the monitor's desktops carry
 * over each to the same number, not all onto the one shown. One on all
 * desktops just notes where it is. */
static void follow_monitor_desktop(struct wb_toplevel *t) {
	if (!t->mapped || !desktops_per_monitor(t->server))
		return;
	struct wlr_output *out = get_active_output(t);
	if (out == nullptr)
		return;
	std::string name = out->name;
	if (t->going_home) {  /* back where it was: its desktop as it was */
		t->desktop_output = name;
		toplevel_update_visibility(t);
		return;
	}
	struct wb_output *was = nullptr, *o;
	wl_list_for_each(o, &t->server->outputs, link)
		if (o->wlr_output->enabled && t->desktop_output == o->wlr_output->name)
			was = o;
	bool in_sight = was != nullptr && was->desktop == t->desktop;
	if (!t->desktop_output.empty() && name != t->desktop_output && !t->omnipresent &&
			in_sight) {
		t->desktop = output_desktop(t->server, out);
		wlr_log(WLR_INFO, "wb-desktop %s follows %s to %d", view_app_id(t), out->name,
				t->desktop.number());
	}
	bool moved = !t->desktop_output.empty() && name != t->desktop_output;
	t->desktop_output = name;
	if (moved) {
		/* Its new monitor may show another desktop: in sight or not there. */
		bool was_active = first_toplevel(t->server) == t;
		toplevel_update_visibility(t);
		if (was_active && !toplevel_on_current_desktop(t))
			focus_current_desktop(t->server);
	}
}

void windows_return_home(struct wb_server *server) {
	struct wb_toplevel *t;
	wl_list_for_each(t, &server->toplevels, link) {
		if (t->home_output.empty() || t->scene_tree == nullptr)
			continue;
		struct wb_output *o, *home = nullptr;
		wl_list_for_each(o, &server->outputs, link)
			if (o->wlr_output->enabled && t->home_output == o->wlr_output->name &&
					wlr_output_layout_get(server->output_layout, o->wlr_output) != nullptr)
				home = o;
		if (home == nullptr)
			continue;
		struct wlr_box box;
		wlr_output_layout_get_box(server->output_layout, home->wlr_output, &box);
		/* Where it was on it, kept on it (the monitor may have come back
		 * at another size). */
		t->geometry.x = box.x + std::clamp(t->home_dx, 0, std::max(0, box.width - t->geometry.width));
		t->geometry.y = box.y + std::clamp(t->home_dy, 0, std::max(0, box.height - t->geometry.height));
		t->home_output.clear();
		t->going_home = true;
		position_toplevel(t);
		t->going_home = false;
		wlr_log(WLR_INFO, "wb-geom %s back on %s", view_app_id(t), home->wlr_output->name);
	}
}

void desktops_outputs_changed(struct wb_server *server) {
	if (!desktops_per_monitor(server))
		return;
	struct wb_toplevel *t;
	wl_list_for_each(t, &server->toplevels, link)
		follow_monitor_desktop(t);
	workspace_schedule_sync(server);
}

/* Shared desktops: every monitor shows the server's. */
static void sync_output_desktops(struct wb_server *server) {
	struct wb_output *o;
	wl_list_for_each(o, &server->outputs, link) {
		o->desktop = server->current_desktop;
		o->last_desktop = server->last_desktop;
	}
}

/* Windows on other desktops stay mapped (clients keep running and drawing)
 * but their scene nodes are disabled, so they are neither drawn nor hit by
 * the pointer, and the actions that check node.enabled skip them. */
void toplevel_update_visibility(struct wb_toplevel *toplevel);

static void update_desktop_visibility(struct wb_toplevel *toplevel) {
	xdg_session_toplevel_changed(toplevel);
	/* Minimized windows are hidden the same way (not moved off screen,
	 * where re-fitting them to a new panel or monitor brought them back). */
	if (toplevel->scene_tree != nullptr)
		wlr_scene_node_set_enabled(&toplevel->scene_tree->node,
				toplevel_on_current_desktop(toplevel) && !toplevel->minimized);
	idle_update_inhibited(toplevel->server);
}

void toplevel_update_visibility(struct wb_toplevel *toplevel) {
	update_desktop_visibility(toplevel);
}

/* Drop keyboard focus from windows (not from a focused layer surface such as
 * a launcher). */
static void clear_toplevel_focus(struct wb_server *server) {
	if (server->seat->focused_layer != nullptr)
		return;
	struct wlr_seat *seat = server->seat->seat;
	if (struct wb_toplevel *prev = toplevel_from_surface(server,
			seat->keyboard_state.focused_surface))
		view_set_activated(prev, false);
	seat_focus_surface(server->seat.get(), nullptr);
	update_foreign_activation(server, nullptr);
	sync_frame_active(server);
}

void focus_current_desktop(struct wb_server *server) {
	focus_current_desktop_on(server, nullptr);
}

/* The most recent window shown (on monitor `on` only, if given). */
void focus_current_desktop_on(struct wb_server *server, struct wb_output *on) {
	struct wb_toplevel *toplevel;
	wl_list_for_each(toplevel, &server->focus_order, focus_link) {
		if (toplevel->mapped && toplevel_on_current_desktop(toplevel) &&
				!toplevel->minimized &&
				(on == nullptr || get_active_output(toplevel) == on->wlr_output)) {
			focus_toplevel(toplevel);
			return;
		}
	}
	clear_toplevel_focus(server);
}

void wb_show_popup(struct wb_server *server, const std::string &text, int duration_ms) {
	if (server->desktop_popup == nullptr)
		server->desktop_popup = std::make_unique<wb::DesktopPopup>(server,
				wb_osd_style(server));
	server->desktop_popup->show(text, duration_ms);
}

wb::SwitcherStyle wb_osd_style(struct wb_server *server) {
	if (server->config == nullptr)
		return wb::switcher_style_from_theme(wb::default_theme());
	return wb::osd_style(server->config->theme, server->config->osd);
}

int wb_identify_outputs(struct wb_server *server, const std::string &only, int duration_ms) {
	/* The OSD's look, but always in the middle: it names the monitor. */
	wb::SwitcherStyle base = wb_osd_style(server);
	base.position = wb::OsdPosition::Center;
	base.item_text.font.weight = 700;
	server->identify_popups.clear();
	int shown = 0;
	struct wb_output *o;
	wl_list_for_each(o, &server->outputs, link) {
		struct wlr_output *wo = o->wlr_output;
		if (!wo->enabled || (!only.empty() && only != wo->name))
			continue;
		/* Big enough to read across the room: a twelfth of its height. */
		struct wlr_box box = {};
		wlr_output_layout_get_box(server->output_layout, wo, &box);
		wb::SwitcherStyle style = base;
		style.item_text.font.size_pt = std::clamp(box.height / 12, 36, 400);
		auto popup = std::make_unique<wb::DesktopPopup>(server, style);
		popup->show_on(wo, wo->name, duration_ms);
		server->identify_popups.push_back(std::move(popup));
		++shown;
	}
	wlr_log(WLR_INFO, "wb-identify %d", shown);
	return shown;
}

/* Show the desktop's name for a moment (Openbox's <popupTime>): on every
 * monitor (shared, as Openbox), or on the one switched (`on`). */
static void show_desktop_popup(struct wb_server *server, wb::DesktopIndex desktop,
		struct wb_output *on) {
	wb::DesktopConfig defaults;
	const wb::DesktopConfig &desktops =
			server->config != nullptr ? server->config->desktops : defaults;
	if (desktops.popup_time_ms <= 0)
		return;
	std::vector<struct wlr_output *> outputs;
	if (on != nullptr) {
		outputs.push_back(on->wlr_output);
	} else {
		struct wb_output *o;
		wl_list_for_each(o, &server->outputs, link)
			if (o->wlr_output->enabled)
				outputs.push_back(o->wlr_output);
	}
	if (server->desktop_popup == nullptr)
		server->desktop_popup = std::make_unique<wb::DesktopPopup>(server,
				wb_osd_style(server));
	server->desktop_popup->show_on_each(outputs, wb::desktop_name(desktops, desktop),
			desktops.popup_time_ms, wb::DesktopPopup::Pager{desktop, desktop_count(server)});
}

static void switch_desktop_on(struct wb_server *server, struct wb_output *on,
		wb::DesktopIndex desktop, bool refocus);

static void switch_desktop(struct wb_server *server, wb::DesktopIndex desktop, bool refocus) {
	switch_desktop_on(server, desktops_per_monitor(server) ? desktop_action_output(server)
			: nullptr, desktop, refocus);
}

/* Show `desktop`: on monitor `on` alone (desktops per monitor), or,
 * for none, on every monitor (shared). The server's current desktop is
 * the one switched (for what reads it: the pager, IPC, Lua). */
static void switch_desktop_on(struct wb_server *server, struct wb_output *on,
		wb::DesktopIndex desktop, bool refocus) {
	if (!desktop.below(desktop_count(server)))
		return;
	wb::DesktopIndex was = on != nullptr ? on->desktop : server->current_desktop;
	if (desktop != was) {
		server->last_desktop = was;
		server->current_desktop = desktop;
		if (on != nullptr) {
			on->last_desktop = on->desktop;
			on->desktop = desktop;
		} else {
			sync_output_desktops(server);
		}
		/* A window being dragged comes along (as in Openbox); a resize in
		 * progress ends. */
		if (struct wb_toplevel *grabbed = server->grabbed_toplevel) {
			if (server->cursor->cursor_mode == wb_cursor_mode::Move)
				grabbed->desktop = desktop;
			else
				reset_cursor_mode(server);
		}
		struct wb_toplevel *toplevel;
		wl_list_for_each(toplevel, &server->toplevels, link)
			update_desktop_visibility(toplevel);
		wlr_log(WLR_INFO, "wb-desktop %d", desktop.number());
		ipc_desktop_event(server);
		workspace_schedule_sync(server);
		show_desktop_popup(server, desktop, on);
	}
	if (refocus)
		focus_current_desktop_on(server, on);
	cursor_refresh_focus(server);
}

/* The window's desktop shown: on its own monitor (desktops per monitor). */
static void show_desktop_of(struct wb_toplevel *toplevel) {
	struct wb_server *server = toplevel->server;
	struct wlr_output *out = get_active_output(toplevel);
	switch_desktop_on(server, desktops_per_monitor(server) && out != nullptr
			? static_cast<struct wb_output *>(out->data) : nullptr, toplevel->desktop, false);
}

void wb_go_to_desktop(struct wb_server *server, wb::DesktopIndex desktop) {
	switch_desktop(server, desktop, true);
}

void wb_go_to_desktop_on(struct wb_server *server, struct wb_output *output,
		wb::DesktopIndex desktop) {
	switch_desktop_on(server, desktops_per_monitor(server) ? output : nullptr, desktop, true);
}

void wb_go_to_desktop_everywhere(struct wb_server *server, wb::DesktopIndex desktop) {
	if (!desktops_per_monitor(server)) {
		switch_desktop_on(server, nullptr, desktop, true);
		return;
	}
	struct wb_output *o;
	wl_list_for_each(o, &server->outputs, link)
		if (o->wlr_output->enabled)
			switch_desktop_on(server, o, desktop, false);
	focus_current_desktop(server);
	cursor_refresh_focus(server);
}

void wb_send_to_desktop(struct wb_toplevel *toplevel, wb::DesktopIndex desktop, bool follow) {
	struct wb_server *server = toplevel->server;
	if (!desktop.below(desktop_count(server)))
		return;
	bool was_active = first_toplevel(server) == toplevel;
	toplevel->omnipresent = false;
	toplevel->desktop = desktop;
	update_desktop_visibility(toplevel);
	update_toplevel_decoration(toplevel);  /* the D button's look */
	script_request_layout(server);
	wlr_log(WLR_INFO, "wb-desktop send %s to %d", view_app_id(toplevel),
			desktop.number());
	if (follow) {
		show_desktop_of(toplevel);
		focus_toplevel(toplevel);
	} else if (was_active && !toplevel_on_current_desktop(toplevel)) {
		focus_current_desktop(server);
	}
	cursor_refresh_focus(server);
}

void wb_toggle_omnipresent(struct wb_toplevel *toplevel) {
	/* Either way the window stays on the desktop being shown. */
	if (toplevel->omnipresent) {
		toplevel->omnipresent = false;
		toplevel->desktop = output_desktop(toplevel->server, get_active_output(toplevel));
	} else {
		toplevel->omnipresent = true;
	}
	update_desktop_visibility(toplevel);
	update_toplevel_decoration(toplevel);  /* the D button's look */
	wlr_log(WLR_INFO, "wb-desktop omnipresent %s %s", view_app_id(toplevel),
			toplevel->omnipresent ? "on" : "off");
}

/* rc.xml's number when the count was first changed at runtime, and the
 * count now (see wb_reconfigure). */
static void remember_runtime_desktops(struct wb_server *server, int count) {
	if (server->runtime_desktops == 0)
		server->runtime_desktops_from = server->config->desktops.number;
	server->runtime_desktops = count;
}

/* The desktop "current" means for adding and removing one: with desktops
 * per monitor, the focused window's monitor's. */
static int current_desktop_index(struct wb_server *server) {
	wb::DesktopIndex current, last;
	desktop_action_state(server, &current, &last);
	return current.index;
}

/* Desktops per monitor, one added or removed: what each monitor shows (and
 * showed last) renumbered, as its windows are. */
template <typename Renumber>
static void renumber_output_desktops(struct wb_server *server, Renumber renumber) {
	if (!desktops_per_monitor(server))
		return;
	renumber(server->current_desktop.index);
	struct wb_output *o;
	wl_list_for_each(o, &server->outputs, link) {
		renumber(o->desktop.index);
		renumber(o->last_desktop.index);
	}
}

void add_desktop(struct wb_server *server, bool after_current) {
	if (server->config == nullptr || server->config->desktops.number >= wb::kMaxDesktops)
		return;
	/* (positions: the desktops from `at` on move one up) */
	int at = after_current ? current_desktop_index(server) + 1 : server->config->desktops.number;
	auto renumber = [at](int &index) {
		if (index >= at)
			++index;
	};
	struct wb_toplevel *t;
	wl_list_for_each(t, &server->toplevels, link)
		renumber(t->desktop.index);
	renumber(server->last_desktop.index);
	renumber_output_desktops(server, renumber);
	/* The names move with their desktops: the new one has none. */
	auto &names = server->config->desktops.names;
	if (static_cast<int>(names.size()) > at)
		names.insert(names.begin() + at, std::string());
	remember_runtime_desktops(server, server->config->desktops.number + 1);
	++server->config->desktops.number;
	wlr_log(WLR_INFO, "wb-desktop add %d (of %d)", wb::DesktopIndex{at}.number(),
			server->config->desktops.number);
	desktops_reconfigured(server);
	workspace_schedule_sync(server);
	ipc_desktop_event(server);
}

void remove_desktop(struct wb_server *server, bool current) {
	if (server->config == nullptr || server->config->desktops.number <= 1)
		return;
	/* (positions: the desktops after `gone` move one down) */
	int gone = current ? current_desktop_index(server) : server->config->desktops.number - 1;
	/* Its windows to the one before it (the first's to the next, which
	 * then becomes the first). */
	int to = gone > 0 ? gone - 1 : 0;
	auto renumber = [gone, to](int &index) {
		if (index == gone)
			index = to;
		else if (index > gone)
			--index;
	};
	struct wb_toplevel *t;
	wl_list_for_each(t, &server->toplevels, link)
		renumber(t->desktop.index);
	/* (its monitors show the desktop its windows went to) */
	renumber_output_desktops(server, renumber);
	if (server->last_desktop.index > gone)
		--server->last_desktop.index;
	/* Its name goes with it; the others stay with their desktops. */
	auto &names = server->config->desktops.names;
	if (static_cast<int>(names.size()) > gone)
		names.erase(names.begin() + gone);
	wb::DesktopIndex shown = server->current_desktop;
	if (!desktops_per_monitor(server))
		renumber(shown.index);
	remember_runtime_desktops(server, server->config->desktops.number - 1);
	--server->config->desktops.number;
	wlr_log(WLR_INFO, "wb-desktop remove %d (of %d)", wb::DesktopIndex{gone}.number(),
			server->config->desktops.number + 1);
	if (shown != server->current_desktop) {
		switch_desktop(server, shown, true);
	} else {
		wl_list_for_each(t, &server->toplevels, link)
			update_desktop_visibility(t);
		/* (nothing was focused on it, maybe: a window shown there now is) */
		if (desktops_per_monitor(server) && current)
			focus_current_desktop_on(server, desktop_action_output(server));
	}
	desktops_reconfigured(server);
	workspace_schedule_sync(server);
	ipc_desktop_event(server);
}

void desktops_reconfigured(struct wb_server *server) {
	int count = desktop_count(server);
	const wb::DesktopIndex last{count - 1};
	struct wb_toplevel *toplevel;
	wl_list_for_each(toplevel, &server->toplevels, link) {
		if (toplevel->desktop > last)
			toplevel->desktop = last;
	}
	if (server->last_desktop > last)
		server->last_desktop = last;
	if (desktops_per_monitor(server)) {
		struct wb_output *o;
		wl_list_for_each(o, &server->outputs, link) {
			o->desktop = std::min(o->desktop, last);
			o->last_desktop = std::min(o->last_desktop, last);
		}
	} else {
		sync_output_desktops(server);
	}
	if (server->current_desktop > last) {
		switch_desktop(server, last, true);
	} else {
		wl_list_for_each(toplevel, &server->toplevels, link)
			update_desktop_visibility(toplevel);
	}
}

struct wlr_output *get_active_output(struct wb_toplevel *toplevel) {
	double closest_x, closest_y;
	struct wlr_output *output = nullptr;
	wlr_output_layout_closest_point(toplevel->server->output_layout, output,
			toplevel->geometry.x + toplevel->geometry.width / 2,
			toplevel->geometry.y + toplevel->geometry.height / 2,
			&closest_x, &closest_y);
	return wlr_output_layout_output_at(toplevel->server->output_layout, closest_x, closest_y);
}

/* A window rule's <monitor>: a number (1, the leftmost), a name, "mouse"
 * (the pointer's), "active" (the focused window's), "primary" (the first);
 * nullptr when there's no such one. */
struct wlr_output *rule_output(struct wb_server *server, const std::string &spec) {
	if (spec == "mouse")
		return wlr_output_layout_output_at(server->output_layout, server->cursor->cursor->x,
				server->cursor->cursor->y);
	if (spec == "active") {
		struct wlr_surface *s = server->seat->seat->keyboard_state.focused_surface;
		struct wb_toplevel *t = s != nullptr ? toplevel_from_surface(server, s) : nullptr;
		if (t != nullptr)
			return get_active_output(t);
		return wlr_output_layout_output_at(server->output_layout, server->cursor->cursor->x,
				server->cursor->cursor->y);
	}
	/* A name, or a number counted by where they are (not the order they
	 * came in: that changes with a replug). */
	std::vector<wb::MonitorPlace> places;
	std::vector<struct wlr_output *> outs;
	struct wb_output *o;
	wl_list_for_each(o, &server->outputs, link)
		if (o->wlr_output->enabled) {
			struct wlr_box b;
			wlr_output_layout_get_box(server->output_layout, o->wlr_output, &b);
			places.push_back({o->wlr_output->name, b.x, b.y});
			outs.push_back(o->wlr_output);
		}
	std::optional<size_t> i = wb::rule_monitor(places, spec);
	return i ? outs[*i] : nullptr;
}

int output_number(struct wb_server *server, struct wlr_output *output) {
	int n = 1;
	while (struct wlr_output *o = rule_output(server, std::to_string(n))) {
		if (o == output)
			return n;
		++n;
	}
	return 0;
}

/* Focus the most-recently-focused mapped toplevel other than `except`, e.g.
 * after the active window is unmapped or minimised. Walks the MRU focus order. */
static void focus_next_after(struct wb_server *server, struct wb_toplevel *except) {
	struct wb_toplevel *toplevel;
	wl_list_for_each(toplevel, &server->focus_order, focus_link) {
		if (toplevel == except)
			continue;
		if (toplevel->mapped && !toplevel->minimized &&
				toplevel_on_current_desktop(toplevel)) {
			focus_toplevel(toplevel);
			return;
		}
	}
	/* Nothing to focus: not even the window that is going away. */
	clear_toplevel_focus(server);
}

/* The usable area (output minus panel reservations) of the output the
 * toplevel is on, in layout coordinates. wb_output::usable_area is
 * output-local, so it is shifted by the output's position in the layout. */
static struct wlr_box get_usable_area(struct wb_toplevel *toplevel) {
	return output_usable_area(toplevel->server, get_active_output(toplevel));
}

struct wlr_box output_usable_area(struct wb_server *server, struct wlr_output *output) {
	struct wlr_box usable_area = {};
	if (output == nullptr)
		return usable_area;
	struct wlr_box box;
	wlr_output_layout_get_box(server->output_layout, output, &box);
	struct wb_output *wb_output = static_cast<struct wb_output *>(output->data);
	if (wb_output != nullptr && wb_output->usable_area.width > 0 &&
			wb_output->usable_area.height > 0) {
		/* Area left after subtracting layer-shell exclusive zones. */
		usable_area = wb_output->usable_area;
		usable_area.x += box.x;
		usable_area.y += box.y;
	} else {
		usable_area = box;
	}
	return usable_area;
}

/* Re-apply geometry to managed toplevels after the output configuration
 * changes (mode, scale, transform, or panel reservation). Maximized and
 * fullscreen windows are resized to match, and floating windows are clamped
 * so they remain reachable. */
void arrange_toplevels(struct wb_server *server) {
	/* Over a copy: re-fitting may restack windows, which reorders the list
	 * (walking it while it changed looped forever with two maximized
	 * windows). */
	std::vector<struct wb_toplevel *> toplevels;
	struct wb_toplevel *each;
	wl_list_for_each(each, &server->toplevels, link)
		toplevels.push_back(each);
	for (struct wb_toplevel *toplevel : toplevels) {
		if (toplevel->scene_tree == nullptr || !view_ready(toplevel))
			continue;
		/* Its monitor gone: remembered, to go back to when it returns. */
		if (toplevel->home_output.empty() && !toplevel->on_output.empty() &&
				wlr_output_layout_output_at(server->output_layout,
						toplevel->geometry.x + toplevel->geometry.width / 2.0,
						toplevel->geometry.y + toplevel->geometry.height / 2.0) == nullptr) {
			toplevel->home_output = toplevel->on_output;
			toplevel->home_dx = toplevel->on_dx;
			toplevel->home_dy = toplevel->on_dy;
		}

		if (toplevel->fullscreen) {
			struct wlr_output *output = get_active_output(toplevel);
			if (output == nullptr)
				continue;
			struct wlr_box box;
			wlr_output_layout_get_box(server->output_layout, output, &box);
			if (wlr_box_empty(&box))
				continue;
			toplevel->geometry = box;
			view_set_size(toplevel, box.width, box.height);
			position_toplevel(toplevel);
			continue;
		}

		if (toplevel->tiled || toplevel->max_horz || toplevel->max_vert) {
			/* Panels or the monitor changed (what it goes back to stays). */
			refit_toplevel(toplevel);
			continue;
		}

		struct wlr_box usable = get_usable_area(toplevel);
		if (usable.width <= 0 || usable.height <= 0)
			continue;

		/* Its middle on no monitor (the one it was on unplugged or switched
		 * off): all of it onto the one it's now nearest. */
		if (wlr_output_layout_output_at(server->output_layout,
				toplevel->geometry.x + toplevel->geometry.width / 2.0,
				toplevel->geometry.y + toplevel->geometry.height / 2.0) == nullptr) {
			toplevel->geometry.x = std::max(usable.x, std::min(toplevel->geometry.x,
					usable.x + usable.width - toplevel->geometry.width));
			toplevel->geometry.y = std::max(usable.y, std::min(toplevel->geometry.y,
					usable.y + usable.height - toplevel->geometry.height));
		}
		/* Keep floating windows reachable after a resolution/scale change. */
		int max_x = usable.x + usable.width - 1;
		int max_y = usable.y + usable.height - 1;
		if (toplevel->geometry.x > max_x)
			toplevel->geometry.x = max_x;
		if (toplevel->geometry.y > max_y)
			toplevel->geometry.y = max_y;
		if (toplevel->geometry.x < usable.x)
			toplevel->geometry.x = usable.x;
		if (toplevel->geometry.y < usable.y)
			toplevel->geometry.y = usable.y;
		/* Then keep the whole frame (including a server-side titlebar) out
		 * of panel-reserved edges. */
		struct wlr_box before = toplevel->geometry;
		constrain_toplevel_to_usable_area(toplevel);
		position_toplevel(toplevel);
		if (memcmp(&before, &toplevel->geometry, sizeof(before)) != 0)
			log_geometry(toplevel, "reflow");
	}
	script_request_layout(server);  /* the usable area changed */
}

/* Clamp a toplevel's position so it does not cover layer-shell reserved areas
 * (e.g. a panel like Waybar). Only edges that actually have a reservation
 * constrain the window, so it can still be dragged off-screen on free edges. */
void constrain_toplevel_to_usable_area(struct wb_toplevel *toplevel) {
	struct wlr_output *output = get_active_output(toplevel);
	if (output == nullptr || output->data == nullptr)
		return;
	struct wb_output *wb_output = static_cast<struct wb_output *>(output->data);
	struct wlr_box usable = wb_output->usable_area;
	if (usable.width <= 0 || usable.height <= 0)
		return;

	struct wlr_box output_box;
	wlr_output_layout_get_box(toplevel->server->output_layout, output,
			&output_box);
	if (wlr_box_empty(&output_box))
		return;

	/* usable_area is output-local; shift it into layout coordinates so it shares
	 * a space with the toplevel geometry and the output box. Constrain the whole
	 * frame (client expanded by the decoration insets), so a server-side
	 * titlebar can't be pushed off-screen above the usable area; then derive the
	 * client position back from the constrained frame. */
	wb::FrameInsets in = toplevel_insets(toplevel);
	wb::Rect box{toplevel->geometry.x - in.left, toplevel->geometry.y - in.top,
			toplevel->geometry.width + in.left + in.right,
			toplevel->geometry.height + in.top + in.bottom};
	wb::Rect outer{output_box.x, output_box.y, output_box.width,
			output_box.height};
	wb::Rect usable_layout{output_box.x + usable.x, output_box.y + usable.y,
			usable.width, usable.height};

	wb::Rect constrained = wb::constrain_to_usable(box, outer, usable_layout);
	toplevel->geometry.x = constrained.x + in.left;
	toplevel->geometry.y = constrained.y + in.top;
}

/* Clamp a freshly-placed window so its *entire frame* (client plus the
 * decoration insets) lies within `area` (a layout-coordinate rectangle, e.g.
 * the usable area minus margins). Unlike constrain_toplevel_to_usable_area
 * (which only reserves panel edges and lets a window be dragged partly
 * off-screen), this keeps every border on-screen at map time, so a server-side
 * frame's left border and titlebar are never clipped or pushed under a panel.
 * Top-left takes priority when the frame is larger than the area. */
static void clamp_frame_into_area(struct wb_toplevel *toplevel,
		const wb::Rect &area) {
	wb::FrameInsets in = toplevel_insets(toplevel);
	int fw = toplevel->geometry.width + in.left + in.right;
	int fh = toplevel->geometry.height + in.top + in.bottom;
	int fx = toplevel->geometry.x - in.left;
	int fy = toplevel->geometry.y - in.top;

	if (fx + fw > area.x + area.width)
		fx = area.x + area.width - fw;
	if (fy + fh > area.y + area.height)
		fy = area.y + area.height - fh;
	if (fx < area.x)
		fx = area.x;
	if (fy < area.y)
		fy = area.y;

	toplevel->geometry.x = fx + in.left;
	toplevel->geometry.y = fy + in.top;
}

void map_toplevel(struct wb_toplevel *toplevel) {
	toplevel->mapped = true;
	toplevel->minimized = false;

	struct wb_config *config = toplevel->server->config;
	/* A dialog opens over the window it belongs to, on that window's
	 * desktop (as in Openbox). */
	struct wb_toplevel *parent = view_parent(toplevel);
	if (parent != nullptr && !parent->mapped)
		parent = nullptr;
	if (parent != nullptr) {
		toplevel->geometry = parent->geometry;  /* so the usable area is its output's */
	} else if (toplevel->kind == wb_view_kind::Xdg) {
		/* Wayland windows have no position of their own yet: open them on the
		 * monitor with the pointer, as Openbox does. (X11 windows start from
		 * the position they asked for.) */
		toplevel->geometry = {
			static_cast<int>(toplevel->server->cursor->cursor->x),
			static_cast<int>(toplevel->server->cursor->cursor->y), 0, 0};
	}
	struct wlr_box usable_area = get_usable_area(toplevel);
	struct wlr_box geo_box = view_geometry(toplevel);

	/* Placement region: the usable area inset by the configured margins. */
	wb::Rect area{usable_area.x, usable_area.y, usable_area.width,
			usable_area.height};
	if (config)
		area = wb::apply_strut(area, wb::Strut{config->margins.left,
				config->margins.top, config->margins.right,
				config->margins.bottom});

	/* Per-application rules can override position/size and request initial
	 * window states. Resolve the rule before placing, so the placement policy
	 * (e.g. Smart overlap avoidance) works with the rule's size, as Openbox
	 * does, rather than the client's natural size. */
	const wb::AppRule *rule = nullptr;
	if (config) {
		rule = wb::match_app_rule(config->app_rules, view_app_id(toplevel),
				view_title(toplevel), toplevel->tag);
	}
	/* A script's rules (wb.policy "rules"), key by key over rc.xml's. */
	ScriptWindow info;
	info.app_id = view_app_id(toplevel) ? view_app_id(toplevel) : "";
	info.title = view_title(toplevel) ? view_title(toplevel) : "";
	info.tag = toplevel->tag;
	info.width = geo_box.width;
	info.height = geo_box.height;
	info.dialog = parent != nullptr;
	info.xwayland = toplevel->kind == wb_view_kind::Xwayland;
	wb::AppRule scripted;
	wb::AppRule merged;
	if (script_rules(toplevel->server, info, &scripted)) {
		merged = rule != nullptr ? *rule : wb::AppRule{};
		auto over = [](auto &to, const auto &from) {
			if (from)
				to = from;
		};
		over(merged.maximized, scripted.maximized);
		over(merged.fullscreen, scripted.fullscreen);
		over(merged.iconic, scripted.iconic);
		over(merged.focus, scripted.focus);
		over(merged.decor, scripted.decor);
		over(merged.desktop, scripted.desktop);
		over(merged.x, scripted.x);
		over(merged.y, scripted.y);
		over(merged.width, scripted.width);
		over(merged.height, scripted.height);
		rule = &merged;
	}

	/* A rule's monitor: placed in its usable area (the one with the pointer
	 * otherwise, as above). */
	if (rule != nullptr && !rule->monitor.empty()) {
		if (struct wlr_output *out = rule_output(toplevel->server, rule->monitor)) {
			struct wlr_box u = output_usable_area(toplevel->server, out);
			area = wb::Rect{u.x, u.y, u.width, u.height};
			if (config)
				area = wb::apply_strut(area, wb::Strut{config->margins.left,
						config->margins.top, config->margins.right,
						config->margins.bottom});
		}
	}

	/* New windows open on the desktop being shown, unless a rule says
	 * otherwise. */
	struct wb_server *server = toplevel->server;
	toplevel->desktop = parent ? parent->desktop : server->current_desktop;
	toplevel->omnipresent = parent ? parent->omnipresent : false;
	/* Agent UI: a UI provider's window while it has a request open
	 * (doc/agent-tools.md): beside the focused window, never focused. Or
	 * a window attached to one before it mapped, as the portal's file
	 * chooser is to Waybox's card for a pick (xdg-foreign: only a client
	 * given the card's handle can): treated the same. */
	double agent_ui_pause = 0;
	if (parent != nullptr && parent->agent_ui) {
		toplevel->agent_ui = true;
		agent_ui_pause = parent->agent_ui_pause_ms;
	} else {
		toplevel->agent_ui = agent_compositor_ui_window(server, toplevel, &agent_ui_pause);
	}
	toplevel->agent_ui_pause_ms = agent_ui_pause;
	struct wb_toplevel *had_focus = nullptr;
	if (toplevel->agent_ui) {
		struct wlr_surface *focused = server->seat->seat->keyboard_state.focused_surface;
		struct wb_toplevel *o;
		wl_list_for_each(o, &server->toplevels, link)
			if (o != toplevel && o->mapped && focused != nullptr && view_surface(o) == focused)
				had_focus = o;
	}
	/* Session restore: back where it was, under the rules (an app rule
	 * still wins). Its desktop too when it's recovering, not when it's
	 * simply launched again. */
	std::optional<wb::SavedWindow> restore = std::move(toplevel->session_restore);
	toplevel->session_restore.reset();
	if (parent != nullptr)
		restore.reset();
	if (restore && toplevel->session_restore_desktop && !(rule != nullptr && rule->desktop)) {
		toplevel->omnipresent = restore->omnipresent;
		toplevel->desktop = std::min(restore->desktop, wb::DesktopIndex{desktop_count(server) - 1});
	}
	if (rule != nullptr && rule->desktop) {
		if (*rule->desktop == wb::AppRule::kAllDesktops)
			toplevel->omnipresent = true;
		else
			toplevel->desktop = std::min(*rule->desktop, wb::DesktopIndex{desktop_count(server) - 1});
	}
	update_desktop_visibility(toplevel);

	int width = geo_box.width;
	int height = geo_box.height;
	if (restore) {
		width = restore->width;
		height = restore->height;
	}
	if (rule != nullptr && rule->width)
		width = *rule->width;
	if (rule != nullptr && rule->height)
		height = *rule->height;
	width = MIN(width, area.width);
	height = MIN(height, area.height);

	/* Agent UI's ring is outside the window: room for it on screen. */
	if (toplevel->agent_ui)
		area = wb::apply_strut(area, wb::Strut{5, 5, 5, 5});

	/* Gather the other mapped windows so Smart placement can avoid them. */
	std::vector<wb::Rect> others;
	struct wb_toplevel *other;
	wl_list_for_each(other, &toplevel->server->toplevels, link) {
		if (other == toplevel || !other->mapped ||
				!(toplevel->omnipresent ||
				  toplevel_on_desktop(other, toplevel->desktop)))
			continue;
		others.push_back(wb::Rect{other->geometry.x, other->geometry.y,
				other->geometry.width, other->geometry.height});
	}

	wb::PlacementPolicy policy =
			config ? config->placement_policy : wb::PlacementPolicy::Smart;
	wb::Rect placed;
	std::optional<wb::Rect> restored;
	if (restore && !(rule != nullptr && (rule->x || rule->y || !rule->x_spec.empty() ||
			!rule->y_spec.empty() || !rule->monitor.empty())))
		restored = wb::restored_rect(*restore, xdg_session_outputs(server));
	if (restored) {
		placed = {restored->x, restored->y, width, height};
	} else if (toplevel->agent_ui && parent == nullptr) {
		std::optional<wb::Rect> beside;
		if (had_focus != nullptr && had_focus != toplevel)
			beside = wb::Rect{had_focus->geometry.x, had_focus->geometry.y,
					had_focus->geometry.width, had_focus->geometry.height};
		placed = wb::place_beside(area, beside, width, height);
	} else if (parent != nullptr) {
		placed = wb::place_center(wb::Rect{parent->geometry.x,
				parent->geometry.y, parent->geometry.width,
				parent->geometry.height}, width, height);
	} else switch (policy) {
	case wb::PlacementPolicy::Center:
		placed = wb::place_center(area, width, height);
		break;
	case wb::PlacementPolicy::UnderMouse:
		placed = wb::place_under_mouse(area, width, height,
				static_cast<int>(toplevel->server->cursor->cursor->x),
				static_cast<int>(toplevel->server->cursor->cursor->y));
		break;
	case wb::PlacementPolicy::Smart:
	default:
		placed = wb::place_smart(area, width, height, others);
		break;
	}

	/* Position overrides are relative to the placement area; Openbox's
	 * other forms ("center", "50%", "-10") resolved in it. */
	if (rule != nullptr) {
		if (rule->x)
			placed.x = area.x + *rule->x;
		else if (auto x = wb::resolve_position(rule->x_spec, area.x, area.width, placed.width))
			placed.x = *x;
		if (rule->y)
			placed.y = area.y + *rule->y;
		else if (auto y = wb::resolve_position(rule->y_spec, area.y, area.height, placed.height))
			placed.y = *y;
	}
	/* A script's placement (wb.policy "place") has the last word. */
	if (auto p = script_place(toplevel->server, info, area, placed))
		placed = *p;

	toplevel->geometry = {placed.x, placed.y, placed.width, placed.height};
	/* Desktops per monitor: on the desktop its monitor shows (unless its
	 * parent, a rule or session restore said which). */
	if (desktops_per_monitor(server)) {
		struct wlr_output *out = get_active_output(toplevel);
		if (parent == nullptr && !(rule != nullptr && rule->desktop) &&
				!(restore && toplevel->session_restore_desktop))
			toplevel->desktop = output_desktop(server, out);
		toplevel->desktop_output = out != nullptr ? out->name : "";
		update_desktop_visibility(toplevel);
	}

	view_set_size(toplevel, toplevel->geometry.width, toplevel->geometry.height);

	/* Create the taskbar handle before focusing, so focus_toplevel() can mark
	 * it activated. */
	create_foreign_handle(toplevel);

	/* A window opening on another desktop waits there unfocused. */
	bool do_focus = !(rule && rule->focus.has_value() && !*rule->focus) &&
			toplevel_on_current_desktop(toplevel) && !toplevel->agent_ui;
	if (toplevel->agent_ui) {
		toplevel->agent_ui_from_ms = wb::ask_now_ms() + agent_ui_pause;
		wlr_log(WLR_INFO, "wb-agent-ui window %s (not focused, input after %.0f ms)",
				view_app_id(toplevel) ? view_app_id(toplevel) : "", agent_ui_pause);
	}
	if (do_focus)
		focus_toplevel(toplevel);

	/* Sync the server-side frame (no-op unless SSD is negotiated for it). */
	update_toplevel_decoration(toplevel);

	/* Now that the frame (and thus the insets) exist, pull the whole frame
	 * inside the placement area so a server-side titlebar/border is never
	 * clipped off-screen or placed under a panel's reserved zone. Log the
	 * final, on-screen position as "mapped" so restore geometry matches it. */
	if (!toplevel_drag_place(toplevel)) {  /* torn off: at the pointer */
		clamp_frame_into_area(toplevel, area);
		position_toplevel(toplevel);
	}
	/* X11 windows track their own position: tell them where they ended up. */
	if (toplevel->kind == wb_view_kind::Xwayland)
		view_set_size(toplevel, toplevel->geometry.width,
				toplevel->geometry.height);
	log_geometry(toplevel, "mapped");
	update_agent_ui_ring(toplevel);
	ipc_window_event(toplevel, "new");
	/* It took the keyboard before it counted as shown: say so now. */
	if (do_focus)
		ipc_window_event(toplevel, "focus");
	if (toplevel->foreign_toplevel_handle != nullptr)
		wlr_log(WLR_INFO, "wb-toplevel %s id %s", view_app_id(toplevel),
				toplevel->foreign_toplevel_handle->identifier);

	/* A client that asked for fullscreen before mapping (foot -F, video
	 * players, games) was just placed like any window: apply fullscreen
	 * again, on the monitor it was placed on, with that placement as the
	 * size to return to. */
	struct wlr_output *asked_on = toplevel->kind == wb_view_kind::Xdg &&
			toplevel->xdg_toplevel != nullptr
			? toplevel->xdg_toplevel->requested.fullscreen_output : nullptr;
	if (toplevel->fullscreen) {
		toplevel->fullscreen = false;
		set_toplevel_fullscreen(toplevel, true, asked_on);
	}
	/* Asked before the first commit (a game, a video player, a browser
	 * starting maximized): those requests were ignored then (wlroots can't
	 * take them yet), and clients don't ask again. */
	if (toplevel->kind == wb_view_kind::Xdg && toplevel->xdg_toplevel != nullptr) {
		if (toplevel->xdg_toplevel->requested.fullscreen && !toplevel->fullscreen)
			set_toplevel_fullscreen(toplevel, true, asked_on);
		else if (toplevel->xdg_toplevel->requested.maximized &&
				!(toplevel->max_horz && toplevel->max_vert))
			set_toplevel_maximized(toplevel, wb::MaxAxes::both());
	}

	/* A restored window's state, as it was (an app rule's, below, wins). */
	if (restore && toplevel->kind == wb_view_kind::Xdg) {
		if (restore->fullscreen && !toplevel->fullscreen)
			set_toplevel_fullscreen(toplevel, true);
		else if (restore->maximized && !(toplevel->max_horz && toplevel->max_vert))
			set_toplevel_maximized(toplevel, wb::MaxAxes::both());
	}

	/* Apply requested initial states after the base mapping. */
	if (rule != nullptr) {
		if (rule->decor.has_value()) {
			toplevel->decorations = *rule->decor ? wb::DecorMode::Full
					: wb::DecorMode::None;
			apply_toplevel_decoration(toplevel);   /* wlr protocol mode */
			update_toplevel_decoration(toplevel);  /* build/destroy our frame */
		}
		if (rule->layer.has_value())
			set_toplevel_layer(toplevel, *rule->layer);
		if (rule->maximized.value_or(false))
			set_toplevel_maximized(toplevel, wb::MaxAxes::both());
		if (rule->fullscreen.value_or(false))
			set_toplevel_fullscreen(toplevel, true);
		if (rule->iconic.value_or(false))
			set_toplevel_minimized(toplevel, true);
	}
}

static void xdg_toplevel_map(struct wb_toplevel *toplevel, void *data) {
	/* Called when the surface is mapped, or ready to display on-screen. */
	if (toplevel->xdg_toplevel->base->role != WLR_XDG_SURFACE_ROLE_TOPLEVEL)
		return;
	map_toplevel(toplevel);
}

/* `toplevel` is about to unmap or be destroyed: its row leaves the Alt+Tab
 * switcher (which goes on, or is cancelled with none left), so the OSD
 * never dereferences a freed toplevel. */
static void cancel_switcher_for(struct wb_toplevel *toplevel) {
	/* Its row goes; the switcher stays (a window closed from it). */
	wb_switcher_forget(toplevel->server, toplevel);
	/* A question about it ("isn't responding") goes with it. */
	wb_confirm_forget(toplevel->server, toplevel);
}

static void xdg_toplevel_unmap(struct wb_toplevel *toplevel, void *data) {
	xdg_session_toplevel_unmapped(toplevel);  /* its last state, while it's there */
	/* Called when the surface is unmapped, and should no longer be shown. */
	if (toplevel->xdg_toplevel->base->role != WLR_XDG_SURFACE_ROLE_TOPLEVEL)
		return;
	unmap_toplevel(toplevel);
	/* Its frame goes too (it's beside the client's surface in the scene, not
	 * in it): made again as it maps. */
	toplevel->frame.reset();
	if (toplevel->server->frame_pressed == toplevel)
		toplevel->server->frame_pressed = nullptr;
}

void unmap_toplevel(struct wb_toplevel *toplevel) {
	toplevel_drag_unmapped(toplevel);
	if (toplevel->mapped)
		ipc_window_event(toplevel, "close");
	toplevel->mapped = false;
	if (toplevel->server->grabbed_toplevel == toplevel)
		reset_cursor_mode(toplevel->server);  /* only a drag of this window */
	destroy_foreign_handle(toplevel);
	cancel_switcher_for(toplevel);
	/* Its states end with it (xdg-shell says so): mapped again, it's a new
	 * window's place and size. (An X11 one's maximized is an X property,
	 * which stays: x11_map maximizes it again.) */
	toplevel->max_horz = toplevel->max_vert = false;
	toplevel->fullscreen = false;
	toplevel->tiled = false;
	toplevel->drawn_width = toplevel->drawn_height = 0;
	toplevel->tile_zone = wb::TileZone::None;
	if (toplevel->shaded) {
		toplevel->shaded = false;
		if (toplevel->surface_tree != nullptr)
			wlr_scene_node_set_enabled(&toplevel->surface_tree->node, true);
	}

	/* Focus the next most-recently-used toplevel, if any. */
	focus_next_after(toplevel->server, toplevel);
	ask_update(toplevel->server);  /* (none left to focus: not busy) */
}

static void xdg_toplevel_commit(struct wb_toplevel *toplevel, void *data) {
	struct wlr_xdg_surface *base = toplevel->xdg_toplevel->base;

	/* Which outputs the window is on (wl_surface.enter/leave, its scale)
	 * is the scene's to say, as it moves. Before it's shown, the scene
	 * doesn't know: the scale of the output it'll likely open on, so the
	 * first frame is drawn at the right scale. */
	if (base->initial_commit) {
		struct wlr_output *output = get_active_output(toplevel);
		if (output != nullptr) {
			wlr_fractional_scale_v1_notify_scale(base->surface, output->scale);
			wlr_surface_set_preferred_buffer_scale(base->surface,
					static_cast<int32_t>(ceil(output->scale)));
		}
	}
	if (base->initial_commit) {
		/* Being restored: told so, then configured at its old size. */
		xdg_session_initial_configure(toplevel);
		if (toplevel->session_restore)
			wlr_xdg_toplevel_set_size(toplevel->xdg_toplevel,
					toplevel->session_restore->width, toplevel->session_restore->height);
		else
			wlr_xdg_toplevel_set_size(toplevel->xdg_toplevel, 0, 0);
		/* Hidden and now shown again: wlroots keeps the states from before,
		 * the window doesn't (unmap_toplevel). */
		wlr_xdg_toplevel_set_maximized(toplevel->xdg_toplevel, false);
		wlr_xdg_toplevel_set_fullscreen(toplevel->xdg_toplevel, false);
		if (toplevel->decoration != nullptr)
			wl_signal_emit_mutable(&toplevel->decoration->events.request_mode, toplevel->decoration);
	}
	/* Resized by hand, or by the program: that's its size now (what it goes
	 * back to after maximized or fullscreen). Only once it has answered every
	 * size asked for: until then it's still drawn at an older one. And only
	 * when it drew another size than before: a window that doesn't take the
	 * size it was given (a rule's, a layout's) keeps its place all the same. */
	struct wlr_box drawn = view_geometry(toplevel);
	if (toplevel->mapped && drawn.width > 0 && drawn.height > 0 &&
			base->configure_idle == nullptr && wl_list_empty(&base->configure_list)) {
		bool changed = toplevel->drawn_width > 0 &&
			(drawn.width != toplevel->drawn_width || drawn.height != toplevel->drawn_height);
		toplevel->drawn_width = drawn.width;
		toplevel->drawn_height = drawn.height;
		if (changed && !toplevel->fullscreen && !toplevel->tiled &&
				!toplevel->max_horz && !toplevel->max_vert &&
				(drawn.width != toplevel->geometry.width || drawn.height != toplevel->geometry.height)) {
			toplevel->geometry.width = drawn.width;
			toplevel->geometry.height = drawn.height;
			/* What it's told next (activated or not, say) comes with a size:
			 * this one, not the last it was given. */
			toplevel->xdg_toplevel->scheduled.width = drawn.width;
			toplevel->xdg_toplevel->scheduled.height = drawn.height;
			position_toplevel(toplevel);  /* (its middle moved: maybe onto another monitor) */
		}
	}
	if (toplevel->session_handle != nullptr && toplevel->mapped)
		xdg_session_toplevel_changed(toplevel);  /* resized, maybe */
	/* Keep the frame matched to the client's current size (the client may have
	 * resized itself). No-op when the window has no server-side frame. */
	if (toplevel->frame && toplevel->mapped)
		update_toplevel_decoration(toplevel);
	if (toplevel->agent_ui && toplevel->mapped)
		update_agent_ui_ring(toplevel);
}

static void xdg_toplevel_destroy(struct wb_toplevel *toplevel, void *data) {
	/* Called when the xdg_toplevel is destroyed and should never be shown again. */
	destroy_toplevel(toplevel);
}

/* ---- Window capture ---- */

/* Tests only: WAYBOX_TEST_FAIL=capture,toplevel makes that step fail,
 * once each, as an allocation that fails would. */
bool wb_test_fail_once(const char *what) {
	static std::set<std::string> failed;
	const char *spec = getenv("WAYBOX_TEST_FAIL");
	if (spec == nullptr || failed.contains(what))
		return false;
	std::string all = std::string(",") + spec + ",";
	if (!wb::contains(all, std::string(",") + what + ","))
		return false;
	failed.insert(what);
	wlr_log(WLR_INFO, "wb-test-fail %s", what);
	return true;
}

void drop_window_capture(struct wb_toplevel *toplevel) {
	if (toplevel->capture_scene != nullptr) {
		/* Takes the capture source along; capturing clients see it end. */
		wlr_scene_node_destroy(&toplevel->capture_scene->tree.node);
		toplevel->capture_scene = nullptr;
		toplevel->capture_source = nullptr;
	}
}

#if WLR_CHECK_VERSION(0, 20, 0)
/* A capture source for one window: its contents only (no frame), in a
 * scene of its own, so it can be captured while hidden on another desktop
 * or minimized. Made once and reused. */
static struct wlr_ext_image_capture_source_v1 *window_capture_source(
		struct wb_toplevel *t) {
	struct wb_server *server = t->server;
	if (t->capture_scene != nullptr)
		return t->capture_source;
	struct wlr_surface *surface = view_surface(t);
	if (surface == nullptr)
		return nullptr;
	/* Made whole, or not kept: one that failed partway is asked for again
	 * next time, not kept failed. */
	struct wlr_scene *scene = wlr_scene_create();
	if (scene == nullptr)
		return nullptr;
	struct wlr_scene_tree *tree = t->kind == wb_view_kind::Xdg
			? wlr_scene_xdg_surface_create(&scene->tree, t->xdg_toplevel->base)
			: wlr_scene_subsurface_tree_create(&scene->tree, surface);
	struct wlr_ext_image_capture_source_v1 *source =
			tree == nullptr || wb_test_fail_once("capture") ? nullptr
			: wlr_ext_image_capture_source_v1_create_with_scene_node(&scene->tree.node,
					server->wl_event_loop, server->allocator, server->renderer);
	if (source == nullptr) {
		wlr_log(WLR_ERROR, "window capture: no capture source for %s",
				view_app_id(t) ? view_app_id(t) : "");
		wlr_scene_node_destroy(&scene->tree.node);
		return nullptr;
	}
	t->capture_scene = scene;
	t->capture_source = source;
	return source;
}
#endif

void init_window_capture(struct wb_server *server) {
#if WLR_CHECK_VERSION(0, 20, 0)
	auto *manager = wlr_ext_foreign_toplevel_image_capture_source_manager_v1_create(
			server->wl_display, 1);
	if (manager == nullptr)
		return;
	server->new_window_capture.connect(&manager->events.new_request,
			[server](void *data) {
		auto *request = static_cast<
				struct wlr_ext_foreign_toplevel_image_capture_source_manager_v1_request *>(data);
		/* Refused, the source is still made, inert (accepted as none): a
		 * session of it is stopped at once. Left unmade, the client's next
		 * request names an object that doesn't exist, a protocol error
		 * that disconnects it (a screen-sharing portal, every session it
		 * holds with it). */
		auto refuse = [request] {
			wlr_ext_foreign_toplevel_image_capture_source_manager_v1_request_accept(
					request, nullptr);
		};
		/* Locked: no window is captured (its scene isn't under the lock
		 * screen); asked again after unlocking, it is. */
		if (session_locked(server)) {
			refuse();
			return;
		}
		struct wb_toplevel *t;
		wl_list_for_each(t, &server->toplevels, link) {
			if (t->foreign_toplevel_handle != request->toplevel_handle)
				continue;
			if (struct wlr_ext_image_capture_source_v1 *source =
					window_capture_source(t))
				wlr_ext_foreign_toplevel_image_capture_source_manager_v1_request_accept(
						request, source);
			else
				refuse();
			return;
		}
		refuse();
	});
#else
	(void) server;
	wlr_log(WLR_INFO, "Window capture needs wlroots 0.20");
#endif
}

void destroy_toplevel(struct wb_toplevel *toplevel) {
	xdg_session_toplevel_destroyed(toplevel);
	struct wb_server *srv = toplevel->server;
	drop_window_capture(toplevel);
	srv->click_tracker.forget(reinterpret_cast<uintptr_t>(toplevel));
	if (srv->menu_target == toplevel) {
		/* Its window menu must not act on another window instead. */
		srv->menu.reset();
		srv->menu_target = nullptr;
	}
	wlr_ext_foreign_toplevel_handle_v1_destroy(toplevel->foreign_toplevel_handle);
	destroy_foreign_handle(toplevel);  /* no-op if already gone via unmap */

	/* The wb::Listener members disconnect themselves when the toplevel is
	 * deleted. Tear the decoration frame down first (it owns scene nodes under
	 * the container), then destroy the container we created; its remaining
	 * children (incl. the auto-managed surface_tree) go with it. */
	toplevel->frame.reset();
	if (toplevel->scene_tree != nullptr)
		wlr_scene_node_destroy(&toplevel->scene_tree->node);
	if (toplevel->server->frame_pressed == toplevel)
		toplevel->server->frame_pressed = nullptr;
	/* Out of an Alt+Tab cycle's list, so it never dereferences a freed
	 * toplevel. */
	cancel_switcher_for(toplevel);

	if (toplevel->server->grabbed_toplevel == toplevel)
		reset_cursor_mode(toplevel->server);  /* never keep a grab on it */
	if (toplevel->server->action_window == toplevel)
		toplevel->server->action_window = nullptr;
	wl_list_remove(&toplevel->link);
	wl_list_remove(&toplevel->focus_link);
	toplevel_free_icon(toplevel);
	delete toplevel;
}

/* The handle's title and app id, both as they are now: wlroots compares and
 * copies them all, and the other's string may be gone since it was last set
 * (an unmapped xdg window's are freed). */
static void update_foreign_state(struct wb_toplevel *toplevel) {
	const struct wlr_ext_foreign_toplevel_handle_v1_state state = {
		.title = view_title(toplevel),
		.app_id = view_app_id(toplevel),
	};
	wlr_ext_foreign_toplevel_handle_v1_update_state(toplevel->foreign_toplevel_handle, &state);
}

void toplevel_app_id_changed(struct wb_toplevel *toplevel) {
	toplevel_update_icon(toplevel);
	update_foreign_state(toplevel);
	if (toplevel->wlr_foreign_handle != nullptr)
		wlr_foreign_toplevel_handle_v1_set_app_id(
				toplevel->wlr_foreign_handle, view_app_id(toplevel));
}

void toplevel_title_changed(struct wb_toplevel *toplevel) {
	update_foreign_state(toplevel);
	if (toplevel->wlr_foreign_handle != nullptr)
		wlr_foreign_toplevel_handle_v1_set_title(
				toplevel->wlr_foreign_handle, view_title(toplevel));
	if (toplevel->frame)
		toplevel->frame->set_title(toplevel_frame_title(toplevel));
	if (toplevel->mapped)
		ipc_window_event(toplevel, "title");
}

std::string toplevel_frame_title(struct wb_toplevel *toplevel) {
	std::string title = view_title(toplevel) != nullptr ? view_title(toplevel) : "";
	if (!toplevel->not_responding)
		return title;
	/* (with no title of its own: just the mark) */
	return title.empty() ? _("(not responding)") : title + " " + _("(not responding)");
}

static void xdg_toplevel_set_app_id(struct wb_toplevel *toplevel, void *) {
	toplevel_app_id_changed(toplevel);
}

static void xdg_toplevel_set_title(struct wb_toplevel *toplevel, void *) {
	toplevel_title_changed(toplevel);
}

/* Log a toplevel's geometry on a state transition. Helps debugging window
 * placement, and lets the headless integration test verify restore geometry. */
static void log_geometry(struct wb_toplevel *toplevel, const char *tag) {
	wlr_log(WLR_INFO, "wb-geom %s %dx%d+%d+%d %s", tag,
			toplevel->geometry.width, toplevel->geometry.height,
			toplevel->geometry.x, toplevel->geometry.y, view_app_id(toplevel));
}

/* Margin-inset usable area for `toplevel`, as a wb::Rect in layout coords.
 * Server-side-decorated windows also reserve their decoration insets, so the
 * *frame* (not just the client) fills the usable area when maximized. */
static wb::Rect maximize_area(struct wb_toplevel *toplevel) {
	struct wlr_box usable = get_usable_area(toplevel);
	wb::Rect area{usable.x, usable.y, usable.width, usable.height};
	struct wb_config *config = toplevel->server->config;
	if (config) {
		area = wb::apply_strut(area,
				wb::Strut{config->margins.left, config->margins.top,
						config->margins.right, config->margins.bottom});
	}
	wb::FrameInsets fi = toplevel_insets(toplevel);
	area = wb::apply_strut(area,
			wb::Strut{fi.left, fi.top, fi.right, fi.bottom});
	return area;
}

/* ---- Edge tiling ---- */

/* The area tiles divide on `output`, as a frame rectangle in layout
 * coordinates: the usable area (without panels) minus the margins. */
static wb::Rect tile_frame_area(struct wb_server *server, struct wlr_output *output) {
	struct wlr_box box;
	wlr_output_layout_get_box(server->output_layout, output, &box);
	wb::Rect area{box.x, box.y, box.width, box.height};
	auto *wo = static_cast<struct wb_output *>(output->data);
	if (wo != nullptr && wo->usable_area.width > 0 && wo->usable_area.height > 0)
		area = {box.x + wo->usable_area.x, box.y + wo->usable_area.y,
				wo->usable_area.width, wo->usable_area.height};
	if (server->config)
		area = wb::apply_strut(area, wb::Strut{server->config->margins.left,
				server->config->margins.top, server->config->margins.right,
				server->config->margins.bottom});
	return area;
}

wb::Rect tile_preview_rect(struct wb_server *server, struct wlr_output *output,
		wb::TileZone zone) {
	return wb::tile_rect(zone, tile_frame_area(server, output));
}

/* Whether `output` is still one of ours (it may go away during a drag). */
static bool output_alive(struct wb_server *server, struct wlr_output *output) {
	struct wb_output *o;
	wl_list_for_each(o, &server->outputs, link) {
		if (o->wlr_output == output)
			return true;
	}
	return false;
}

void tile_toplevel(struct wb_toplevel *toplevel, wb::TileZone zone,
		struct wlr_output *output) {
	struct wb_server *server = toplevel->server;
	if (zone == wb::TileZone::None || !view_ready(toplevel) || toplevel->fullscreen)
		return;
	if (output == nullptr || !output_alive(server, output))
		output = get_active_output(toplevel);
	if (output == nullptr)
		return;
	if (zone == wb::TileZone::Top) {
		/* The top edge maximizes, on the monitor it was dropped on. */
		if (toplevel->tiled)
			untile_toplevel(toplevel, false);
		/* (what it goes back to: at the top, its titlebar in view) */
		wb::Rect area = tile_frame_area(server, output);
		toplevel->geometry.x = area.x + (area.width - toplevel->geometry.width) / 2;
		toplevel->geometry.y = area.y + toplevel_insets(toplevel).top;
		set_toplevel_maximized(toplevel, wb::MaxAxes::both());
		return;
	}
	if (toplevel->max_horz || toplevel->max_vert)
		set_toplevel_maximized(toplevel, wb::MaxAxes::none());
	if (!toplevel->tiled)
		toplevel->restore_tile = toplevel->geometry;

	wb::Rect frame = tile_preview_rect(server, output, zone);
	wb::FrameInsets in = toplevel_insets(toplevel);
	toplevel->geometry = {frame.x + in.left, frame.y + in.top,
			frame.width - in.left - in.right, frame.height - in.top - in.bottom};
	toplevel->tiled = true;
	toplevel->tile_zone = zone;
	view_set_size(toplevel, toplevel->geometry.width, toplevel->geometry.height);
	position_toplevel(toplevel);
	update_toplevel_decoration(toplevel);
	wlr_log(WLR_INFO, "wb-geom tile-%s %dx%d+%d+%d",
			std::string(wb::tile_zone_name(zone)).c_str(),
			toplevel->geometry.width, toplevel->geometry.height,
			toplevel->geometry.x, toplevel->geometry.y);
}

wb::Rect toplevel_frame(struct wb_toplevel *toplevel) {
	wb::FrameInsets in = toplevel_insets(toplevel);
	return {toplevel->geometry.x - in.left, toplevel->geometry.y - in.top,
			toplevel->geometry.width + in.left + in.right,
			toplevel->geometry.height + in.top + in.bottom};
}

void set_toplevel_frame(struct wb_toplevel *toplevel, wb::Rect frame) {
	if (!view_ready(toplevel) || toplevel->fullscreen)
		return;
	if (toplevel->max_horz || toplevel->max_vert)
		set_toplevel_maximized(toplevel, wb::MaxAxes::none());
	if (toplevel->tiled) {
		toplevel->tiled = false;
		toplevel->tile_zone = wb::TileZone::None;
	}
	wb::FrameInsets in = toplevel_insets(toplevel);
	int w = frame.width - in.left - in.right, h = frame.height - in.top - in.bottom;
	int min_w = 0, min_h = 0, max_w = 0, max_h = 0;
	view_size_hints(toplevel, &min_w, &min_h, &max_w, &max_h);
	w = std::max({w, min_w, 1});
	h = std::max({h, min_h, 1});
	if (max_w > 0)
		w = std::min(w, max_w);
	if (max_h > 0)
		h = std::min(h, max_h);
	toplevel->geometry = {frame.x + in.left, frame.y + in.top, w, h};
	view_set_size(toplevel, w, h);
	position_toplevel(toplevel);
	update_toplevel_decoration(toplevel);
	wlr_log(WLR_INFO, "wb-geom frame %dx%d+%d+%d", frame.width, frame.height, frame.x,
			frame.y);
}

/* Back to the place it had before it was maximized, fullscreen or tiled:
 * that may have been on a monitor gone since. `shown_on`: the one it was on
 * in that state; all of it goes onto that one then. */
static void keep_restored_on_screen(struct wb_toplevel *toplevel, struct wlr_output *shown_on) {
	struct wb_server *server = toplevel->server;
	if (shown_on == nullptr || toplevel->fullscreen || toplevel->tiled ||
			toplevel->max_horz || toplevel->max_vert ||
			wlr_output_layout_output_at(server->output_layout,
					toplevel->geometry.x + toplevel->geometry.width / 2.0,
					toplevel->geometry.y + toplevel->geometry.height / 2.0) != nullptr)
		return;
	struct wlr_box u = output_usable_area(server, shown_on);
	clamp_frame_into_area(toplevel, wb::Rect{u.x, u.y, u.width, u.height});
	position_toplevel(toplevel);
}

void refit_toplevel(struct wb_toplevel *toplevel) {
	if (toplevel->fullscreen)
		return;
	if (toplevel->tiled)
		tile_toplevel(toplevel, toplevel->tile_zone, get_active_output(toplevel));
	else if (toplevel->max_horz || toplevel->max_vert)
		set_toplevel_maximized(toplevel, wb::MaxAxes{toplevel->max_horz, toplevel->max_vert},
				/*raise=*/false);
}

void untile_toplevel(struct wb_toplevel *toplevel, bool restore_position) {
	if (!toplevel->tiled)
		return;
	struct wlr_output *shown_on = get_active_output(toplevel);
	toplevel->tiled = false;
	toplevel->tile_zone = wb::TileZone::None;
	if (restore_position) {
		toplevel->geometry = toplevel->restore_tile;
	} else {
		toplevel->geometry.width = toplevel->restore_tile.width;
		toplevel->geometry.height = toplevel->restore_tile.height;
	}
	view_set_size(toplevel, toplevel->geometry.width, toplevel->geometry.height);
	position_toplevel(toplevel);
	update_toplevel_decoration(toplevel);
	keep_restored_on_screen(toplevel, shown_on);
	log_geometry(toplevel, "untile");
}

void set_toplevel_maximized(struct wb_toplevel *toplevel, wb::MaxAxes axes,
		bool raise) {
	const bool horz = axes.horizontal, vert = axes.vertical;
	if (!view_ready(toplevel))
		return;
	if (horz || vert)
		toplevel->tiled = false;  /* maximizing replaces the tile */

	const bool was_any = toplevel->max_horz || toplevel->max_vert;
	const bool now_any = horz || vert;
	struct wlr_output *shown_on = get_active_output(toplevel);
	/* Snapshot the floating geometry the first time we maximize any axis. */
	if (!was_any && now_any)
		toplevel->restore_maximize = toplevel->fullscreen
				? toplevel->restore_fullscreen : toplevel->geometry;

	toplevel->max_horz = horz;
	toplevel->max_vert = vert;

	if (toplevel->fullscreen) {
		/* It stays fullscreen: this is how it is after that. */
		if (!now_any && was_any)
			toplevel->restore_fullscreen = toplevel->restore_maximize;
		view_set_maximized(toplevel, axes);
		if (toplevel->wlr_foreign_handle != nullptr)
			wlr_foreign_toplevel_handle_v1_set_maximized(
					toplevel->wlr_foreign_handle, horz && vert);
		return;
	}

	wb::Rect restore{toplevel->restore_maximize.x, toplevel->restore_maximize.y,
			toplevel->restore_maximize.width, toplevel->restore_maximize.height};
	wb::Rect g = wb::maximize_within(restore, maximize_area(toplevel), axes);
	toplevel->geometry = {g.x, g.y, g.width, g.height};

	if (now_any && raise)
		raise_toplevel(toplevel);

	/* The xdg protocol only has a single "maximized" state, so only claim it
	 * when fully maximized; partial maximize is just a managed resize. */
	view_set_maximized(toplevel, axes);
	if (toplevel->wlr_foreign_handle != nullptr)
		wlr_foreign_toplevel_handle_v1_set_maximized(
				toplevel->wlr_foreign_handle, horz && vert);
	view_set_size(toplevel, g.width, g.height);
	position_toplevel(toplevel);
	keep_restored_on_screen(toplevel, shown_on);
	log_geometry(toplevel, now_any ? "maximize-on" : "maximize-off");
	update_toplevel_decoration(toplevel);
}

void drop_toplevel_maximized(struct wb_toplevel *toplevel) {
	toplevel->max_horz = toplevel->max_vert = false;
	view_set_maximized(toplevel, wb::MaxAxes::none());
	if (toplevel->wlr_foreign_handle != nullptr)
		wlr_foreign_toplevel_handle_v1_set_maximized(toplevel->wlr_foreign_handle, false);
	update_toplevel_decoration(toplevel);
}

void set_toplevel_fullscreen(struct wb_toplevel *toplevel, bool fullscreen,
		struct wlr_output *on) {
	if (!view_ready(toplevel))
		return;
	struct wlr_output *shown_on = get_active_output(toplevel);
	if (on == nullptr || wlr_output_layout_get(toplevel->server->output_layout, on) == nullptr)
		on = shown_on;
	/* Fullscreen already, and asked for on another monitor: moved there. */
	const bool other = fullscreen && toplevel->fullscreen && on != shown_on;
	/* No-op if the state is already what was asked for. Clients (notably GTK)
	 * send redundant unset_fullscreen requests while managing their state;
	 * acting on them would corrupt geometry (restoring an unset restore rect)
	 * or needlessly re-fullscreen. */
	if (fullscreen == toplevel->fullscreen && !other)
		return;
	toplevel->fullscreen = fullscreen;
	/* (the user may be busy now, or no longer: questions held or shown) */
	ask_update(toplevel->server);

	if (fullscreen) {
		if (!other)
			toplevel->restore_fullscreen = toplevel->geometry;
		struct wb_output *output = static_cast<struct wb_output *>(
				on != nullptr ? on->data : nullptr);
		if (output != nullptr)
			toplevel->geometry = output->geometry;  /* layout box: pos + size */
	} else {
		toplevel->geometry = toplevel->restore_fullscreen;
	}
	/* Into the fullscreen layer (over the panels) if it's the active
	 * window, else among ordinary windows; its dialogs with it. */
	update_fullscreen_layers(toplevel->server);
	if (toplevel == family_root(first_toplevel(toplevel->server)))
		raise_toplevel(toplevel);

	view_set_fullscreen(toplevel, fullscreen);
	if (toplevel->wlr_foreign_handle != nullptr)
		wlr_foreign_toplevel_handle_v1_set_fullscreen(
				toplevel->wlr_foreign_handle, fullscreen);
	view_set_size(toplevel, toplevel->geometry.width, toplevel->geometry.height);
	position_toplevel(toplevel);
	log_geometry(toplevel, fullscreen ? "fullscreen-on" : "fullscreen-off");
	/* Fullscreen hides the frame; leaving it restores it. */
	update_toplevel_decoration(toplevel);
	if (!fullscreen) {
		/* Maximized (since, maybe) or tiled: as that has it now. */
		refit_toplevel(toplevel);
		keep_restored_on_screen(toplevel, shown_on);
	}
}

static void xdg_toplevel_request_fullscreen(
		struct wb_toplevel *toplevel, void *data) {
	/* Apply the state the client actually asked for. wlroots raises this event
	 * for both set_fullscreen and unset_fullscreen, with the desired value in
	 * requested.fullscreen — toggling instead would turn a client's redundant
	 * "unset fullscreen" (which GTK sends while managing its window state) into
	 * an unexpected fullscreen, blowing the window up to full screen. A request
	 * before the first commit would assert in wlroots, so ignore it until the
	 * surface is initialized; the client can re-request. */
	if (!toplevel->xdg_toplevel->base->initialized)
		return;
	set_toplevel_fullscreen(toplevel, toplevel->xdg_toplevel->requested.fullscreen,
			toplevel->xdg_toplevel->requested.fullscreen_output);
}

static void xdg_toplevel_request_maximize(struct wb_toplevel *toplevel, void *data) {
	/* Apply the maximize state the client asked for (requested.maximized), for
	 * the same reason as fullscreen above: a redundant unset_maximized must not
	 * be toggled into a maximize. Ignored until initialized. */
	if (!toplevel->xdg_toplevel->base->initialized)
		return;
	bool maximize = toplevel->xdg_toplevel->requested.maximized;
	bool currently_full = toplevel->max_horz && toplevel->max_vert;
	if (maximize == currently_full)
		return;  /* redundant request (e.g. GTK's unset while not maximized) */
	set_toplevel_maximized(toplevel, wb::MaxAxes::both(maximize));
}

double toplevel_ping_now_ms() {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return static_cast<double>(ts.tv_sec) * 1000.0 + static_cast<double>(ts.tv_nsec) / 1e6;
}

/* wlroots says only when a ping goes unanswered: an answer shows as the
 * client's ping serial back to 0. Looked at every kPingPollMs while any
 * ping is out. A window not responding is pinged again every
 * kRepingMs, to see it answer again. */
static constexpr int kPingPollMs = 40;
static constexpr int kRepingMs = 2000;
static int ping_poll(void *data);

/* Not responding, or answering again: its titlebar says so; its switcher
 * row and a question about it follow (seat.cpp). */
static void responding_changed(struct wb_toplevel *toplevel) {
	if (toplevel->frame) {
		std::string title = toplevel_frame_title(toplevel);
		toplevel->frame->set_title(title);
		wlr_log(WLR_INFO, "wb-titlebar %s: %s", view_app_id(toplevel), title.c_str());
	}
	wb_responding_changed(toplevel);
}

/* A ping unanswered: its program is hung (one asking to save answers). */
void toplevel_ping_unanswered(struct wb_toplevel *toplevel) {
	if (toplevel->ping != wb_toplevel::Ping::Waiting)
		return;  /* (settled already: Waybox's own deadline came first) */
	bool was = toplevel->not_responding;
	toplevel->not_responding = true;
	toplevel->ping = wb_toplevel::Ping::NotResponding;
	toplevel->ping_settled_ms = toplevel_ping_now_ms();
	/* Asked again in a while (by the poll; this when wlroots' deadline
	 * came first and nothing else is out). */
	struct wb_server *server = toplevel->server;
	if (server->ping_poll == nullptr)
		server->ping_poll = wl_event_loop_add_timer(server->wl_event_loop, ping_poll, server);
	if (server->ping_poll != nullptr && !was)
		wl_event_source_timer_update(server->ping_poll, kRepingMs);
	if (was)
		return;
	wlr_log(WLR_INFO, "wb-not-responding %s",
			view_app_id(toplevel) ? view_app_id(toplevel) : "");
	responding_changed(toplevel);
}

static constexpr double kPingTimeoutMs = 2500;  /* (xdg's too: create_xdg_shell) */

static int ping_poll(void *data) {
	auto *server = static_cast<struct wb_server *>(data);
	bool waiting = false, hung = false;
	double now = toplevel_ping_now_ms();
	struct wb_toplevel *t;
	/* (an answer's note can take a question away, never a window) */
	wl_list_for_each(t, &server->toplevels, link) {
		if (t->ping != wb_toplevel::Ping::Waiting) {
			/* Not responding, its last ping settled a while ago: again. */
			if (t->not_responding && t->mapped &&
					now - t->ping_settled_ms >= kRepingMs - kPingPollMs)
				toplevel_ping(t);
			if (t->ping == wb_toplevel::Ping::Waiting)
				waiting = true;
			else if (t->not_responding)
				hung = true;
			continue;
		}
		bool out = t->kind == wb_view_kind::Xdg
				? t->xdg_toplevel->base->client->ping_serial != 0 : x11_pinging(t);
		if (!out) {
			t->ping = wb_toplevel::Ping::Answers;
			t->ping_settled_ms = now;
			if (t->not_responding) {
				t->not_responding = false;
				wlr_log(WLR_INFO, "wb-responding %s", view_app_id(t) ? view_app_id(t) : "");
				responding_changed(t);
			}
		} else if (now - t->ping_sent_ms > kPingTimeoutMs) {
			/* (X11's own timeout is wlroots' 10 s: Waybox's is the same for
			 * both kinds) */
			toplevel_ping_unanswered(t);
			hung = true;
		} else {
			waiting = true;
		}
	}
	if (waiting)
		wl_event_source_timer_update(server->ping_poll, kPingPollMs);
	else if (hung)
		wl_event_source_timer_update(server->ping_poll, kRepingMs);
	return 0;
}

void toplevel_ping(struct wb_toplevel *toplevel) {
	if (toplevel == nullptr || !toplevel->mapped)
		return;
	if (toplevel->ping == wb_toplevel::Ping::Waiting)
		return;  /* (one out already: its answer is this one's) */
	struct wb_server *server = toplevel->server;
	if (toplevel->kind == wb_view_kind::Xdg)
		wlr_xdg_surface_ping(toplevel->xdg_toplevel->base);
	else if (!x11_ping(toplevel))
		return;  /* (an X11 window that takes no ping: not known) */
	toplevel->ping = wb_toplevel::Ping::Waiting;
	toplevel->ping_sent_ms = toplevel_ping_now_ms();
	if (server->ping_poll == nullptr)
		server->ping_poll = wl_event_loop_add_timer(server->wl_event_loop, ping_poll, server);
	wl_event_source_timer_update(server->ping_poll, kPingPollMs);
}

static void xdg_toplevel_request_minimize(struct wb_toplevel *toplevel, void *data) {
	set_toplevel_minimized(toplevel, toplevel->xdg_toplevel->requested.minimized);
}

void set_toplevel_shaded(struct wb_toplevel *toplevel, bool shaded) {
	if (shaded == toplevel->shaded)
		return;
	/* Nothing to roll up to without a titlebar of ours. */
	if (shaded && (!toplevel->frame || toplevel->fullscreen))
		return;
	toplevel->shaded = shaded;
	/* The client keeps its size; only its contents are hidden, so rolling
	 * down shows it exactly as it was. */
	if (toplevel->surface_tree != nullptr)
		wlr_scene_node_set_enabled(&toplevel->surface_tree->node, !shaded);
	idle_update_inhibited(toplevel->server);
	update_toplevel_decoration(toplevel);
	log_geometry(toplevel, shaded ? "shade-on" : "shade-off");
}

void set_toplevel_minimized(struct wb_toplevel *toplevel, bool minimize_requested) {
	/* A repeated request must not overwrite the restore rect with the
	 * off-screen position. */
	if (minimize_requested == toplevel->minimized)
		return;
	toplevel->minimized = minimize_requested;
	view_set_minimized(toplevel, minimize_requested);
	/* Hidden where it is: its place stays, for when it comes back. */
	update_desktop_visibility(toplevel);
	script_request_layout(toplevel->server);
	if (minimize_requested)
		focus_next_after(toplevel->server, toplevel);
	if (toplevel->wlr_foreign_handle != nullptr)
		wlr_foreign_toplevel_handle_v1_set_minimized(
				toplevel->wlr_foreign_handle, minimize_requested);
}

uint32_t nearest_resize_edges(struct wb_toplevel *toplevel, double x, double y) {
	uint32_t edges = 0;
	edges |= (x < toplevel->geometry.x + toplevel->geometry.width / 2.0)
			? WLR_EDGE_LEFT : WLR_EDGE_RIGHT;
	edges |= (y < toplevel->geometry.y + toplevel->geometry.height / 2.0)
			? WLR_EDGE_TOP : WLR_EDGE_BOTTOM;
	return edges;
}

bool toplevel_alive(struct wb_server *server, struct wb_toplevel *toplevel) {
	struct wb_toplevel *t;
	wl_list_for_each(t, &server->toplevels, link) {
		if (t == toplevel)
			return true;
	}
	return false;
}

void begin_interactive(struct wb_toplevel *toplevel,
		wb_cursor_mode mode, uint32_t edges) {
	/* This function sets up an interactive move or resize operation, where the
	 * compositor stops propagating pointer events to clients and instead
	 * consumes them itself, to move or resize windows. */
	struct wb_server *server = toplevel->server;
	/* Moved or resized by hand: it stays where it's put now, even when the
	 * monitor it came from returns. */
	toplevel->home_output.clear();
	server->grabbed_toplevel = toplevel;
	server->cursor->cursor_mode = mode;

	server->move_start_x = server->cursor->cursor->x;
	server->move_start_y = server->cursor->cursor->y;
	if (mode == wb_cursor_mode::Resize)
		toplevel->tiled = false;  /* resized by hand: no longer a tile */
	if (mode == wb_cursor_mode::Move) {
		server->grab_x = server->cursor->cursor->x - toplevel->geometry.x;
		server->grab_y = server->cursor->cursor->y - toplevel->geometry.y;
	} else if (mode == wb_cursor_mode::Resize) {
		struct wlr_box geo_box = view_geometry(toplevel);

		double border_x = (toplevel->geometry.x + geo_box.x) +
			((edges & WLR_EDGE_RIGHT) ? geo_box.width : 0);
		double border_y = (toplevel->geometry.y + geo_box.y) +
			((edges & WLR_EDGE_BOTTOM) ? geo_box.height : 0);
		server->grab_x = server->cursor->cursor->x - border_x;
		server->grab_y = server->cursor->cursor->y - border_y;

		server->grab_geo_box = geo_box;
		server->grab_geo_box.x += toplevel->geometry.x;
		server->grab_geo_box.y += toplevel->geometry.y;

		server->resize_edges = edges;
	}
}

/* A client's move/resize request is honoured only for a mapped, non-
 * fullscreen window, during a real button press it got (its serial). */
static bool grab_request_valid(struct wb_toplevel *toplevel, uint32_t serial) {
	return toplevel->mapped && !toplevel->fullscreen &&
			wlr_seat_validate_pointer_grab_serial(toplevel->server->seat->seat,
					toplevel->xdg_toplevel->base->surface, serial);
}

static void xdg_toplevel_request_move(
		struct wb_toplevel *toplevel, void *data) {
	/* This event is raised when a client would like to begin an interactive
	 * move, typically because the user clicked on their client-side
	 * decorations. */
	auto *event = static_cast<struct wlr_xdg_toplevel_move_event *>(data);
	if (!grab_request_valid(toplevel, event->serial))
		return;
	begin_interactive(toplevel, wb_cursor_mode::Move, 0);
}

static void xdg_toplevel_request_resize(
		struct wb_toplevel *toplevel, void *data) {
	/* This event is raised when a client would like to begin an interactive
	 * resize, typically because the user clicked on their client-side
	 * decorations. */
	struct wlr_xdg_toplevel_resize_event *event = static_cast<struct wlr_xdg_toplevel_resize_event *>(data);
	if (!grab_request_valid(toplevel, event->serial))
		return;
	begin_interactive(toplevel, wb_cursor_mode::Resize, event->edges);
}

/* Walk a popup's parent chain to the toplevel it ultimately belongs to, or
 * NULL if it isn't rooted in an xdg toplevel. */
static struct wb_toplevel *popup_root_toplevel(struct wlr_xdg_popup *xdg_popup) {
	struct wlr_surface *parent = xdg_popup->parent;
	while (parent != nullptr) {
		struct wlr_xdg_surface *xdg_surface =
			wlr_xdg_surface_try_from_wlr_surface(parent);
		if (xdg_surface == nullptr)
			return nullptr;
		if (xdg_surface->role == WLR_XDG_SURFACE_ROLE_TOPLEVEL) {
			struct wlr_scene_tree *tree = static_cast<struct wlr_scene_tree *>(xdg_surface->data);
			return toplevel_from_node(tree ? &tree->node : nullptr);
		}
		if (xdg_surface->role == WLR_XDG_SURFACE_ROLE_POPUP &&
				xdg_surface->popup != nullptr) {
			parent = xdg_surface->popup->parent;
		} else {
			return nullptr;
		}
	}
	return nullptr;
}

/* Flip, slide or resize the popup (as its positioner allows) to fit the
 * output its window is on, below the top margin. False if it has no
 * window or output to fit (nothing is scheduled then). */
static bool popup_keep_on_screen(struct wb_popup *popup) {
	struct wb_toplevel *toplevel = popup_root_toplevel(popup->xdg_popup);
	if (toplevel == nullptr)
		return false;
	/* Its place is relative to its parent: for a submenu, the menu it
	 * opened from, itself somewhere in the window. */
	int px = 0, py = 0;
	struct wlr_xdg_popup *parent = popup->xdg_popup->parent != nullptr
			? wlr_xdg_popup_try_from_wlr_surface(popup->xdg_popup->parent) : nullptr;
	if (parent != nullptr)
		wlr_xdg_popup_get_toplevel_coords(parent, 0, 0, &px, &py);
	struct wlr_output *wlr_output = wlr_output_layout_output_at(
			toplevel->server->output_layout,
			toplevel->geometry.x + px + popup->xdg_popup->scheduled.geometry.x,
			toplevel->geometry.y + py + popup->xdg_popup->scheduled.geometry.y);
	if (wlr_output == nullptr)  /* its corner off every output: the window's */
		wlr_output = wlr_output_layout_output_at(toplevel->server->output_layout,
				toplevel->geometry.x, toplevel->geometry.y);
	if (wlr_output == nullptr || wlr_output->data == nullptr)
		return false;
	struct wb_output *output = static_cast<struct wb_output *>(wlr_output->data);
	int top = toplevel->server->config ? toplevel->server->config->margins.top : 0;
	if (top < 0 || top >= output->geometry.height)
		top = 0;
	/* In the window's coordinates, as wlroots wants it. The top margin
	 * moves the top edge down (a panel there). */
	struct wlr_box box = {
		.x = output->geometry.x - toplevel->geometry.x,
		.y = output->geometry.y + top - toplevel->geometry.y,
		.width = output->geometry.width,
		.height = output->geometry.height - top,
	};
	/* Schedules the configure too. */
	wlr_xdg_popup_unconstrain_from_box(popup->xdg_popup, &box);
	return true;
}

static void xdg_popup_commit(struct wb_popup *popup, void *data) {
	if (!popup->xdg_popup) return;
	struct wlr_xdg_surface *base = popup->xdg_popup->base;

	if (!base || !base->initial_commit)
		return;

	/* Its first frame at its window's output's scale (then the scene's
	 * enter/leave and scale follow it). */
	if (struct wb_toplevel *owner = popup_root_toplevel(popup->xdg_popup))
		if (struct wlr_output *o = get_active_output(owner)) {
			wlr_fractional_scale_v1_notify_scale(base->surface, o->scale);
			wlr_surface_set_preferred_buffer_scale(base->surface,
					static_cast<int32_t>(ceil(o->scale)));
		}

	/* Kept on screen from its first commit (not at creation:
	 * unconstraining schedules a configure, which asserts the surface is
	 * initialized), and again each time the client places it anew. */
	if (!popup_keep_on_screen(popup))
		wlr_xdg_surface_schedule_configure(base);
}

static void xdg_popup_destroy(struct wb_popup *popup, void *data) {
	/* The wb::Listener members disconnect themselves on delete. */
	delete popup;
}

static void handle_new_xdg_popup(struct wb_server *server, void *data) {
	/* We must add xdg popups to the scene graph so they get rendered. The
	 * wlroots scene graph provides a helper for this, but to use it we must
	 * provide the proper parent scene node of the xdg popup. To enable this,
	 * we always set the user data field of xdg_surfaces to the corresponding
	 * scene node. */
	struct wlr_xdg_popup *xdg_popup = static_cast<struct wlr_xdg_popup *>(data);
	if (xdg_popup->parent) {
		struct wlr_xdg_surface *parent = wlr_xdg_surface_try_from_wlr_surface(
			xdg_popup->parent);
		/* A popup of a panel's popup (a tray menu's submenu): its parent
		 * has no tree of ours, and layer_shell.cpp gives it its scene. */
		struct wlr_scene_tree *parent_tree = parent != nullptr
				? static_cast<struct wlr_scene_tree *>(parent->data) : nullptr;
		if (parent_tree != nullptr)
			xdg_popup->base->data = wlr_scene_xdg_surface_create(
				parent_tree, xdg_popup->base);
	}

	auto *popup = new wb_popup{};
	popup->xdg_popup = xdg_popup;
	popup->commit.connect(&xdg_popup->base->surface->events.commit,
			[popup](void *data) { xdg_popup_commit(popup, data); });
	/* Placed anew (GTK does it once it knows its size, and on each
	 * change): kept on screen again. */
	popup->reposition.connect(&xdg_popup->events.reposition,
			[popup](void *) {
				/* Before its first commit: done then. */
				if (popup->xdg_popup->base->initialized)
					popup_keep_on_screen(popup);
			});
	popup->destroy.connect(&xdg_popup->events.destroy,
			[popup](void *data) { xdg_popup_destroy(popup, data); });
}

static void unregister_toplevel(struct wb_toplevel *toplevel);

static void handle_new_xdg_toplevel(struct wb_server *server, void *data) {
	struct wlr_xdg_toplevel *xdg_toplevel = static_cast<struct wlr_xdg_toplevel *>(data);

	/* Allocate a wb_toplevel for this toplevel */
	auto *toplevel = new wb_toplevel{};
	toplevel->server = server;
	toplevel->kind = wb_view_kind::Xdg;
	toplevel->xdg_toplevel = xdg_toplevel;
	if (!register_toplevel(toplevel)) {
		delete toplevel;
		wl_resource_post_no_memory(xdg_toplevel->resource);
		return;
	}
	/* Its surface in the frame container (below); without it, no window
	 * either: undone before anything is listened to. */
	toplevel->surface_tree = wlr_scene_xdg_surface_create(
		toplevel->scene_tree, xdg_toplevel->base);
	if (toplevel->surface_tree == nullptr) {
		unregister_toplevel(toplevel);
		delete toplevel;
		wl_resource_post_no_memory(xdg_toplevel->resource);
		return;
	}

	/* Connect each event to its handler. The handlers take the wb_toplevel
	 * directly; the lambda supplies it from the capture. */
	auto bind = [toplevel](wb::Listener &listener, struct wl_signal *signal,
			void (*handler)(struct wb_toplevel *, void *)) {
		listener.connect(signal, [toplevel, handler](void *data) {
			handler(toplevel, data);
		});
	};

	bind(toplevel->map, &xdg_toplevel->base->surface->events.map, xdg_toplevel_map);
	bind(toplevel->unmap, &xdg_toplevel->base->surface->events.unmap, xdg_toplevel_unmap);
	bind(toplevel->commit, &xdg_toplevel->base->surface->events.commit, xdg_toplevel_commit);
	bind(toplevel->destroy, &xdg_toplevel->events.destroy, xdg_toplevel_destroy);

	/* Frame container holds the client surface (and, later, server-side
	 * decoration nodes). For now the surface sits at the container origin: with
	 * no decorations the insets are zero, so this is identical to attaching the
	 * surface directly. */
	/* Tag both the container and the surface tree so a click on a decoration
	 * node (which is a child of the container, not the surface) still resolves
	 * to this toplevel via the scene walk-up. */
	assign_scene_descriptor(&toplevel->surface_tree->node,
			wb_scene_descriptor_type::Toplevel, toplevel);
	xdg_toplevel->base->data = toplevel->surface_tree;

	bind(toplevel->request_fullscreen, &xdg_toplevel->events.request_fullscreen, xdg_toplevel_request_fullscreen);
	bind(toplevel->request_maximize, &xdg_toplevel->events.request_maximize, xdg_toplevel_request_maximize);
	bind(toplevel->request_minimize, &xdg_toplevel->events.request_minimize, xdg_toplevel_request_minimize);
	bind(toplevel->request_move, &xdg_toplevel->events.request_move, xdg_toplevel_request_move);
	bind(toplevel->request_resize, &xdg_toplevel->events.request_resize, xdg_toplevel_request_resize);
	bind(toplevel->set_app_id, &xdg_toplevel->events.set_app_id, xdg_toplevel_set_app_id);
	bind(toplevel->set_title, &xdg_toplevel->events.set_title, xdg_toplevel_set_title);
	toplevel->ping_timeout.connect(&xdg_toplevel->base->events.ping_timeout,
			[toplevel](void *) { toplevel_ping_unanswered(toplevel); });
}

bool register_toplevel(struct wb_toplevel *toplevel) {
	struct wb_server *server = toplevel->server;
	/* The frame container: holds the client surface tree and, with
	 * server-side decorations, the frame nodes. Without it, no window. */
	toplevel->scene_tree = wb_test_fail_once("toplevel") ? nullptr
			: wlr_scene_tree_create(toplevel_layer_tree(server, 0));
	if (toplevel->scene_tree == nullptr) {
		wlr_log(WLR_ERROR, "%s", "a new window: no scene tree for it (out of memory?)");
		return false;
	}
	const struct wlr_ext_foreign_toplevel_handle_v1_state unnamed = {};
	toplevel->foreign_toplevel_handle = wlr_ext_foreign_toplevel_handle_v1_create(
			server->foreign_toplevel_list, &unnamed);
	assign_scene_descriptor(&toplevel->scene_tree->node,
			wb_scene_descriptor_type::Toplevel, toplevel);
	toplevel->desktop = server->current_desktop;
	wl_list_insert(&server->toplevels, &toplevel->link);
	wl_list_insert(&server->focus_order, &toplevel->focus_link);
	return true;
}

/* register_toplevel undone (setup failed after it). */
static void unregister_toplevel(struct wb_toplevel *toplevel) {
	wl_list_remove(&toplevel->link);
	wl_list_remove(&toplevel->focus_link);
	if (toplevel->foreign_toplevel_handle != nullptr)
		wlr_ext_foreign_toplevel_handle_v1_destroy(toplevel->foreign_toplevel_handle);
	toplevel->foreign_toplevel_handle = nullptr;
	if (toplevel->scene_tree != nullptr)
		wlr_scene_node_destroy(&toplevel->scene_tree->node);
	toplevel->scene_tree = nullptr;
}

void init_xdg_shell(struct wb_server *server) {
	/* xdg-shell version 3 */
	server->xdg_shell = wlr_xdg_shell_create(server->wl_display, 3);
	/* A program that doesn't answer a ping in 2.5 s is taken as hung. */
	server->xdg_shell->ping_timeout = 2500;
	server->new_xdg_popup.connect(&server->xdg_shell->events.new_popup,
			[server](void *data) { handle_new_xdg_popup(server, data); });
	server->new_xdg_toplevel.connect(&server->xdg_shell->events.new_toplevel,
			[server](void *data) { handle_new_xdg_toplevel(server, data); });
}
