/* SPDX-License-Identifier: GPL-2.0-only */
/* SekaiOS: 창·셸 화면 애니메이션 (src/sekai-anim.c) */
#ifndef LABWC_SEKAI_ANIM_H
#define LABWC_SEKAI_ANIM_H
#include <stdbool.h>
struct view;
struct wlr_scene_tree;
struct wlr_surface;
struct workspace;
enum sekai_layer_anim {
	SEKAI_LAYER_ANIM_POPIN = 0,     /* 기본: 커지며 나타남 (Hyprland layersIn popin) */
	SEKAI_LAYER_ANIM_FADE,
	SEKAI_LAYER_ANIM_SLIDE_TOP,
	SEKAI_LAYER_ANIM_NONE,
};
/* 출력 프레임마다 (handle_output_frame) — 애니메이션을 한 단계 진행한다 */
void sekai_anim_output_frame(void);
void sekai_anim_open(struct view *view);
/* 애니메이션을 시작했으면 true — 끝나면 done(view) (숨기기) */
bool sekai_anim_minimize(struct view *view, void (*done)(struct view *view));
void sekai_anim_unminimize(struct view *view);
void sekai_anim_close(struct view *view);
/* 최대화·스냅·복원 직전에 — 다음에 크기가 바뀌면 옛 상자에서 새 상자로 */
void sekai_anim_geometry_begin(struct view *view);
void sekai_anim_view_moved(struct view *view);
void sekai_anim_view_destroy(struct view *view);
/* 데스크톱을 바꾸기 직전에 (옛 데스크톱이 아직 켜져 있을 때) */
void sekai_anim_workspace_switch(struct workspace *from, struct workspace *to);
void sekai_anim_layer_map(struct wlr_scene_tree *tree, struct wlr_surface *surface, int width, int height,
	enum sekai_layer_anim kind);
void sekai_anim_layer_unmap(struct wlr_scene_tree *tree, int width, int height, enum sekai_layer_anim kind);
#endif
