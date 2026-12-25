#include <drm_fourcc.h>
#include <math.h>

#include <algorithm>
#include <cmath>
#include <optional>
#include <vector>

#include "waybox/output_state.hpp"
#include "waybox/stall.hpp"
#include "waybox/wlroots.hpp"

#include "waybox/output.h"
#include "waybox/agent_compositor.hpp"
#include "waybox/ask.hpp"
#include "waybox/xdg_shell.h"
#include "waybox/output_rules.hpp"
#include "waybox/session_lock.h"
#include "ipc.h"

/* A monitor turned on draws with the current renderer: one a GPU reset
 * left on the old one (it couldn't take the new; turned off then) takes
 * it now. False if it still can't. */
static bool output_take_renderer(struct wb_server *server, struct wlr_output *wlr_output) {
	if (wlr_output->renderer == server->renderer && wlr_output->allocator == server->allocator)
		return true;
	if (wlr_output_init_render(wlr_output, server->allocator, server->renderer)) {
		wlr_log(WLR_INFO, "wb-renderer %s takes the current renderer", wlr_output->name);
		return true;
	}
	wlr_log(WLR_ERROR, "wb-renderer %s still can't render with the current renderer",
			wlr_output->name);
	return false;
}

/* Pick a sensible default scale for a freshly connected output based on its
 * pixel density. 96 dpi maps to 1.0; the result is rounded to the nearest
 * quarter step and clamped. This is only an initial guess: the user can
 * override it at any time through the output-management protocol (wlr-randr,
 * kanshi, way-displays, ...). */
static float compute_default_scale(struct wlr_output *output,
		struct wlr_output_mode *mode) {
	int width = mode ? mode->width : output->width;
	int height = mode ? mode->height : output->height;
	if (output->phys_width <= 0 || output->phys_height <= 0 ||
			width <= 0 || height <= 0) {
		return 1.0f;
	}
	double diag_px = sqrt(static_cast<double>(width) * width + static_cast<double>(height) * height);
	double diag_mm = sqrt(
			static_cast<double>(output->phys_width) * output->phys_width +
			static_cast<double>(output->phys_height) * output->phys_height);
	double diag_in = diag_mm / 25.4;
	if (diag_in <= 0.0) {
		return 1.0f;
	}
	double dpi = diag_px / diag_in;
	double scale = round(dpi / 96.0 * 4.0) / 4.0;
	if (scale < 1.0) {
		scale = 1.0;
	} else if (scale > 3.0) {
		scale = 3.0;
	}
	return static_cast<float>(scale);
}

/* Add HDR10 (BT.2020 primaries, the PQ transfer function, a 10-bit buffer)
 * to `state` when rc.xml lists this output and both the output and the
 * renderer support it; otherwise ask for the default (SDR). If the HDR
 * state fails the output's test, fall back to SDR rather than leave the
 * output dark. */
void apply_output_color(struct wb_server *server, struct wlr_output *output,
		struct wlr_output_state *state) {
#if WLR_CHECK_VERSION(0, 20, 0)
	bool wanted = false;
	if (server->config != nullptr)
		for (const std::string &name : server->config->hdr_outputs)
			wanted |= name == output->name;
	bool possible = server->renderer->features.output_color_transform &&
			(output->supported_primaries & WLR_COLOR_NAMED_PRIMARIES_BT2020) &&
			(output->supported_transfer_functions & WLR_COLOR_TRANSFER_FUNCTION_ST2084_PQ);
	if (wanted && !possible)
		wlr_log(WLR_INFO, "%s: %s", output->name,
				server->renderer->features.output_color_transform
						? _("the output does not support HDR10")
						: _("HDR needs the Vulkan renderer"));
	if (wanted && possible) {
		struct wlr_output_image_description hdr = {};
		hdr.primaries = WLR_COLOR_NAMED_PRIMARIES_BT2020;
		hdr.transfer_function = WLR_COLOR_TRANSFER_FUNCTION_ST2084_PQ;
		wlr_output_state_set_render_format(state, DRM_FORMAT_XRGB2101010);
		wlr_output_state_set_image_description(state, &hdr);
		if (wlr_output_test_state(output, state)) {
			wlr_log(WLR_INFO, "%s: %s", output->name, _("HDR on"));
			return;
		}
		wlr_log(WLR_ERROR, "%s: %s", output->name, _("HDR refused by the output; using SDR"));
	}
	/* Leave the output alone unless it is in HDR now and shouldn't be. */
	if (output->image_description != nullptr) {
		wlr_output_state_set_render_format(state, DRM_FORMAT_XRGB8888);
		wlr_output_state_set_image_description(state, nullptr);
	}
#else
	(void) server;
	(void) output;
	(void) state;
#endif
}

/* Recompute derived state after an output's configuration changes: refresh the
 * cached layout geometry, re-arrange layer surfaces (which updates the usable
 * area) and reflow toplevels so maximized/fullscreen windows track the new
 * size and floating windows stay reachable. */
/* Put `wlr_output` in the layout (at x,y, or automatically) and make sure
 * it has a scene output linked to its layout entry: one leaving the layout
 * loses that link, so it is made again when it comes back. */
static bool place_output(struct wb_server *server, struct wlr_output *wlr_output,
		std::optional<int> x, std::optional<int> y) {
	bool was_in_layout = wlr_output_layout_get(server->output_layout, wlr_output) != nullptr;
	struct wlr_output_layout_output *l_output = (x && y)
		? wlr_output_layout_add(server->output_layout, wlr_output, *x, *y)
		: (was_in_layout ? wlr_output_layout_get(server->output_layout, wlr_output)
				: wlr_output_layout_add_auto(server->output_layout, wlr_output));
	if (l_output == nullptr) {
		wlr_log(WLR_ERROR, "%s", _("Could not add an output layout."));
		return false;
	}
	if (!was_in_layout) {
		struct wlr_scene_output *scene_output =
				wlr_scene_get_scene_output(server->scene, wlr_output);
		if (scene_output == nullptr)
			scene_output = wlr_scene_output_create(server->scene, wlr_output);
		wlr_scene_output_layout_add_output(server->scene_layout, l_output, scene_output);
	}
	return true;
}

static wb::OutputIdentity output_identity(struct wlr_output *o) {
	return {o->name ? o->name : "", o->make ? o->make : "", o->model ? o->model : "",
			o->serial ? o->serial : ""};
}

static const wb::OutputRule *output_rule(struct wb_server *server, struct wlr_output *o) {
	if (server->config == nullptr)
		return nullptr;
	return wb::match_output(server->config->output_rules, output_identity(o));
}

/* Set up `wlr_output` from its rc.xml rule, or Waybox's defaults (the
 * preferred resolution at its highest refresh rate, a scale for its pixel
 * density). The state is tested first; a mode the output refuses falls back
 * to its preferred mode, so a bad rule can't leave it dark. Returns whether
 * the output is enabled (false too when it couldn't be set up). */
static bool configure_output(struct wb_server *server, struct wlr_output *wlr_output,
		const wb::OutputRule *rule) {
	wb::OutputState state;
	if (rule != nullptr && rule->enabled == false) {
		wlr_output_state_set_enabled(state.get(), false);
		wlr_output_commit_state(wlr_output, state.get());
		wlr_log(WLR_INFO, "%s: %s", wlr_output->name, _("disabled in rc.xml"));
		return false;
	}
	if (!output_take_renderer(server, wlr_output)) {
		return false;  /* it can't draw with this renderer: stays off */
	}
	wlr_output_state_set_enabled(state.get(), true);

	std::vector<struct wlr_output_mode *> modes;
	std::vector<wb::ModeInfo> infos;
	struct wlr_output_mode *m;
	wl_list_for_each(m, &wlr_output->modes, link) {
		modes.push_back(m);
		infos.push_back({m->width, m->height, m->refresh, m->preferred});
	}
	struct wlr_output_mode *mode = nullptr;
	if (rule != nullptr && rule->width > 0) {
		int i = wb::pick_mode(infos, rule->width, rule->height, rule->refresh);
		if (i >= 0) {
			mode = modes[i];
			if (rule->refresh > 0 && std::fabs(mode->refresh / 1000.0 - rule->refresh) > 0.5)
				wlr_log(WLR_INFO, "%s: %s %dx%d@%.3f", wlr_output->name,
						_("no mode at the refresh rate asked for; using"),
						mode->width, mode->height, mode->refresh / 1000.0);
		} else if (modes.empty()) {
			/* Nested and headless outputs take any size. */
			wlr_output_state_set_custom_mode(state.get(), rule->width, rule->height,
					(int32_t) (rule->refresh * 1000));
		} else {
			wlr_log(WLR_ERROR, "%s: %s %dx%d", wlr_output->name,
					_("has no mode"), rule->width, rule->height);
		}
	}
	if (mode == nullptr && !modes.empty()) {
		int i = wb::default_mode(infos);
		mode = i >= 0 ? modes[i] : nullptr;
	}
	if (mode != nullptr)
		wlr_output_state_set_mode(state.get(), mode);

	double scale = (rule != nullptr && rule->scale) ? *rule->scale
			: compute_default_scale(wlr_output, mode);
	wlr_output_state_set_scale(state.get(), static_cast<float>(scale));
	if (rule != nullptr && rule->transform)
		wlr_output_state_set_transform(state.get(),
				static_cast<enum wl_output_transform>(*rule->transform));
	if (rule != nullptr && rule->adaptive_sync)
		wlr_output_state_set_adaptive_sync_enabled(state.get(), *rule->adaptive_sync);
	apply_output_color(server, wlr_output, state.get());

	/* Refused: drop what was asked for, one thing at a time, until the
	 * output takes it, so no rule can leave a monitor dark. */
	if (!wlr_output_test_state(wlr_output, state.get()) && rule != nullptr &&
			rule->adaptive_sync == true) {
		wlr_log(WLR_ERROR, "%s: %s", wlr_output->name,
				_("the output refused adaptive sync; leaving it off"));
		wlr_output_state_set_adaptive_sync_enabled(state.get(), false);
	}
	if (!wlr_output_test_state(wlr_output, state.get())) {
		struct wlr_output_mode *preferred = wlr_output_preferred_mode(wlr_output);
		if (preferred != nullptr && preferred != mode) {
			wlr_log(WLR_ERROR, "%s: %s", wlr_output->name,
					_("the output refused that mode; using its preferred mode"));
			wlr_output_state_set_mode(state.get(), preferred);
			mode = preferred;
		}
	}
	if (!wlr_output_test_state(wlr_output, state.get()) && rule != nullptr &&
			(rule->transform || rule->scale)) {
		wlr_log(WLR_ERROR, "%s: %s", wlr_output->name,
				_("the output refused that rotation or scale; using none"));
		wlr_output_state_set_transform(state.get(), WL_OUTPUT_TRANSFORM_NORMAL);
		scale = compute_default_scale(wlr_output, mode);
		wlr_output_state_set_scale(state.get(), static_cast<float>(scale));
	}
	bool committed = wlr_output_commit_state(wlr_output, state.get());
	if (!committed)
		wlr_log(WLR_ERROR, "%s: %s", wlr_output->name, _("could not set up the output"));
	else if (mode != nullptr)
		wlr_log(WLR_INFO, "%s: %dx%d@%.3f %s %.2f", wlr_output->name, mode->width,
				mode->height, mode->refresh / 1000.0, _("scale"), scale);
	/* Not on (it refused even its preferred mode): not in the layout. */
	return committed && wlr_output->enabled;
}

static void reconfigure_output(struct wb_output *output) {
	if (output == nullptr) {
		return;
	}
	wlr_output_layout_get_box(output->server->output_layout,
			output->wlr_output, &output->geometry);
	arrange_layers(output);
	arrange_toplevels(output->server);
	session_lock_arrange(output->server);
}

/* Advertise the current output configuration to output-management clients. */
void output_manager_update_config(struct wb_server *server) {
	struct wlr_output_configuration_v1 *config =
		wlr_output_configuration_v1_create();
	struct wb_output *output;
	wl_list_for_each(output, &server->outputs, link) {
		struct wlr_output_configuration_head_v1 *head =
			wlr_output_configuration_head_v1_create(config, output->wlr_output);
		/* Off for power saving is still on in the configuration. */
		if (output->powered_off)
			head->state.enabled = true;
		struct wlr_box box;
		wlr_output_layout_get_box(server->output_layout, output->wlr_output, &box);
		if (!wlr_box_empty(&box)) {
			head->state.x = box.x;
			head->state.y = box.y;
		}
	}
	wlr_output_manager_v1_set_configuration(server->wlr_output_manager, config);
}

/* Whether a client's configuration `head` changes its output. Clients such
 * as wlr-randr send every output when they change one. */
static bool head_changes_output(struct wb_server *server,
		const struct wlr_output_head_v1_state &head) {
	struct wlr_output *o = head.output;
	auto *wo = static_cast<wb_output *>(o->data);
	bool enabled = o->enabled || (wo != nullptr && wo->powered_off);
	if (head.enabled != enabled)
		return true;
	if (!head.enabled)
		return false;
	bool mode_differs = head.mode != nullptr ? head.mode != o->current_mode
		: (head.custom_mode.width != o->width || head.custom_mode.height != o->height ||
				(head.custom_mode.refresh != 0 && head.custom_mode.refresh != o->refresh));
	struct wlr_box box = {};
	wlr_output_layout_get_box(server->output_layout, o, &box);
	return mode_differs || head.scale != o->scale || head.transform != o->transform ||
			head.adaptive_sync_enabled != (o->adaptive_sync_status ==
					WLR_OUTPUT_ADAPTIVE_SYNC_ENABLED) ||
			wlr_box_empty(&box) || head.x != box.x || head.y != box.y;
}

/* Apply (or test) an output configuration requested through the
 * output-management protocol. */
static bool apply_output_config(struct wb_server *server,
		struct wlr_output_configuration_v1 *config, bool test_only) {
	bool ok = true;
	struct wlr_output_configuration_head_v1 *head;
	/* Which outputs this changes, judged before anything is committed. */
	std::vector<struct wlr_output *> changed;
	if (!test_only)
		wl_list_for_each(head, &config->heads, link)
			if (head_changes_output(server, head->state))
				changed.push_back(head->state.output);
	wl_list_for_each(head, &config->heads, link) {
		struct wlr_output *wlr_output = head->state.output;
		wb::OutputState state;
		wlr_output_state_set_enabled(state.get(), head->state.enabled);
		if (head->state.enabled && !output_take_renderer(server, wlr_output)) {
			ok = false;  /* it can't draw with this renderer: stays off */
			continue;
		}
		if (head->state.enabled) {
			if (head->state.mode != nullptr) {
				wlr_output_state_set_mode(state.get(), head->state.mode);
			} else {
				wlr_output_state_set_custom_mode(state.get(),
						head->state.custom_mode.width,
						head->state.custom_mode.height,
						head->state.custom_mode.refresh);
			}
			wlr_output_state_set_scale(state.get(), head->state.scale);
			wlr_output_state_set_transform(state.get(), head->state.transform);
			wlr_output_state_set_adaptive_sync_enabled(state.get(),
					head->state.adaptive_sync_enabled);
			apply_output_color(server, wlr_output, state.get());
		}
		if (test_only) {
			ok = wlr_output_test_state(wlr_output, state.get()) && ok;
		} else {
			ok = wlr_output_commit_state(wlr_output, state.get()) && ok;
		}
	}

	if (test_only || !ok) {
		return ok;
	}
	/* Clients get the new configuration (positions) back. */

	wl_list_for_each(head, &config->heads, link) {
		struct wlr_output *wlr_output = head->state.output;
		auto *output = static_cast<wb_output *>(wlr_output->data);
		if (output != nullptr && std::ranges::find(changed, wlr_output) !=
				changed.end()) {
			output->client_configured = true;
			output->powered_off = false;  /* committed on or off just now */
		}
		if (head->state.enabled) {
			place_output(server, wlr_output, head->state.x, head->state.y);
			reconfigure_output(output);
		} else {
			wlr_output_layout_remove(server->output_layout, wlr_output);
			session_lock_output_gone(server, wlr_output);
		}
	}
	return ok;
}

/* Whether to flip `output` without waiting for its refresh: tearing is
 * allowed in the settings, nothing is locked, and the window fullscreen
 * on it asked for it (wp_tearing_control_v1, "async"). */
static bool output_wants_tearing(struct wb_output *output) {
	struct wb_server *server = output->server;
	if (server->config == nullptr || !server->config->allow_tearing ||
			server->tearing_control == nullptr || session_locked(server))
		return false;
	struct wb_toplevel *t;
	wl_list_for_each(t, &server->toplevels, link) {
		/* Only a fullscreen window that's shown (not minimized or on
		 * another desktop): a hidden one mustn't make what's shown tear. */
		if (!t->fullscreen || t->scene_tree == nullptr || !t->scene_tree->node.enabled ||
				t->scene_tree->node.parent != output->layers.shell_fullscreen)
			continue;
		struct wlr_surface *surface = view_surface(t);
		if (surface != nullptr &&
				wlr_tearing_control_manager_v1_surface_hint_from_surface(
						server->tearing_control, surface) ==
				WP_TEARING_CONTROL_V1_PRESENTATION_HINT_ASYNC)
			return true;
	}
	return false;
}

/* The frame rendered (if anything changed) and committed: unsynchronised
 * when `tearing` (and the hardware takes it), else at the display's
 * refresh. */
static void commit_frame(wb_output *output, struct wlr_scene_output *scene_output, bool want) {
	if (want) {
		if (!wlr_scene_output_needs_frame(scene_output))
			return;  /* nothing new (as wlr_scene_output_commit) */
		wb::OutputState state;
		if (wlr_scene_output_build_state(scene_output, state.get(), nullptr)) {
			state->tearing_page_flip = true;
			/* The hardware (or driver) may not do it: then synced. */
			if (!wlr_output_test_state(output->wlr_output, state.get()))
				state->tearing_page_flip = false;
			if (output->tearing != state->tearing_page_flip) {
				output->tearing = state->tearing_page_flip;
				wlr_log(WLR_INFO, "wb-tearing %s %s", output->wlr_output->name,
						output->tearing ? "on" : "unsupported");
			}
			if (wlr_output_commit_state(output->wlr_output, state.get())) {
				session_lock_output_frame(output);
				ask_output_frame(output->wlr_output);
			}
		}
	} else {
		if (output->tearing) {
			output->tearing = false;
			wlr_log(WLR_INFO, "wb-tearing %s off", output->wlr_output->name);
		}
		/* What wlr_scene_output_commit does, in its two halves, each timed:
		 * building the frame (the scene walked, rendered) and committing it. */
		if (!wlr_scene_output_needs_frame(scene_output))
			return;
		wb::OutputState state;
		if (output->stall_build.empty()) {
			output->stall_build = std::string("frame-build:") + output->wlr_output->name;
			output->stall_commit = std::string("frame-commit:") + output->wlr_output->name;
		}
		bool built;
		{
			wb::StallScope build_timing("frame-build");
			wb::StallScope build_output_timing(output->stall_build.c_str());
			built = wlr_scene_output_build_state(scene_output, state.get(), nullptr);
		}
		if (built) {
			wb::StallScope commit_timing("frame-commit");
			wb::StallScope commit_output_timing(output->stall_commit.c_str());
			if (wlr_output_commit_state(output->wlr_output, state.get())) {
				session_lock_output_frame(output);
				ask_output_frame(output->wlr_output);
			}
		}
	}
}

uint32_t output_presented_seq(const struct wlr_output *output,
		const struct wlr_output_event_present *event) {
#if WLR_HAS_X11_BACKEND
	if (wlr_output_is_x11(const_cast<struct wlr_output *>(output)))
		return event->commit_seq + 1;
#endif
	return event->commit_seq;
}

void wb_output::on_frame(void *data) {
	/* Called every time the output is ready to display a frame, generally at
	 * the output's refresh rate (e.g. 60Hz). */
	wb_output *output = this;
	struct wlr_scene *scene = output->server->scene;
	struct wlr_scene_output *scene_output =
		wlr_scene_get_scene_output(scene, output->wlr_output);
	if (scene_output == nullptr)
		return;  /* not in the layout */

	wlr_output_layout_get_box(output->server->output_layout,
			output->wlr_output, &output->geometry);

	/* Render the scene if needed and commit the output: unsynchronised
	 * for a fullscreen game that asked (and the settings allow), else at
	 * the display's refresh. */
	wb::StallScope timing("frame");
	bool want = output_wants_tearing(output);
	if (want != output->tearing_wanted) {
		output->tearing_wanted = want;
		wlr_log(WLR_INFO, "wb-tearing-wanted %s %d", output->wlr_output->name, want ? 1 : 0);
	}
	commit_frame(output, scene_output, want);

	/* This lets the client know that we've displayed that frame and it can
	 * prepare another one now if it likes. */
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	wlr_scene_output_send_frame_done(scene_output, &now);
}

void output_configuration_applied(struct wb_server *server, void *data) {
	struct wlr_output_configuration_v1 *configuration = static_cast<struct wlr_output_configuration_v1 *>(data);
	if (apply_output_config(server, configuration, false)) {
		wlr_output_configuration_v1_send_succeeded(configuration);
	} else {
		wlr_output_configuration_v1_send_failed(configuration);
	}
	wlr_output_configuration_v1_destroy(configuration);
	output_manager_update_config(server);
}

void output_configuration_tested(struct wb_server *server, void *data) {
	struct wlr_output_configuration_v1 *configuration = static_cast<struct wlr_output_configuration_v1 *>(data);
	if (apply_output_config(server, configuration, true)) {
		wlr_output_configuration_v1_send_succeeded(configuration);
	} else {
		wlr_output_configuration_v1_send_failed(configuration);
	}
	wlr_output_configuration_v1_destroy(configuration);
}

void wb_output::on_request_state(void *data) {
	auto *event = static_cast<const struct wlr_output_event_request_state *>(data);
	if ((event->state->committed & WLR_OUTPUT_STATE_ENABLED) && event->state->enabled &&
			!output_take_renderer(server, wlr_output))
		return;

	if (wlr_output_commit_state(wlr_output, event->state)) {
		reconfigure_output(this);
		output_manager_update_config(server);
	}
}


/* Move toplevels out of `output`'s fullscreen layer before it is
 * destroyed: fullscreen windows leave fullscreen, dialogs living in that
 * layer go back to the window layer. */
static void output_release_toplevels(struct wb_output *output) {
	struct wb_server *server = output->server;
	std::vector<struct wb_toplevel *> inside;
	struct wb_toplevel *t;
	wl_list_for_each(t, &server->toplevels, link)
		if (t->scene_tree != nullptr &&
				t->scene_tree->node.parent == output->layers.shell_fullscreen)
			inside.push_back(t);
	for (struct wb_toplevel *toplevel : inside) {
		if (toplevel->fullscreen)
			set_toplevel_fullscreen(toplevel, false);
		if (toplevel->scene_tree->node.parent == output->layers.shell_fullscreen)
			wlr_scene_node_reparent(&toplevel->scene_tree->node,
					toplevel_layer_tree(server, toplevel->layer));
	}
}

void new_output_notify(struct wb_server *server, void *data) {
	struct wlr_output *wlr_output = static_cast<struct wlr_output *>(data);
	wlr_log(WLR_INFO, "%s: %s", _("New output device detected"), wlr_output->name);

	/* A VR headset (a non-desktop display) isn't part of the desktop: no
	 * windows go there. It's offered for leasing instead, so a VR runtime
	 * (SteamVR, Monado) can drive it directly. */
	if (wlr_output->non_desktop) {
		if (server->drm_lease_manager != nullptr &&
				wlr_drm_lease_v1_manager_offer_output(server->drm_lease_manager, wlr_output))
			wlr_log(WLR_INFO, "%s: %s", _("Offered a VR headset for leasing"),
					wlr_output->name);
		else
			wlr_log(WLR_INFO, "%s: %s", _("Ignoring a non-desktop output (VR headset)"),
					wlr_output->name);
		return;
	}

	/* Configures the output created by the backend to use our allocator
         * and our renderer */
	wlr_output_init_render(wlr_output, server->allocator, server->renderer);

	const wb::OutputRule *rule = output_rule(server, wlr_output);
	bool enabled = configure_output(server, wlr_output, rule);

	auto *output = new wb_output{};
	output->server = server;
	output->wlr_output = wlr_output;
	if (rule != nullptr)
		output->rule_seen = *rule;
	output->desktop = server->current_desktop;  /* (shared: as every other) */
	output->last_desktop = server->last_desktop;
	wlr_output->data = output;

	/* Initializes the layers */
	size_t num_layers = sizeof(output->layers) / sizeof(struct wlr_scene_node *);
	for (size_t i = 0; i < num_layers; i++) {
		((struct wlr_scene_node **) &output->layers)[i] =
			&wlr_scene_tree_create(server->session_tree)->node;
	}

	/* Stack this output's layer trees around the shared toplevel container so
	 * panels render correctly: background/bottom below ordinary windows; the
	 * fullscreen, top and overlay layers (where panels like Waybar live) above
	 * them. New toplevels are children of toplevel_tree, so they never lift
	 * above the top/overlay layers. */
	struct wlr_scene_node *tl = &server->toplevel_tree->node;
	wlr_scene_node_place_below(&output->layers.shell_background->node, tl);
	wlr_scene_node_place_below(&output->layers.shell_bottom->node, tl);
	wlr_scene_node_place_above(&output->layers.shell_top->node, tl);
	wlr_scene_node_place_above(&output->layers.shell_fullscreen->node,
			&output->layers.shell_top->node);
	wlr_scene_node_place_above(&output->layers.shell_overlay->node,
			&output->layers.shell_fullscreen->node);

	wl_list_insert(&server->outputs, &output->link);

	/* Initialise the usable area to the full output; arrange_layers() will
	 * shrink it once layer-shell clients (panels) reserve exclusive zones. */
	wlr_output_effective_resolution(wlr_output,
			&output->usable_area.width, &output->usable_area.height);

	output->frame.connect(&wlr_output->events.frame,
			[output](void *data) { output->on_frame(data); });
	output->present.connect(&wlr_output->events.present, [output](void *data) {
		session_lock_output_present(output,
				static_cast<struct wlr_output_event_present *>(data));
	});
	output->request_state.connect(&wlr_output->events.request_state,
			[output](void *data) { output->on_request_state(data); });
	output->destroy.connect(&wlr_output->events.destroy, [output](void *data) {
		/* Close this output's layer surfaces (panels, wallpapers) first, then
		 * free the layer scene-trees; the wb::Listener members disconnect
		 * themselves when the output is deleted. */
		wlr_log(WLR_INFO, "wb-output gone %s", output->wlr_output->name);
		/* Off the scene first (this runs before the scene's own listener):
		 * what's rearranged below (windows leaving its fullscreen layer,
		 * the lock screen) mustn't be shown on it, or its surfaces are
		 * sent enter for an output being destroyed, listening for its
		 * binds after their cleanup has run (wlroots then aborts). */
		if (struct wlr_scene_output *scene_output =
				wlr_scene_get_scene_output(output->server->scene, output->wlr_output))
			wlr_scene_output_destroy(scene_output);
		layer_shell_output_destroy(output);
		session_lock_output_gone(output->server, output->wlr_output);
		ipc_output_event(output->server, output->wlr_output, "removed");
		/* Windows (and their dialogs) in this output's fullscreen layer
		 * would go with it: back to the ordinary window layer first. */
		output_release_toplevels(output);
		size_t num_layers =
			sizeof(output->layers) / sizeof(struct wlr_scene_node *);
		for (size_t i = 0; i < num_layers; i++) {
			wlr_scene_node_destroy(
					((struct wlr_scene_node **) &output->layers)[i]);
		}
		wl_list_remove(&output->link);
		delete output;  /* (the layout's change, next, sees to the rest) */
	});

	/* Add it to the output layout, where rc.xml puts it or else to the right
	 * of the others. The layout adds a wl_output global for clients. A
	 * disabled output joins the layout when a client enables it. */
	if (enabled && !place_output(server, wlr_output,
			rule ? rule->x : std::nullopt, rule ? rule->y : std::nullopt))
		return;

	/* Publish the configuration and compute the usable area now that the
	 * output is in the layout. */
	output_manager_update_config(server);
	if (enabled)
		reconfigure_output(output);
	ipc_output_event(server, wlr_output, "added");
}

bool output_set_power(struct wb_output *output, bool on) {
	struct wb_server *server = output->server;
	struct wlr_output *wlr_output = output->wlr_output;
	/* Only screens that are on (or off for power saving): one disabled
	 * in the settings stays disabled. */
	if (on ? !output->powered_off : !wlr_output->enabled)
		return false;
	wb::OutputState state;
	wlr_output_state_set_enabled(state.get(), on);
	bool ok = wlr_output_commit_state(wlr_output, state.get());
	if (!ok) {
		wlr_log(WLR_ERROR, "Couldn't switch %s %s", wlr_output->name, on ? "on" : "off");
		return false;
	}
	output->powered_off = !on;
	output->idle_off = false;
	wlr_log(WLR_INFO, "wb-output-power %s %s", wlr_output->name, on ? "on" : "off");
	if (on) {
		/* Some outputs come back at a different refresh rate, and
		 * clients need a frame to repaint. */
		wlr_output_schedule_frame(wlr_output);
	} else {
		/* Don't wait for its frame before telling a locker it's locked. */
		session_lock_output_gone(server, wlr_output);
	}
	output_manager_update_config(server);
	return true;
}

static void output_power_set_mode(struct wb_server *server, void *data) {
	auto *event = static_cast<struct wlr_output_power_v1_set_mode_event *>(data);
	if (auto *output = static_cast<wb_output *>(event->output->data))
		output_set_power(output, event->mode == ZWLR_OUTPUT_POWER_V1_MODE_ON);
}

void apply_output_rules(struct wb_server *server) {
	struct wb_output *output;
	wl_list_for_each(output, &server->outputs, link) {
		const wb::OutputRule *rule = output_rule(server, output->wlr_output);
		/* A screen switched off for power saving stays off: Reconfigure
		 * mustn't wake it (the rule applies when it's switched back on). */
		if (output->powered_off)
			continue;
		std::optional<wb::OutputRule> now;
		if (rule != nullptr)
			now = *rule;
		bool changed = now != output->rule_seen;
		output->rule_seen = std::move(now);
		/* A client's setting stays until the rule itself changes. */
		if (rule == nullptr || (output->client_configured && !changed))
			continue;
		output->client_configured = false;
		if (configure_output(server, output->wlr_output, rule)) {
			if (place_output(server, output->wlr_output, rule->x, rule->y))
				reconfigure_output(output);
		} else {
			wlr_output_layout_remove(server->output_layout, output->wlr_output);
		}
	}
	output_manager_update_config(server);
}

void init_output(struct wb_server *server) {
	wl_list_init(&server->outputs);

	server->new_output.connect(&server->backend->events.new_output,
			[server](void *data) { new_output_notify(server, data); });

	/* Outputs added with add_auto, moved by an output-management client, or
	 * removed change other outputs' positions too: keep every output's layer
	 * trees (and the usable areas windows are placed in) in step. */
	server->output_layout_change.connect(&server->output_layout->events.change,
			[server](void *) {
		struct wb_output *output;
		wl_list_for_each(output, &server->outputs, link)
			arrange_layers(output);
		session_lock_arrange(server);
		agent_compositor_outputs_changed(server);
		/* A monitor gone (unplugged, switched off): its windows are brought
		 * onto one still there, maximized and fullscreen ones re-fitted. */
		windows_return_home(server);
		arrange_toplevels(server);
		desktops_outputs_changed(server);
		ask_outputs_changed(server);
	});

	server->tearing_control = wlr_tearing_control_manager_v1_create(server->wl_display, 1);

	/* drm-lease-v1: only with the DRM backend (a real session); headless,
	 * nested and X11 sessions have no connectors to lease. */
	server->drm_lease_manager = wlr_drm_lease_v1_manager_create(server->wl_display,
			server->backend);
	if (server->drm_lease_manager != nullptr) {
		server->drm_lease_request.connect(&server->drm_lease_manager->events.request,
				[](void *data) {
			auto *request = static_cast<struct wlr_drm_lease_request_v1 *>(data);
			/* Only offered (non-desktop) connectors can be requested, and a
			 * sandboxed client can't see the protocol at all. */
			if (wlr_drm_lease_request_v1_grant(request) == nullptr) {
				wlr_log(WLR_ERROR, "%s", _("Couldn't grant a DRM lease"));
				wlr_drm_lease_request_v1_reject(request);
			} else {
				wlr_log(WLR_INFO, "%s", _("Granted a DRM lease (VR headset)"));
			}
		});
	} else {
		wlr_log(WLR_DEBUG, "drm-lease-v1 not available (no DRM backend)");
	}

	/* Screens off and on for power saving (swayidle with wlopm). */
	server->output_power_manager = wlr_output_power_manager_v1_create(server->wl_display);
	server->output_power_set_mode.connect(&server->output_power_manager->events.set_mode,
			[server](void *data) { output_power_set_mode(server, data); });

	server->wlr_output_manager = wlr_output_manager_v1_create(server->wl_display);
	server->output_configuration_applied.connect(&server->wlr_output_manager->events.apply,
			[server](void *data) { output_configuration_applied(server, data); });
	server->output_configuration_tested.connect(&server->wlr_output_manager->events.test,
			[server](void *data) { output_configuration_tested(server, data); });
}
