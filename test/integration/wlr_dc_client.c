/*
 * A clipboard manager speaking only zwlr_data_control (as cliphist,
 * clipman and older wl-clipboard do): prints "ready", then "selection
 * TEXT" each time the clipboard changes to text.
 *
 * It keeps the last offer of each selection, as a clipboard manager may,
 * also once the selection is gone (printed "selection-cleared" and
 * "primary-cleared"). On stdin, "read" and "read-primary" read the offer
 * kept: "read TEXT" / "read-primary TEXT" (empty when it gives nothing,
 * its source gone), or "read-none" / "read-primary-none" without one.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wayland-client.h>

#include "wlr-data-control-unstable-v1-client-protocol.h"

static struct wl_display *display;
static struct wl_seat *seat;
static struct zwlr_data_control_manager_v1 *manager;
static int has_text;

static void offer_mime(void *d, struct zwlr_data_control_offer_v1 *o, const char *mime) {
	if (strcmp(mime, "text/plain;charset=utf-8") == 0 || strcmp(mime, "text/plain") == 0)
		has_text = 1;
}
static const struct zwlr_data_control_offer_v1_listener offer_listener = {
	.offer = offer_mime,
};

static void dev_data_offer(void *d, struct zwlr_data_control_device_v1 *dev,
		struct zwlr_data_control_offer_v1 *offer) {
	has_text = 0;
	zwlr_data_control_offer_v1_add_listener(offer, &offer_listener, NULL);
}
static struct zwlr_data_control_offer_v1 *kept_selection, *kept_primary;

/* What `offer` gives as text: up to 255 bytes, waiting up to two seconds. */
static void read_offer(struct zwlr_data_control_offer_v1 *offer, char *buf, size_t size) {
	buf[0] = '\0';
	int fds[2];
	if (pipe(fds) != 0)
		return;
	zwlr_data_control_offer_v1_receive(offer, "text/plain;charset=utf-8", fds[1]);
	close(fds[1]);
	wl_display_flush(display);
	size_t total = 0;
	struct pollfd pfd = { .fd = fds[0], .events = POLLIN };
	while (total < size - 1 && poll(&pfd, 1, 2000) > 0) {
		ssize_t n = read(fds[0], buf + total, size - 1 - total);
		if (n <= 0)
			break;
		total += (size_t) n;
	}
	buf[total] = '\0';
	close(fds[0]);
}

/* A new offer kept in place of the last; none (the selection gone) keeps
 * the last. */
static void keep(struct zwlr_data_control_offer_v1 **kept,
		struct zwlr_data_control_offer_v1 *offer, const char *cleared) {
	if (offer == NULL) {
		printf("%s\n", cleared);
		fflush(stdout);
		return;
	}
	if (*kept != NULL && *kept != offer)
		zwlr_data_control_offer_v1_destroy(*kept);
	*kept = offer;
}

static void dev_selection(void *d, struct zwlr_data_control_device_v1 *dev,
		struct zwlr_data_control_offer_v1 *offer) {
	keep(&kept_selection, offer, "selection-cleared");
	if (offer == NULL || !has_text)
		return;
	char buf[256];
	read_offer(offer, buf, sizeof buf);
	printf("selection %s\n", buf);
	fflush(stdout);
}
static void dev_finished(void *d, struct zwlr_data_control_device_v1 *dev) {}
static void dev_primary(void *d, struct zwlr_data_control_device_v1 *dev,
		struct zwlr_data_control_offer_v1 *offer) {
	keep(&kept_primary, offer, "primary-cleared");
}
static const struct zwlr_data_control_device_v1_listener dev_listener = {
	.data_offer = dev_data_offer, .selection = dev_selection,
	.finished = dev_finished, .primary_selection = dev_primary,
};

static void reg_global(void *d, struct wl_registry *r, uint32_t name,
		const char *iface, uint32_t version) {
	if (strcmp(iface, wl_seat_interface.name) == 0)
		seat = wl_registry_bind(r, name, &wl_seat_interface, 1);
	else if (strcmp(iface, zwlr_data_control_manager_v1_interface.name) == 0)
		manager = wl_registry_bind(r, name, &zwlr_data_control_manager_v1_interface, 2);
}
static void reg_remove(void *d, struct wl_registry *r, uint32_t name) {}
static const struct wl_registry_listener reg_listener = {
	.global = reg_global, .global_remove = reg_remove,
};

int main(void) {
	display = wl_display_connect(NULL);
	if (!display)
		return 1;
	struct wl_registry *reg = wl_display_get_registry(display);
	wl_registry_add_listener(reg, &reg_listener, NULL);
	wl_display_roundtrip(display);
	if (!seat || !manager) {
		printf("no zwlr_data_control_manager_v1\n");
		fflush(stdout);
		return 1;
	}
	struct zwlr_data_control_device_v1 *dev =
		zwlr_data_control_manager_v1_get_data_device(manager, seat);
	zwlr_data_control_device_v1_add_listener(dev, &dev_listener, NULL);
	wl_display_roundtrip(display);
	printf("ready\n");
	fflush(stdout);
	struct pollfd fds[2] = {
		{ .fd = wl_display_get_fd(display), .events = POLLIN },
		{ .fd = STDIN_FILENO, .events = POLLIN },
	};
	char buf[512];
	size_t have = 0;
	for (;;) {
		wl_display_flush(display);
		if (poll(fds, 2, -1) < 0)
			break;
		if ((fds[0].revents & (POLLIN | POLLHUP | POLLERR)) && wl_display_dispatch(display) < 0)
			break;
		if (!(fds[1].revents & (POLLIN | POLLHUP)))
			continue;
		ssize_t n = read(STDIN_FILENO, buf + have, sizeof buf - 1 - have);
		if (n <= 0) {
			fds[1].fd = -1;  /* (stdin closed: the clipboard alone) */
			continue;
		}
		have += (size_t) n;
		buf[have] = '\0';
		char *line = buf, *end;
		while ((end = strchr(line, '\n')) != NULL) {
			*end = '\0';
			int primary = strcmp(line, "read-primary") == 0;
			if (primary || strcmp(line, "read") == 0) {
				struct zwlr_data_control_offer_v1 *offer =
					primary ? kept_primary : kept_selection;
				const char *what = primary ? "read-primary" : "read";
				if (offer == NULL) {
					printf("%s-none\n", what);
				} else {
					char text[256];
					read_offer(offer, text, sizeof text);
					printf("%s %s\n", what, text);
				}
				fflush(stdout);
			}
			line = end + 1;
		}
		have = strlen(line);
		memmove(buf, line, have);
		if (have == sizeof buf - 1)
			have = 0;
	}
	return 0;
}
