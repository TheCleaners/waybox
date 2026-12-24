/*
 * A recorder: holds one ext-image-copy-capture session, as screen
 * recorders and window sharing do, and captures frames from it on demand.
 *
 *   capture_session_client output          (the first monitor)
 *   capture_session_client window APP_ID   (that window, by its app id)
 *
 * Prints:
 *   constraints W H   (the session's buffer size, each time it's told)
 *   stopped           (the session ended: the compositor stopped it)
 *   no-source         (no such window, or no capture protocol)
 * Commands on stdin, one per line:
 *   frame [X Y]  wait up to two seconds for a frame: "frame R G B" (the
 *                pixel at X Y, the middle if not given), "failed REASON",
 *                or "no-frame" (nothing new to show yet). A frame is asked
 *                for if none is: one that didn't come stays asked for, as
 *                a recorder always has one waiting, and the next "frame"
 *                waits for it
 *   new          a new source and session for the same target
 *   quit
 * Each command is answered "ok" after its own output.
 */
#define _GNU_SOURCE
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

#include "ext-foreign-toplevel-list-v1-client-protocol.h"
#include "ext-image-capture-source-v1-client-protocol.h"
#include "ext-image-copy-capture-v1-client-protocol.h"

static struct wl_display *display;
static struct wl_shm *shm;
static struct wl_output *output;
static struct ext_output_image_capture_source_manager_v1 *output_sources;
static struct ext_foreign_toplevel_image_capture_source_manager_v1 *window_sources;
static struct ext_foreign_toplevel_list_v1 *toplevel_list;
static struct ext_image_copy_capture_manager_v1 *copy_manager;

static const char *want_app_id;
static struct ext_foreign_toplevel_handle_v1 *target;

static struct ext_image_capture_source_v1 *source;
static struct ext_image_copy_capture_session_v1 *session;
static uint32_t width, height, format;
static int have_format, constraints_done;

/* The frame in flight: 0 none, 1 pending, 2 ready, 3 failed. */
static int frame_state;
static uint32_t frame_failure;

static void say(const char *s) {
	printf("%s\n", s);
	fflush(stdout);
}

/* ---- Finding the window ---- */

struct handle_info {
	struct ext_foreign_toplevel_handle_v1 *handle;
	int matches;
};

static void h_closed(void *d, struct ext_foreign_toplevel_handle_v1 *h) {
	struct handle_info *info = d;
	if (target == h)
		target = NULL;
	ext_foreign_toplevel_handle_v1_destroy(h);
	free(info);
}
static void h_done(void *d, struct ext_foreign_toplevel_handle_v1 *h) {
	struct handle_info *info = d;
	if (info->matches)
		target = h;
}
static void h_title(void *d, struct ext_foreign_toplevel_handle_v1 *h, const char *t) {}
static void h_app_id(void *d, struct ext_foreign_toplevel_handle_v1 *h, const char *id) {
	struct handle_info *info = d;
	info->matches = want_app_id != NULL && strcmp(id, want_app_id) == 0;
}
static void h_identifier(void *d, struct ext_foreign_toplevel_handle_v1 *h, const char *id) {}
static const struct ext_foreign_toplevel_handle_v1_listener handle_listener = {
	.closed = h_closed, .done = h_done, .title = h_title, .app_id = h_app_id,
	.identifier = h_identifier,
};

static void l_toplevel(void *d, struct ext_foreign_toplevel_list_v1 *l,
		struct ext_foreign_toplevel_handle_v1 *h) {
	struct handle_info *info = calloc(1, sizeof *info);
	if (info == NULL)
		exit(1);
	info->handle = h;
	ext_foreign_toplevel_handle_v1_add_listener(h, &handle_listener, info);
}
static void l_finished(void *d, struct ext_foreign_toplevel_list_v1 *l) {}
static const struct ext_foreign_toplevel_list_v1_listener list_listener = {
	.toplevel = l_toplevel, .finished = l_finished,
};

/* ---- The session ---- */

static void s_buffer_size(void *d, struct ext_image_copy_capture_session_v1 *s,
		uint32_t w, uint32_t h) {
	width = w;
	height = h;
}
static void s_shm_format(void *d, struct ext_image_copy_capture_session_v1 *s, uint32_t f) {
	if (!have_format || f == WL_SHM_FORMAT_XRGB8888 || f == WL_SHM_FORMAT_ARGB8888) {
		format = f;
		have_format = 1;
	}
}
static void s_dmabuf_device(void *d, struct ext_image_copy_capture_session_v1 *s,
		struct wl_array *dev) {}
static void s_dmabuf_format(void *d, struct ext_image_copy_capture_session_v1 *s,
		uint32_t f, struct wl_array *mods) {}
static void s_done(void *d, struct ext_image_copy_capture_session_v1 *s) {
	constraints_done = 1;
	printf("constraints %u %u\n", width, height);
	fflush(stdout);
}
static void s_stopped(void *d, struct ext_image_copy_capture_session_v1 *s) {
	say("stopped");
}
static const struct ext_image_copy_capture_session_v1_listener session_listener = {
	.buffer_size = s_buffer_size, .shm_format = s_shm_format,
	.dmabuf_device = s_dmabuf_device, .dmabuf_format = s_dmabuf_format,
	.done = s_done, .stopped = s_stopped,
};

static void f_transform(void *d, struct ext_image_copy_capture_frame_v1 *f, uint32_t t) {}
static void f_damage(void *d, struct ext_image_copy_capture_frame_v1 *f, int32_t x,
		int32_t y, int32_t w, int32_t h) {}
static void f_presentation(void *d, struct ext_image_copy_capture_frame_v1 *f,
		uint32_t hi, uint32_t lo, uint32_t ns) {}
static void f_ready(void *d, struct ext_image_copy_capture_frame_v1 *f) {
	frame_state = 2;
}
static void f_failed(void *d, struct ext_image_copy_capture_frame_v1 *f, uint32_t reason) {
	frame_state = 3;
	frame_failure = reason;
}
static const struct ext_image_copy_capture_frame_v1_listener frame_listener = {
	.transform = f_transform, .damage = f_damage, .presentation_time = f_presentation,
	.ready = f_ready, .failed = f_failed,
};

static void drop_frame(void);

static void start_session(void) {
	drop_frame();
	if (session != NULL)
		ext_image_copy_capture_session_v1_destroy(session);
	if (source != NULL)
		ext_image_capture_source_v1_destroy(source);
	session = NULL;
	source = NULL;
	constraints_done = have_format = 0;
	if (want_app_id == NULL) {
		source = ext_output_image_capture_source_manager_v1_create_source(output_sources,
				output);
	} else {
		wl_display_roundtrip(display);  /* (the list up to date) */
		if (target == NULL) {
			say("no-source");
			return;
		}
		source = ext_foreign_toplevel_image_capture_source_manager_v1_create_source(
				window_sources, target);
	}
	session = ext_image_copy_capture_manager_v1_create_session(copy_manager, source, 0);
	ext_image_copy_capture_session_v1_add_listener(session, &session_listener, NULL);
	wl_display_roundtrip(display);
}

static double now(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double) ts.tv_sec + (double) ts.tv_nsec / 1e9;
}

/* The frame asked for, and its buffer. */
static struct ext_image_copy_capture_frame_v1 *frame;
static struct wl_buffer *frame_buffer;
static uint8_t *pixels;
static size_t pixels_size;
static uint32_t frame_w, frame_h;

static void drop_frame(void) {
	if (frame == NULL)
		return;
	ext_image_copy_capture_frame_v1_destroy(frame);
	wl_buffer_destroy(frame_buffer);
	munmap(pixels, pixels_size);
	frame = NULL;
	frame_state = 0;
}

static int ask_for_frame(void) {
	if (session == NULL || !constraints_done || !have_format || width == 0 || height == 0)
		return 0;
	frame_w = width;
	frame_h = height;
	uint32_t stride = frame_w * 4;
	pixels_size = (size_t) stride * frame_h;
	char name[] = "/tmp/wb-capture-session-XXXXXX";
	int fd = mkstemp(name);
	if (fd < 0)
		exit(1);
	unlink(name);
	if (ftruncate(fd, (off_t) pixels_size) < 0)
		exit(1);
	pixels = mmap(NULL, pixels_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (pixels == MAP_FAILED)
		exit(1);
	struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, (int32_t) pixels_size);
	frame_buffer = wl_shm_pool_create_buffer(pool, 0, (int32_t) frame_w, (int32_t) frame_h,
			(int32_t) stride, format);
	wl_shm_pool_destroy(pool);
	close(fd);
	frame = ext_image_copy_capture_session_v1_create_frame(session);
	ext_image_copy_capture_frame_v1_add_listener(frame, &frame_listener, NULL);
	ext_image_copy_capture_frame_v1_attach_buffer(frame, frame_buffer);
	ext_image_copy_capture_frame_v1_damage_buffer(frame, 0, 0, (int32_t) frame_w,
			(int32_t) frame_h);
	ext_image_copy_capture_frame_v1_capture(frame);
	frame_state = 1;
	return 1;
}

static void capture_frame(int px, int py) {
	if (frame == NULL && !ask_for_frame()) {
		say("failed none");
		return;
	}
	double end = now() + 2.0;
	struct pollfd pfd = { .fd = wl_display_get_fd(display), .events = POLLIN };
	while (frame_state == 1) {
		wl_display_flush(display);
		double left = end - now();
		if (left <= 0)
			break;
		if (poll(&pfd, 1, (int) (left * 1000) + 1) > 0 && wl_display_dispatch(display) < 0)
			exit(1);
	}
	if (frame_state == 1) {
		say("no-frame");  /* (still asked for) */
		return;
	}
	if (frame_state == 2) {
		if (px < 0 || py < 0 || (uint32_t) px >= frame_w || (uint32_t) py >= frame_h) {
			px = (int) frame_w / 2;
			py = (int) frame_h / 2;
		}
		/* (A/XRGB8888, little-endian: B G R A in memory.) */
		uint8_t *p = pixels + (size_t) py * frame_w * 4 + (size_t) px * 4;
		printf("frame %u %u %u\n", p[2], p[1], p[0]);
	} else {
		printf("failed %u\n", frame_failure);
	}
	fflush(stdout);
	drop_frame();
}

static void reg_global(void *d, struct wl_registry *r, uint32_t name,
		const char *iface, uint32_t version) {
	if (strcmp(iface, wl_shm_interface.name) == 0)
		shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
	else if (strcmp(iface, wl_output_interface.name) == 0 && output == NULL)
		output = wl_registry_bind(r, name, &wl_output_interface, 1);
	else if (strcmp(iface, ext_output_image_capture_source_manager_v1_interface.name) == 0)
		output_sources = wl_registry_bind(r, name,
				&ext_output_image_capture_source_manager_v1_interface, 1);
	else if (strcmp(iface,
			ext_foreign_toplevel_image_capture_source_manager_v1_interface.name) == 0)
		window_sources = wl_registry_bind(r, name,
				&ext_foreign_toplevel_image_capture_source_manager_v1_interface, 1);
	else if (strcmp(iface, ext_foreign_toplevel_list_v1_interface.name) == 0)
		toplevel_list = wl_registry_bind(r, name, &ext_foreign_toplevel_list_v1_interface, 1);
	else if (strcmp(iface, ext_image_copy_capture_manager_v1_interface.name) == 0)
		copy_manager = wl_registry_bind(r, name,
				&ext_image_copy_capture_manager_v1_interface, 1);
}
static void reg_remove(void *d, struct wl_registry *r, uint32_t name) {}
static const struct wl_registry_listener reg_listener = {
	.global = reg_global, .global_remove = reg_remove,
};

int main(int argc, char **argv) {
	int window = argc == 3 && strcmp(argv[1], "window") == 0;
	if (!window && !(argc == 2 && strcmp(argv[1], "output") == 0)) {
		fprintf(stderr, "usage: %s output | window APP_ID\n", argv[0]);
		return 2;
	}
	want_app_id = window ? argv[2] : NULL;
	display = wl_display_connect(NULL);
	if (!display)
		return 1;
	struct wl_registry *reg = wl_display_get_registry(display);
	wl_registry_add_listener(reg, &reg_listener, NULL);
	wl_display_roundtrip(display);
	if (!shm || !copy_manager || (window ? !window_sources || !toplevel_list
			: !output_sources || !output)) {
		say("no-source");
		return 1;
	}
	if (window) {
		ext_foreign_toplevel_list_v1_add_listener(toplevel_list, &list_listener, NULL);
		wl_display_roundtrip(display);
	}
	start_session();

	struct pollfd fds[2] = {
		{ .fd = wl_display_get_fd(display), .events = POLLIN },
		{ .fd = STDIN_FILENO, .events = POLLIN },
	};
	/* Lines read whole from stdin (several may come in one read). */
	char buf[1024];
	size_t have = 0;
	for (;;) {
		wl_display_flush(display);
		if (poll(fds, 2, -1) < 0)
			break;
		if ((fds[0].revents & (POLLIN | POLLHUP | POLLERR)) && wl_display_dispatch(display) < 0)
			return 1;
		if (!(fds[1].revents & (POLLIN | POLLHUP)))
			continue;
		ssize_t n = read(STDIN_FILENO, buf + have, sizeof buf - 1 - have);
		if (n <= 0)
			break;
		have += (size_t) n;
		buf[have] = '\0';
		char *line = buf, *end;
		int quit = 0;
		while (!quit && (end = strchr(line, '\n')) != NULL) {
			*end = '\0';
			int x = -1, y = -1;
			if (strncmp(line, "frame", 5) == 0) {
				if (sscanf(line + 5, "%d %d", &x, &y) != 2)
					x = y = -1;
				capture_frame(x, y);
			} else if (strncmp(line, "new", 3) == 0) {
				start_session();
			} else if (strncmp(line, "quit", 4) == 0) {
				quit = 1;
				continue;
			}
			say("ok");
			line = end + 1;
		}
		if (quit)
			break;
		have = strlen(line);
		memmove(buf, line, have);
		if (have == sizeof buf - 1)
			have = 0;  /* (a line too long: dropped) */
	}
	wl_display_disconnect(display);
	return 0;
}
