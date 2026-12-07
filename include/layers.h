/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef LABWC_LAYERS_H
#define LABWC_LAYERS_H

#include <wayland-server-core.h>
#include <wlr/util/box.h>

struct server;
struct output;
struct seat;

struct lab_layer_surface {
	struct wlr_layer_surface_v1 *layer_surface;
	struct wlr_scene_layer_surface_v1 *scene_layer_surface;

	bool mapped;
	/* true only inside handle_unmap() */
	bool being_unmapped;

	struct wl_listener map;
	struct wl_listener unmap;
	struct wl_listener surface_commit;
	struct wl_listener output_destroy;
	struct wl_listener node_destroy;
	struct wl_listener new_popup;

	/* SekaiOS: 셸 화면 흐림 (SEKAI_LAYER_BLUR 이름 목록) */
	struct wlr_scene_blur *sekai_blur;
	struct wl_list sekai_link; /* 모든 레이어 화면 — 설정을 다시 읽을 때 흐림을 다시 정하려고 */
};

struct lab_layer_popup {
	struct wlr_xdg_popup *wlr_popup;
	struct wlr_scene_tree *scene_tree;
	bool parent_was_focused;

	/* To simplify moving popup nodes from the bottom to the top layer */
	struct wlr_box output_toplevel_sx_box;

	struct wl_listener commit;
	struct wl_listener destroy;
	struct wl_listener new_popup;
	struct wl_listener reposition;
};

void layers_init(void);
void layers_finish(void);

void layers_arrange(struct output *output);
void layer_try_set_focus(struct seat *seat,
	struct wlr_layer_surface_v1 *layer_surface);

/* SekaiOS: rc.xml <layerRules> 를 다시 읽은 뒤 떠 있는 레이어 화면의 흐림을 다시 정한다 */
void layers_sekai_reconfigure(void);

#endif /* LABWC_LAYERS_H */
