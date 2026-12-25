#include "waybox/stall.hpp"
#include "waybox/window_icon.h"

#include <algorithm>
#include <cstring>
#include <optional>
#include <vector>

#include <drm_fourcc.h>

#include "waybox/frame_view.hpp"
#include "waybox/icon_loader.hpp"
#include "waybox/server.h"
#include "waybox/xdg_shell.h"
#include "waybox/contains.hpp"

/* The icon's size: twice the titlebar button, so it stays sharp on scaled
 * outputs (it is drawn scaled down to fit). */
static int icon_size(struct wb_toplevel *t) {
	int button = t->frame ? t->frame->metrics().button : 16;
	return std::max(button, 8) * 2;
}

/* The names to look for, best first: the client's icon name; its desktop
 * file's Icon= (the app id as the file's ID, then StartupWMClass); an icon
 * named as the app id, then lowercased. Nothing from part of the id. */
static wb::IconRequest icon_request(struct wb_toplevel *t) {
	wb::IconRequest r{{}, wb::icon_theme(), icon_size(t)};
	auto add = [&r](const std::string &name) {
		if (!name.empty() && std::ranges::find(r.names, name) == r.names.end())
			r.names.push_back(name);
	};
	/* Names from the client are theme icon names, never paths (a
	 * program mustn't make waybox open files of its choosing); only
	 * an installed desktop file's Icon= may be a path. */
	auto from_client = [&add](const std::string &name) {
		if (!wb::contains(name, '/'))
			add(name);
	};
	std::string app_id = view_app_id(t);
	from_client(t->client_icon_name);
	add(wb::desktop_file_icon(app_id));
	from_client(app_id);
	std::ranges::transform(app_id, app_id.begin(), [](unsigned char c) { return std::tolower(c); });
	from_client(app_id);
	return r;
}

static void show_icon(struct wb_toplevel *t, wb::CairoSurface icon) {
	if (t->frame)
		t->frame->set_icon(icon.get());  /* (borrowed: t->icon keeps it) */
	t->icon = std::move(icon);
}

void toplevel_update_icon(struct wb_toplevel *t) {
	wb::StallScope timing("window-icon");
	t->icon_waiting = 0;
	if (t->client_icon) {
		t->icon_wanted = {};
		show_icon(t, t->client_icon);  /* (another reference) */
		return;
	}
	wb::IconRequest r = icon_request(t);
	/* Found in the background: meanwhile the placeholder, or what the same
	 * names gave before (a reconfigure, another size). */
	bool same = r.names == t->icon_wanted.names;
	t->icon_wanted = std::move(r);
	std::optional<wb::CairoSurface> known = wb::CairoSurface();
	if (!t->icon_wanted.names.empty() && t->server->window_icons)
		known = t->server->window_icons->get(t->icon_wanted);
	static uint64_t asked = 0;
	t->icon_waiting = known ? 0 : ++asked;
	show_icon(t, known ? std::move(*known) : same ? t->icon : wb::CairoSurface());
}

void window_icon_found(struct wb_server *server) {
	std::vector<struct wb_toplevel *> waiting;
	struct wb_toplevel *t;
	wl_list_for_each(t, &server->toplevels, link)
		if (t->icon_waiting != 0)
			waiting.push_back(t);
	/* The longest waiting first: a program that keeps naming others for its
	 * windows goes to the back each time. */
	std::ranges::sort(waiting, {}, &wb_toplevel::icon_waiting);
	for (struct wb_toplevel *w : waiting) {
		/* (an answer not there yet: looked for now, if it wasn't) */
		if (std::optional<wb::CairoSurface> known = server->window_icons->get(w->icon_wanted)) {
			w->icon_waiting = 0;
			show_icon(w, std::move(*known));
		}
	}
}

void toplevel_free_icon(struct wb_toplevel *t) {
	if (t->frame)
		t->frame->set_icon(nullptr);
	t->icon.reset();
	t->client_icon.reset();
	t->icon_waiting = 0;
}

/* A copy of an ARGB8888/XRGB8888 buffer as a Cairo surface, or nullptr. */
static wb::CairoSurface surface_from_buffer(struct wlr_buffer *buffer) {
	void *data = nullptr;
	uint32_t format = 0;
	size_t stride = 0;
	if (!wlr_buffer_begin_data_ptr_access(buffer, WLR_BUFFER_DATA_PTR_ACCESS_READ,
			&data, &format, &stride))
		return {};
	wb::CairoSurface s;
	/* An icon is small: refuse anything absurd (and anything Cairo can't
	 * allocate), rather than copying into a surface that isn't there. */
	bool sane = buffer->width > 0 && buffer->height > 0 &&
			buffer->width <= 1024 && buffer->height <= 1024 &&
			stride >= static_cast<size_t>(buffer->width) * 4;
	if (sane && (format == DRM_FORMAT_ARGB8888 || format == DRM_FORMAT_XRGB8888)) {
		s = wb::CairoSurface::adopt(cairo_image_surface_create(CAIRO_FORMAT_ARGB32,
				buffer->width, buffer->height));
		if (cairo_surface_status(s.get()) != CAIRO_STATUS_SUCCESS) {
			wlr_buffer_end_data_ptr_access(buffer);
			return {};
		}
		unsigned char *dst = cairo_image_surface_get_data(s.get());
		int dst_stride = cairo_image_surface_get_stride(s.get());
		for (int y = 0; y < buffer->height; y++) {
			auto *row = reinterpret_cast<uint32_t *>(dst + y * dst_stride);
			std::memcpy(row, static_cast<unsigned char *>(data) + y * stride,
					static_cast<size_t>(buffer->width) * 4);
			if (format == DRM_FORMAT_XRGB8888)
				for (int x = 0; x < buffer->width; x++)
					row[x] |= 0xff000000u;
		}
		cairo_surface_mark_dirty(s.get());
	}
	wlr_buffer_end_data_ptr_access(buffer);
	return s;
}

static void set_icon(struct wb_server *server, void *data) {
	auto *event = static_cast<struct wlr_xdg_toplevel_icon_manager_v1_set_icon_event *>(data);
	struct wb_toplevel *t = nullptr, *it;
	wl_list_for_each(it, &server->toplevels, link)
		if (it->kind == wb_view_kind::Xdg && it->xdg_toplevel == event->toplevel)
			t = it;
	if (t == nullptr)
		return;
	t->client_icon.reset();
	t->client_icon_name.clear();
	if (struct wlr_xdg_toplevel_icon_v1 *icon = event->icon) {
		if (icon->name != nullptr)
			t->client_icon_name = icon->name;
		/* The buffer nearest the size we draw at (scale applied). */
		int want = icon_size(t);
		struct wlr_xdg_toplevel_icon_v1_buffer *best = nullptr, *b;
		int best_d = 0;
		wl_list_for_each(b, &icon->buffers, link) {
			int d = std::abs(b->buffer->width - want);
			if (best == nullptr || d < best_d) {
				best = b;
				best_d = d;
			}
		}
		if (best != nullptr)
			t->client_icon = surface_from_buffer(best->buffer);
	}
	toplevel_update_icon(t);
}

/* xdg-toplevel-tag: windows' stable tags, for rules and IPC. */
#if WLR_CHECK_VERSION(0, 20, 0)
static struct wb_toplevel *xdg_window(struct wb_server *server, struct wlr_xdg_toplevel *xdg) {
	struct wb_toplevel *it;
	wl_list_for_each(it, &server->toplevels, link)
		if (it->kind == wb_view_kind::Xdg && it->xdg_toplevel == xdg)
			return it;
	return nullptr;
}
#endif

void init_toplevel_tags(struct wb_server *server) {
#if WLR_CHECK_VERSION(0, 20, 0)
	struct wlr_xdg_toplevel_tag_manager_v1 *m =
			wlr_xdg_toplevel_tag_manager_v1_create(server->wl_display, 1);
	server->set_toplevel_tag.connect(&m->events.set_tag, [server](void *data) {
		auto *e = static_cast<struct wlr_xdg_toplevel_tag_manager_v1_set_tag_event *>(data);
		if (struct wb_toplevel *t = xdg_window(server, e->toplevel))
			t->tag = e->tag ? e->tag : "";
	});
	server->set_toplevel_tag_description.connect(&m->events.set_description,
			[server](void *data) {
		auto *e = static_cast<struct wlr_xdg_toplevel_tag_manager_v1_set_description_event *>(data);
		if (struct wb_toplevel *t = xdg_window(server, e->toplevel))
			t->tag_description = e->description ? e->description : "";
	});
	/* Gone with the display: nothing may listen any more by then. */
	server->toplevel_tag_destroy.connect(&m->events.destroy, [server](void *) {
		server->set_toplevel_tag.disconnect();
		server->set_toplevel_tag_description.disconnect();
		server->toplevel_tag_destroy.disconnect();
	});
#else
	(void) server;
#endif
}

void init_window_icons(struct wb_server *server) {
	server->toplevel_icon_manager =
			wlr_xdg_toplevel_icon_manager_v1_create(server->wl_display, 1);
	int sizes[] = {16, 24, 32, 48, 64};
	wlr_xdg_toplevel_icon_manager_v1_set_sizes(server->toplevel_icon_manager,
			sizes, sizeof(sizes) / sizeof(sizes[0]));
	server->set_toplevel_icon.connect(&server->toplevel_icon_manager->events.set_icon,
			[server](void *data) { set_icon(server, data); });
}
