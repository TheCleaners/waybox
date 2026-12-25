/*
 * Idle-inhibit test client: shows a small layer surface, then reads commands on
 * stdin: "new" makes an idle inhibitor (printed as "made N"), "del N"
 * destroys inhibitor N. Prints "ready" once connected.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

#include "idle-inhibit-unstable-v1-client-protocol.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"

static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct zwlr_layer_shell_v1 *layer_shell;
static struct wl_surface *surface;
static struct zwp_idle_inhibit_manager_v1 *manager;
static struct zwp_idle_inhibitor_v1 *inhibitors[16];
static int count;

static void reg_global(void *d, struct wl_registry *r, uint32_t name,
		const char *iface, uint32_t version) {
	if (strcmp(iface, wl_compositor_interface.name) == 0)
		compositor = wl_registry_bind(r, name, &wl_compositor_interface, 4);
	else if (strcmp(iface, wl_shm_interface.name) == 0)
		shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
	else if (strcmp(iface, zwlr_layer_shell_v1_interface.name) == 0)
		layer_shell = wl_registry_bind(r, name, &zwlr_layer_shell_v1_interface, 1);
	else if (strcmp(iface, zwp_idle_inhibit_manager_v1_interface.name) == 0)
		manager = wl_registry_bind(r, name, &zwp_idle_inhibit_manager_v1_interface, 1);
}
static void reg_remove(void *d, struct wl_registry *r, uint32_t name) {}
static const struct wl_registry_listener reg_listener = {
	.global = reg_global, .global_remove = reg_remove,
};

static void ls_configure(void *d, struct zwlr_layer_surface_v1 *l, uint32_t serial, uint32_t w,
		uint32_t h) {
	zwlr_layer_surface_v1_ack_configure(l, serial);
	int fd = memfd_create("buf", 0);
	if (fd < 0 || ftruncate(fd, 16 * 16 * 4) < 0)
		exit(1);
	struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, 16 * 16 * 4);
	wl_surface_attach(surface, wl_shm_pool_create_buffer(pool, 0, 16, 16, 16 * 4,
			WL_SHM_FORMAT_XRGB8888), 0, 0);
	wl_surface_commit(surface);
	wl_shm_pool_destroy(pool);
	close(fd);
}
static void ls_closed(void *d, struct zwlr_layer_surface_v1 *l) {}
static const struct zwlr_layer_surface_v1_listener ls_listener = {
	.configure = ls_configure, .closed = ls_closed,
};

int main(void) {
	struct wl_display *display = wl_display_connect(NULL);
	if (!display)
		return 1;
	struct wl_registry *reg = wl_display_get_registry(display);
	wl_registry_add_listener(reg, &reg_listener, NULL);
	wl_display_roundtrip(display);
	if (!compositor || !manager || !shm || !layer_shell) {
		fprintf(stderr, "missing globals\n");
		return 1;
	}
	surface = wl_compositor_create_surface(compositor);
	struct zwlr_layer_surface_v1 *ls = zwlr_layer_shell_v1_get_layer_surface(layer_shell,
			surface, NULL, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "inhibit");
	zwlr_layer_surface_v1_add_listener(ls, &ls_listener, NULL);
	zwlr_layer_surface_v1_set_size(ls, 16, 16);
	wl_surface_commit(surface);
	wl_display_roundtrip(display);  /* (the configure) */
	wl_display_roundtrip(display);  /* (then mapped) */
	printf("ready\n");
	fflush(stdout);
	char line[64];
	while (fgets(line, sizeof(line), stdin)) {
		int n;
		if (strncmp(line, "new", 3) == 0 && count < 16) {
			inhibitors[count] = zwp_idle_inhibit_manager_v1_create_inhibitor(manager, surface);
			printf("made %d\n", count++);
		} else if (sscanf(line, "del %d", &n) == 1 && n >= 0 && n < count && inhibitors[n]) {
			zwp_idle_inhibitor_v1_destroy(inhibitors[n]);
			inhibitors[n] = NULL;
			printf("deleted %d\n", n);
		}
		wl_display_roundtrip(display);
		fflush(stdout);
	}
	return 0;
}
