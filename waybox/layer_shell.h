#ifndef _WB_LAYERS_H
#define _WB_LAYERS_H
#include "waybox/wlroots.hpp"

#include "waybox/listener.hpp"
#include "waybox/output.h"

struct wb_layer_surface {
	struct wb_output *output = nullptr;
	struct wb_server *server = nullptr;

	struct wlr_scene_layer_surface_v1 *scene = nullptr;

	bool mapped = false;

	wb::Listener destroy;
	wb::Listener map;
	wb::Listener unmap;
	wb::Listener surface_commit;
	wb::Listener new_popup;
};

struct wb_layer_popup {
	struct wlr_xdg_popup *wlr_popup = nullptr;
	struct wlr_scene_tree *scene = nullptr;

	wb::Listener commit;
	wb::Listener reposition;     /* xdg_popup.reposition: kept on screen again */
	wb::Listener popup_destroy;  /* the popup role's: reposition goes first */
	wb::Listener destroy;
	wb::Listener new_popup;
};

enum class wb_scene_descriptor_type {
	Node,
	Toplevel,
	LayerShell,
	LayerShellPopup,
};

struct wb_scene_descriptor {
	wb_scene_descriptor_type type;
	void *data;
	wb::Listener destroy;
};

void init_layer_shell(struct wb_server *server);
void arrange_layers(struct wb_output *output);
/* Close the layer surfaces on an output that is being destroyed. */
void layer_shell_output_destroy(struct wb_output *output);
/* The surface a popup (of a popup...) belongs to, or `surface`'s own root;
 * null for a popup without one. */
struct wlr_surface *popup_owner(struct wlr_surface *surface);
/* A press or a tap on `surface`, if it's a layer surface's: the keyboard to
 * it, if it may have it. */
void layer_shell_clicked(struct wb_server *server, struct wlr_surface *surface);
void assign_scene_descriptor(struct wlr_scene_node *node,
	wb_scene_descriptor_type type, void *data);

#endif
