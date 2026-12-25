/*
 * Input and window-state test client: windows and layer surfaces by name,
 * and what each is told. Commands on stdin, each answered "ok":
 *   top NAME W H [ssd]         a window (app_id NAME); ssd: with Waybox's frame
 *   fsfirst NAME W H OUTPUT    a window that asks for fullscreen there before
 *                              it opens
 *   max|unmax|fs|unfs NAME     asks for that state (fs NAME OUTPUT: there)
 *   inhibit NAME               makes an idle inhibitor on it
 *   taskbar                    from now on says which monitors windows are on
 *   size NAME W H              draws itself at another size
 *   late NAME | answer NAME    configures left unanswered (it goes on drawing
 *                              as it was), then the last one answered
 *   unmap NAME | remap NAME    hides it (a null buffer), shows it again at the
 *                              size it was made with
 *   deco NAME csd|ssd          asks for its own frame, or Waybox's
 *   sync                       just "ok" (what was sent before has come)
 *   layer NAME LAYER KB W H [OUTPUT]  a layer surface, centered (LAYER: 0 background,
 *                              1 bottom, 2 top, 3 overlay; KB, its keyboard
 *                              interactivity: 0 none, 1 exclusive, 2 on demand)
 *   kb NAME KB | setlayer NAME LAYER | destroy NAME
 * Prints "conf NAME WxH[ max][ fs]" (a window's configure), "kenter NAME", "kleave NAME", "key NAME CODE down|up",
 * "enter APP_ID OUTPUT" and "leave APP_ID OUTPUT" (taskbar), "gone OUTPUT",
 * "btn NAME CODE down|up", "touch NAME" (if the seat has a touchscreen).
 */
#define _GNU_SOURCE
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

#include "foreign_toplevel-client-protocol.h"
#include "idle-inhibit-unstable-v1-client-protocol.h"
#include "xdg-decoration-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"

static struct wl_display *display;
static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct wl_seat *seat;
static struct xdg_wm_base *wm_base;
static struct zwlr_layer_shell_v1 *layer_shell;
static struct zxdg_decoration_manager_v1 *decorations;
static struct zwp_idle_inhibit_manager_v1 *inhibit_manager;
static struct wl_registry *registry;
static uint32_t taskbar_global;
static struct { struct wl_output *output; uint32_t global; char name[32]; } outputs[8];
static int num_outputs;

struct win {
	char name[32];
	struct wl_surface *surface;
	struct xdg_surface *xs;
	struct xdg_toplevel *tl;
	struct zwlr_layer_surface_v1 *ls;
	struct zxdg_toplevel_decoration_v1 *deco;
	int own_w, own_h;  /* the size it was made with */
	int w, h;
	int hidden, late;
	uint32_t unanswered;  /* a configure's serial */
};
static struct win wins[64];
static int num_wins;
static const char *key_on = "?", *pointer_on = "?";

static struct win *by_name(const char *n) {
	for (int i = 0; i < num_wins; i++)
		if (wins[i].surface != NULL && strcmp(wins[i].name, n) == 0)
			return &wins[i];
	return NULL;
}
static const char *name_of(struct wl_surface *s) {
	for (int i = 0; i < num_wins; i++)
		if (s != NULL && wins[i].surface == s)
			return wins[i].name;
	return "?";
}

static void draw(struct win *w) {
	size_t stride = (size_t) w->w * 4, size = stride * (size_t) w->h;
	int fd = memfd_create("buf", MFD_CLOEXEC);
	if (fd < 0 || ftruncate(fd, (off_t) size) < 0)
		exit(1);
	void *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (data == MAP_FAILED)
		exit(1);
	memset(data, 0xc0, size);  /* (light gray) */
	munmap(data, size);
	struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, (int32_t) size);
	struct wl_buffer *b = wl_shm_pool_create_buffer(pool, 0, w->w, w->h, (int32_t) stride,
			WL_SHM_FORMAT_XRGB8888);
	wl_shm_pool_destroy(pool);
	close(fd);
	wl_surface_attach(w->surface, b, 0, 0);
	wl_surface_commit(w->surface);
}

static void xs_configure(void *d, struct xdg_surface *xs, uint32_t serial) {
	struct win *w = d;
	if (w->late) {
		w->unanswered = serial;
		return;
	}
	xdg_surface_ack_configure(xs, serial);
	if (!w->hidden)
		draw(w);
}
static const struct xdg_surface_listener xs_listener = {.configure = xs_configure};
static void tl_configure(void *d, struct xdg_toplevel *t, int32_t w, int32_t h, struct wl_array *s) {
	struct win *n = d;
	int max = 0, fs = 0;
	uint32_t *state;
	wl_array_for_each(state, s) {
		max |= *state == XDG_TOPLEVEL_STATE_MAXIMIZED;
		fs |= *state == XDG_TOPLEVEL_STATE_FULLSCREEN;
	}
	if (w > 0 && h > 0 && !n->late) {
		n->w = w;
		n->h = h;
	}
	printf("conf %s %dx%d%s%s\n", n->name, w, h, max ? " max" : "", fs ? " fs" : "");
}
static void tl_close(void *d, struct xdg_toplevel *t) {}
static const struct xdg_toplevel_listener tl_listener = {
	.configure = tl_configure, .close = tl_close,
};
static void ls_configure(void *d, struct zwlr_layer_surface_v1 *l, uint32_t serial, uint32_t w,
		uint32_t h) {
	zwlr_layer_surface_v1_ack_configure(l, serial);
	draw(d);
}
static void ls_closed(void *d, struct zwlr_layer_surface_v1 *l) {}
static const struct zwlr_layer_surface_v1_listener ls_listener = {
	.configure = ls_configure, .closed = ls_closed,
};
static void wm_ping(void *d, struct xdg_wm_base *b, uint32_t serial) { xdg_wm_base_pong(b, serial); }
static const struct xdg_wm_base_listener wm_listener = {.ping = wm_ping};

static void k_keymap(void *d, struct wl_keyboard *k, uint32_t f, int32_t fd, uint32_t size) { close(fd); }
static void k_enter(void *d, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s,
		struct wl_array *keys) {
	key_on = name_of(s);
	printf("kenter %s\n", key_on);
}
static void k_leave(void *d, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s) {
	printf("kleave %s\n", name_of(s));
}
static void k_key(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t time, uint32_t key,
		uint32_t state) {
	printf("key %s %u %s\n", key_on, key, state ? "down" : "up");
}
static void k_modifiers(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t dep,
		uint32_t lat, uint32_t lock, uint32_t group) {}
static void k_repeat(void *d, struct wl_keyboard *k, int32_t rate, int32_t delay) {}
static const struct wl_keyboard_listener k_listener = {
	k_keymap, k_enter, k_leave, k_key, k_modifiers, k_repeat,
};
static void p_enter(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *s,
		wl_fixed_t x, wl_fixed_t y) {
	pointer_on = name_of(s);
}
static void p_leave(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *s) {}
static void p_motion(void *d, struct wl_pointer *p, uint32_t time, wl_fixed_t x, wl_fixed_t y) {}
static void p_button(void *d, struct wl_pointer *p, uint32_t serial, uint32_t time, uint32_t button,
		uint32_t state) {
	printf("btn %s %u %s\n", pointer_on, button, state ? "down" : "up");
}
static void p_axis(void *d, struct wl_pointer *p, uint32_t time, uint32_t axis, wl_fixed_t v) {}
static const struct wl_pointer_listener p_listener = {
	.enter = p_enter, .leave = p_leave, .motion = p_motion, .button = p_button, .axis = p_axis,
};

static void t_down(void *d, struct wl_touch *t, uint32_t serial, uint32_t time,
		struct wl_surface *s, int32_t id, wl_fixed_t x, wl_fixed_t y) {
	printf("touch %s\n", name_of(s));
}
static void t_up(void *d, struct wl_touch *t, uint32_t serial, uint32_t time, int32_t id) {}
static void t_motion(void *d, struct wl_touch *t, uint32_t time, int32_t id, wl_fixed_t x,
		wl_fixed_t y) {}
static void t_frame(void *d, struct wl_touch *t) {}
static void t_cancel(void *d, struct wl_touch *t) {}
static const struct wl_touch_listener t_listener = {
	.down = t_down, .up = t_up, .motion = t_motion, .frame = t_frame, .cancel = t_cancel,
};
static void s_capabilities(void *d, struct wl_seat *s, uint32_t caps) {
	static int have_touch;
	if ((caps & WL_SEAT_CAPABILITY_TOUCH) != 0 && !have_touch) {
		have_touch = 1;
		wl_touch_add_listener(wl_seat_get_touch(s), &t_listener, NULL);
	}
}
static const struct wl_seat_listener s_listener = {.capabilities = s_capabilities};

static void o_geometry(void *d, struct wl_output *o, int32_t x, int32_t y, int32_t pw, int32_t ph,
		int32_t sub, const char *make, const char *model, int32_t transform) {}
static void o_mode(void *d, struct wl_output *o, uint32_t f, int32_t w, int32_t h, int32_t r) {}
static void o_done(void *d, struct wl_output *o) {}
static void o_scale(void *d, struct wl_output *o, int32_t s) {}
static void o_name(void *d, struct wl_output *o, const char *name) {
	snprintf(d, sizeof outputs[0].name, "%s", name);
}
static void o_description(void *d, struct wl_output *o, const char *s) {}
static const struct wl_output_listener o_listener = {
	o_geometry, o_mode, o_done, o_scale, o_name, o_description,
};
/* (the last by that name: switched off and on, a monitor is a new one) */
static struct wl_output *output_by_name(const char *name) {
	for (int i = num_outputs - 1; i >= 0; i--)
		if (name[0] != '\0' && strcmp(outputs[i].name, name) == 0)
			return outputs[i].output;
	return NULL;
}
static const char *output_name(struct wl_output *o) {
	for (int i = 0; i < num_outputs; i++)
		if (outputs[i].output == o)
			return outputs[i].name;
	return "?";
}

/* The taskbar's: each window's app id kept as its handle's data. */
static void f_title(void *d, struct zwlr_foreign_toplevel_handle_v1 *f, const char *s) {}
static void f_app_id(void *d, struct zwlr_foreign_toplevel_handle_v1 *f, const char *s) {
	snprintf(d, 32, "%s", s);
}
static void f_enter(void *d, struct zwlr_foreign_toplevel_handle_v1 *f, struct wl_output *o) {
	printf("enter %s %s\n", (char *) d, output_name(o));
}
static void f_leave(void *d, struct zwlr_foreign_toplevel_handle_v1 *f, struct wl_output *o) {
	printf("leave %s %s\n", (char *) d, output_name(o));
}
static void f_state(void *d, struct zwlr_foreign_toplevel_handle_v1 *f, struct wl_array *a) {}
static void f_done(void *d, struct zwlr_foreign_toplevel_handle_v1 *f) {}
static const struct zwlr_foreign_toplevel_handle_v1_listener f_listener = {
	f_title, f_app_id, f_enter, f_leave, f_state, f_done, f_done,
};
static void fm_toplevel(void *d, struct zwlr_foreign_toplevel_manager_v1 *m,
		struct zwlr_foreign_toplevel_handle_v1 *f) {
	static char app_ids[64][32];
	static int n;
	zwlr_foreign_toplevel_handle_v1_add_listener(f, &f_listener, app_ids[n++ % 64]);
}
static void fm_finished(void *d, struct zwlr_foreign_toplevel_manager_v1 *m) {}
static const struct zwlr_foreign_toplevel_manager_v1_listener fm_listener = {
	fm_toplevel, fm_finished,
};

static void reg_global(void *d, struct wl_registry *r, uint32_t name, const char *iface,
		uint32_t version) {
	if (strcmp(iface, wl_compositor_interface.name) == 0) {
		compositor = wl_registry_bind(r, name, &wl_compositor_interface, 4);
	} else if (strcmp(iface, wl_shm_interface.name) == 0) {
		shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
	} else if (strcmp(iface, wl_seat_interface.name) == 0) {
		seat = wl_registry_bind(r, name, &wl_seat_interface, 1);
		wl_seat_add_listener(seat, &s_listener, NULL);
		wl_keyboard_add_listener(wl_seat_get_keyboard(seat), &k_listener, NULL);
		wl_pointer_add_listener(wl_seat_get_pointer(seat), &p_listener, NULL);
	} else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
		wm_base = wl_registry_bind(r, name, &xdg_wm_base_interface, 1);
		xdg_wm_base_add_listener(wm_base, &wm_listener, NULL);
	} else if (strcmp(iface, wl_output_interface.name) == 0 && num_outputs < 8 && version >= 4) {
		outputs[num_outputs].output = wl_registry_bind(r, name, &wl_output_interface, 4);
		wl_output_add_listener(outputs[num_outputs].output, &o_listener, outputs[num_outputs].name);
		outputs[num_outputs].global = name;
		num_outputs++;
	} else if (strcmp(iface, zwlr_foreign_toplevel_manager_v1_interface.name) == 0) {
		taskbar_global = name;
	} else if (strcmp(iface, zwp_idle_inhibit_manager_v1_interface.name) == 0) {
		inhibit_manager = wl_registry_bind(r, name, &zwp_idle_inhibit_manager_v1_interface, 1);
	} else if (strcmp(iface, zxdg_decoration_manager_v1_interface.name) == 0) {
		decorations = wl_registry_bind(r, name, &zxdg_decoration_manager_v1_interface, 1);
	} else if (strcmp(iface, zwlr_layer_shell_v1_interface.name) == 0) {
		layer_shell = wl_registry_bind(r, name, &zwlr_layer_shell_v1_interface, 4);
	}
}
static void reg_remove(void *d, struct wl_registry *r, uint32_t name) {
	for (int i = 0; i < num_outputs; i++)
		if (outputs[i].global == name)
			printf("gone %s\n", outputs[i].name);
}
static const struct wl_registry_listener reg_listener = {
	.global = reg_global, .global_remove = reg_remove,
};

static struct win *new_win(const char *name, int w, int h) {
	if (num_wins == (int) (sizeof wins / sizeof wins[0]))
		exit(1);
	struct win *n = &wins[num_wins++];
	snprintf(n->name, sizeof n->name, "%s", name);
	n->own_w = n->w = w;
	n->own_h = n->h = h;
	n->surface = wl_compositor_create_surface(compositor);
	return n;
}

static void run(const char *line) {
	char cmd[16] = "", name[32] = "";
	int a = 0, b = 0, c = 0, e = 0;
	int ssd = strstr(line, " ssd") != NULL;
	sscanf(line, "%15s %31s %d %d %d %d", cmd, name, &a, &b, &c, &e);
	char on[32] = "";
	if (strcmp(cmd, "layer") == 0)
		sscanf(line, "%*s %*s %*d %*d %*d %*d %31s", on);
	else if (strcmp(cmd, "fs") == 0)
		sscanf(line, "%*s %*s %31s", on);
	else if (strcmp(cmd, "fsfirst") == 0)
		sscanf(line, "%*s %*s %*d %*d %31s", on);
	struct win *w = by_name(name);
	if (strcmp(cmd, "top") == 0 || strcmp(cmd, "fsfirst") == 0) {
		w = new_win(name, a, b);
		w->xs = xdg_wm_base_get_xdg_surface(wm_base, w->surface);
		xdg_surface_add_listener(w->xs, &xs_listener, w);
		w->tl = xdg_surface_get_toplevel(w->xs);
		xdg_toplevel_add_listener(w->tl, &tl_listener, w);
		xdg_toplevel_set_app_id(w->tl, name);
		if (on[0] != '\0')
			xdg_toplevel_set_fullscreen(w->tl, output_by_name(on));
		if (ssd) {
			w->deco = zxdg_decoration_manager_v1_get_toplevel_decoration(decorations, w->tl);
			zxdg_toplevel_decoration_v1_set_mode(w->deco,
					ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
		}
		wl_surface_commit(w->surface);
	} else if (strcmp(cmd, "layer") == 0) {
		w = new_win(name, c, e);
		w->ls = zwlr_layer_shell_v1_get_layer_surface(layer_shell, w->surface, output_by_name(on),
				(uint32_t) a, name);
		zwlr_layer_surface_v1_add_listener(w->ls, &ls_listener, w);
		zwlr_layer_surface_v1_set_size(w->ls, (uint32_t) c, (uint32_t) e);
		zwlr_layer_surface_v1_set_keyboard_interactivity(w->ls, (uint32_t) b);
		wl_surface_commit(w->surface);
	} else if (strcmp(cmd, "sync") == 0) {
	} else if (strcmp(cmd, "taskbar") == 0) {
		zwlr_foreign_toplevel_manager_v1_add_listener(wl_registry_bind(registry, taskbar_global,
				&zwlr_foreign_toplevel_manager_v1_interface, 1), &fm_listener, NULL);
	} else if (w == NULL) {
		printf("no %s\n", name);
	} else if (strcmp(cmd, "kb") == 0) {
		zwlr_layer_surface_v1_set_keyboard_interactivity(w->ls, (uint32_t) a);
		wl_surface_commit(w->surface);
	} else if (strcmp(cmd, "setlayer") == 0) {
		zwlr_layer_surface_v1_set_layer(w->ls, (uint32_t) a);
		wl_surface_commit(w->surface);
	} else if (strcmp(cmd, "max") == 0) {
		xdg_toplevel_set_maximized(w->tl);
	} else if (strcmp(cmd, "unmax") == 0) {
		xdg_toplevel_unset_maximized(w->tl);
	} else if (strcmp(cmd, "fs") == 0) {
		xdg_toplevel_set_fullscreen(w->tl, output_by_name(on));
	} else if (strcmp(cmd, "inhibit") == 0) {
		zwp_idle_inhibit_manager_v1_create_inhibitor(inhibit_manager, w->surface);
	} else if (strcmp(cmd, "unfs") == 0) {
		xdg_toplevel_unset_fullscreen(w->tl);
	} else if (strcmp(cmd, "size") == 0) {
		w->w = a;
		w->h = b;
		draw(w);
	} else if (strcmp(cmd, "late") == 0) {
		w->late = 1;
	} else if (strcmp(cmd, "answer") == 0) {
		w->late = 0;
		if (w->unanswered != 0)
			xdg_surface_ack_configure(w->xs, w->unanswered);
		w->unanswered = 0;
	} else if (strcmp(cmd, "unmap") == 0) {
		w->hidden = 1;
		wl_surface_attach(w->surface, NULL, 0, 0);
		wl_surface_commit(w->surface);
	} else if (strcmp(cmd, "remap") == 0) {
		w->hidden = 0;
		w->w = w->own_w;
		w->h = w->own_h;
		if (w->tl != NULL)
			xdg_toplevel_set_app_id(w->tl, name);  /* (hidden, it lost it) */
		else
			zwlr_layer_surface_v1_set_size(w->ls, (uint32_t) w->w, (uint32_t) w->h);
		wl_surface_commit(w->surface);  /* (its first again: no buffer yet) */
	} else if (strcmp(cmd, "deco") == 0 && w->deco != NULL) {
		zxdg_toplevel_decoration_v1_set_mode(w->deco, ssd ?
				ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE :
				ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE);
	} else if (strcmp(cmd, "destroy") == 0) {
		if (w->deco != NULL)
			zxdg_toplevel_decoration_v1_destroy(w->deco);
		if (w->tl != NULL)
			xdg_toplevel_destroy(w->tl);
		if (w->xs != NULL)
			xdg_surface_destroy(w->xs);
		if (w->ls != NULL)
			zwlr_layer_surface_v1_destroy(w->ls);
		wl_surface_destroy(w->surface);
		w->surface = NULL;
	}
}

int main(void) {
	setvbuf(stdout, NULL, _IOLBF, 0);
	display = wl_display_connect(NULL);
	if (display == NULL)
		return 1;
	registry = wl_display_get_registry(display);
	wl_registry_add_listener(registry, &reg_listener, NULL);
	wl_display_roundtrip(display);
	wl_display_roundtrip(display);  /* (what the seat has) */
	if (compositor == NULL || shm == NULL || seat == NULL || wm_base == NULL || layer_shell == NULL)
		return 1;
	printf("ready\n");
	struct pollfd fds[2] = {
		{.fd = wl_display_get_fd(display), .events = POLLIN},
		{.fd = STDIN_FILENO, .events = POLLIN},
	};
	char line[128];
	setvbuf(stdin, NULL, _IONBF, 0);  /* (poll sees what's left) */
	for (;;) {
		wl_display_flush(display);
		if (poll(fds, 2, -1) < 0)
			return 1;
		if (fds[0].revents != 0 && wl_display_dispatch(display) < 0)
			return 1;
		if (fds[1].revents != 0) {
			if (fgets(line, sizeof line, stdin) == NULL)
				return 0;
			run(line);
			/* (twice: the configure, then the buffer that maps it) */
			if (wl_display_roundtrip(display) < 0 || wl_display_roundtrip(display) < 0)
				return 1;
			printf("ok\n");
		}
	}
}
