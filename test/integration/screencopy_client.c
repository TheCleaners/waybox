/*
 * wlr-screencopy test client: captures the first output once into shared
 * memory and prints "size W H" and "pixel X Y R G B" for the pixel asked
 * for, or "failed" / "no-screencopy".
 *
 *   screencopy_client X Y
 *
 * Or captures one output over and over, as fast as it goes, till its stdin
 * closes; "watching" after the first. Then "color R G B N" for each color
 * seen, in N of the frames, and "frames N":
 *
 *   screencopy_client watch OUTPUT-NAME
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

#include "wlr-screencopy-unstable-v1-client-protocol.h"

static struct wl_shm *shm;
static struct wl_output *output;
static const char *watched;  /* (its name) */
static struct zwlr_screencopy_manager_v1 *manager;
static uint32_t fmt, width, height, stride;
static int have_shm_format, buffer_done, done;
static void *pixels;
static struct wl_buffer *buffer;
static struct zwlr_screencopy_frame_v1 *frame;

static void f_buffer(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t format,
		uint32_t w, uint32_t h, uint32_t s) {
	fmt = format;
	width = w;
	height = h;
	stride = s;
	have_shm_format = 1;
}
static void f_flags(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t flags) {}
static void f_ready(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t hi, uint32_t lo,
		uint32_t ns) {
	done = 1;
}
static void f_failed(void *d, struct zwlr_screencopy_frame_v1 *f) {
	if (watched != NULL) {  /* (the output changing just then: the next) */
		done = -1;
		return;
	}
	printf("failed\n");
	exit(1);
}
static void f_damage(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t x, uint32_t y,
		uint32_t w, uint32_t h) {}
static void f_dmabuf(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t format,
		uint32_t w, uint32_t h) {}
static void f_buffer_done(void *d, struct zwlr_screencopy_frame_v1 *f) {
	buffer_done = 1;
}
static const struct zwlr_screencopy_frame_v1_listener frame_listener = {
	.buffer = f_buffer, .flags = f_flags, .ready = f_ready, .failed = f_failed,
	.damage = f_damage, .linux_dmabuf = f_dmabuf, .buffer_done = f_buffer_done,
};

static void o_geometry(void *d, struct wl_output *o, int32_t x, int32_t y, int32_t pw,
		int32_t ph, int32_t sub, const char *make, const char *model, int32_t tr) {}
static void o_mode(void *d, struct wl_output *o, uint32_t flags, int32_t w, int32_t h,
		int32_t refresh) {}
static void o_done(void *d, struct wl_output *o) {}
static void o_scale(void *d, struct wl_output *o, int32_t scale) {}
static void o_name(void *d, struct wl_output *o, const char *name) {
	if (strcmp(name, watched) == 0)
		output = o;
}
static void o_description(void *d, struct wl_output *o, const char *text) {}
static const struct wl_output_listener output_listener = {
	.geometry = o_geometry, .mode = o_mode, .done = o_done, .scale = o_scale,
	.name = o_name, .description = o_description,
};

static void reg_global(void *d, struct wl_registry *r, uint32_t name,
		const char *iface, uint32_t version) {
	if (strcmp(iface, wl_shm_interface.name) == 0)
		shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
	else if (strcmp(iface, wl_output_interface.name) == 0 && watched != NULL)
		wl_output_add_listener(wl_registry_bind(r, name, &wl_output_interface, 4),
				&output_listener, NULL);
	else if (strcmp(iface, wl_output_interface.name) == 0 && output == NULL)
		output = wl_registry_bind(r, name, &wl_output_interface, 1);
	else if (strcmp(iface, zwlr_screencopy_manager_v1_interface.name) == 0)
		manager = wl_registry_bind(r, name, &zwlr_screencopy_manager_v1_interface,
				version < 3 ? version : 3);
}
static void reg_remove(void *d, struct wl_registry *r, uint32_t name) {}
static const struct wl_registry_listener reg_listener = {
	.global = reg_global, .global_remove = reg_remove,
};

static struct wl_buffer *make_buffer(size_t size) {
	char name[] = "/tmp/wb-screencopy-XXXXXX";
	int fd = mkstemp(name);
	if (fd < 0)
		exit(1);
	unlink(name);
	if (ftruncate(fd, (off_t) size) < 0)
		exit(1);
	pixels = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (pixels == MAP_FAILED)
		exit(1);
	struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, (int32_t) size);
	struct wl_buffer *b = wl_shm_pool_create_buffer(pool, 0, (int32_t) width,
			(int32_t) height, (int32_t) stride, fmt);
	wl_shm_pool_destroy(pool);
	close(fd);
	return b;
}

#define MAX_COLORS 64
static struct { uint32_t rgb; int frames, last; } colors[MAX_COLORS];
static int num_colors;

static void count_colors(int nth) {
	int swap = fmt == WL_SHM_FORMAT_XBGR8888 || fmt == WL_SHM_FORMAT_ABGR8888;
	uint32_t before = 0xffffffff;
	for (uint32_t y = 0; y < height; y++) {
		const uint32_t *row = (const uint32_t *) ((char *) pixels + (size_t) y * stride);
		for (uint32_t x = 0; x < width; x++) {
			uint32_t c = row[x] & 0xffffff;
			if (c == before)
				continue;
			before = c;
			if (swap)
				c = (c & 0xff) << 16 | (c & 0xff00) | c >> 16;
			int i = 0;
			while (i < num_colors && colors[i].rgb != c)
				i++;
			if (i == MAX_COLORS)
				continue;  /* (enough to tell) */
			if (i == num_colors) {
				colors[num_colors++].rgb = c;
				colors[i].last = -1;
			}
			if (colors[i].last != nth) {
				colors[i].last = nth;
				colors[i].frames++;
			}
		}
	}
}

static int watch(struct wl_display *display) {
	uint32_t w = 0, h = 0;
	int frames = 0;
	size_t size = 0;
	struct pollfd in = {.fd = STDIN_FILENO, .events = POLLIN};
	while (poll(&in, 1, 0) == 0) {
		buffer_done = done = 0;
		frame = zwlr_screencopy_manager_v1_capture_output(manager, 0, output);
		zwlr_screencopy_frame_v1_add_listener(frame, &frame_listener, NULL);
		while (!buffer_done && !done)
			if (wl_display_dispatch(display) < 0)
				return 1;
		if (buffer_done && !done) {
			if (w != width || h != height) {
				if (buffer != NULL) {
					wl_buffer_destroy(buffer);
					munmap(pixels, size);
				}
				size = (size_t) stride * height;
				buffer = make_buffer(size);
				w = width;
				h = height;
			}
			zwlr_screencopy_frame_v1_copy(frame, buffer);
			while (!done)
				if (wl_display_dispatch(display) < 0)
					return 1;
		}
		zwlr_screencopy_frame_v1_destroy(frame);
		if (done < 0)
			continue;
		count_colors(frames);
		if (frames++ == 0) {
			printf("watching\n");
			fflush(stdout);
		}
	}
	for (int i = 0; i < num_colors; i++)
		printf("color %u %u %u %d\n", colors[i].rgb >> 16, colors[i].rgb >> 8 & 0xff,
				colors[i].rgb & 0xff, colors[i].frames);
	printf("frames %d\n", frames);
	return 0;
}

int main(int argc, char **argv) {
	if (argc > 2 && strcmp(argv[1], "watch") == 0)
		watched = argv[2];
	int px = argc > 2 ? atoi(argv[1]) : 0, py = argc > 2 ? atoi(argv[2]) : 0;
	struct wl_display *display = wl_display_connect(NULL);
	if (!display)
		return 1;
	struct wl_registry *reg = wl_display_get_registry(display);
	wl_registry_add_listener(reg, &reg_listener, NULL);
	wl_display_roundtrip(display);
	if (manager == NULL) {
		printf("no-screencopy\n");
		return 1;
	}
	if (watched != NULL)
		wl_display_roundtrip(display);  /* (the outputs' names) */
	if (!shm || !output)
		return 1;
	if (watched != NULL)
		return watch(display);
	frame = zwlr_screencopy_manager_v1_capture_output(manager, 0, output);
	zwlr_screencopy_frame_v1_add_listener(frame, &frame_listener, NULL);
	while (!buffer_done && wl_display_dispatch(display) >= 0) {
	}
	if (!have_shm_format)
		return 1;
	buffer = make_buffer((size_t) stride * height);
	zwlr_screencopy_frame_v1_copy(frame, buffer);
	while (!done && wl_display_dispatch(display) >= 0) {
	}
	printf("size %u %u\n", width, height);
	if (px >= 0 && py >= 0 && (uint32_t) px < width && (uint32_t) py < height) {
		/* XRGB/ARGB8888 (little-endian: B G R A in memory). */
		uint8_t *p = (uint8_t *) pixels + (size_t) py * stride + (size_t) px * 4;
		if (fmt == WL_SHM_FORMAT_XBGR8888 || fmt == WL_SHM_FORMAT_ABGR8888)
			printf("pixel %d %d %u %u %u\n", px, py, p[0], p[1], p[2]);
		else
			printf("pixel %d %d %u %u %u\n", px, py, p[2], p[1], p[0]);
	}
	fflush(stdout);
	return 0;
}
