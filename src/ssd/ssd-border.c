// SPDX-License-Identifier: GPL-2.0-only

#include <assert.h>
#include "buffer.h"
#include <math.h>
#include <cairo.h>
#include <scenefx/types/wlr_scene.h>
#include <scenefx/types/fx/clipped_region.h>
#include "common/macros.h"
#include "common/scene-helpers.h"
#include "config/rcxml.h"
#include "ssd.h"
#include "ssd-internal.h"
#include "theme.h"
#include "view.h"

void
ssd_border_create(struct ssd *ssd)
{
	assert(ssd);
	assert(!ssd->border.tree);

	struct view *view = ssd->view;
	struct theme *theme = rc.theme;
	int width = view->current.width;
	int height = view_effective_height(view, /* use_pending */ false);
	int full_width = width + 2 * theme->border_width;
	int corner_width = ssd_get_corner_width();

	ssd->border.tree = lab_wlr_scene_tree_create(ssd->tree);
	wlr_scene_node_set_position(&ssd->border.tree->node, -theme->border_width, 0);
	ssd->border.ring_tree = lab_wlr_scene_tree_create(view->scene_tree);
	wlr_scene_node_raise_to_top(&ssd->border.ring_tree->node);

	enum ssd_active_state active;
	FOR_EACH_ACTIVE_STATE(active) {
		struct ssd_border_subtree *subtree = &ssd->border.subtrees[active];
		subtree->tree = lab_wlr_scene_tree_create(ssd->border.tree);
		struct wlr_scene_tree *parent = subtree->tree;
		wlr_scene_node_set_enabled(&parent->node, active);
		float *color = theme->window[active].border_color;

		subtree->left = lab_wlr_scene_rect_create(parent,
			theme->border_width, height, color);
		wlr_scene_node_set_position(&subtree->left->node, 0, 0);

		subtree->right = lab_wlr_scene_rect_create(parent,
			theme->border_width, height, color);
		wlr_scene_node_set_position(&subtree->right->node,
			theme->border_width + width, 0);

		subtree->bottom = lab_wlr_scene_rect_create(parent,
			full_width, theme->border_width, color);
		wlr_scene_node_set_position(&subtree->bottom->node,
			0, height);

		subtree->top = lab_wlr_scene_rect_create(parent,
			MAX(width - 2 * corner_width, 0), theme->border_width, color);
		wlr_scene_node_set_position(&subtree->top->node,
			theme->border_width + corner_width,
			-(ssd->titlebar.height + theme->border_width));

		/*
		 * SekaiOS: 테두리는 고리 하나 — SceneFX 가 안쪽 상자(제목줄+내용)를 화면 픽셀로 반올림하고 그 바깥에
		 * 고정 두께로 그린다 (scenefx 0003). 분수 배율에서도 늘 같은 두께, 모서리는 GPU 로 둥글게
		 */
		subtree->ring = lab_wlr_scene_rect_create(ssd->border.ring_tree, 1, 1, color);
		wlr_scene_rect_set_sekai_ring(subtree->ring, theme->border_width);
		/* 고리는 창 전체를 덮는 크기 — 클릭을 받으면 창 내용 클릭이 안 먹었다 (크기 조절 자리는 SSD 의 extents 가 맡는다) */
		subtree->ring->accepts_input = false;
		wlr_scene_node_set_enabled(&subtree->ring->node, active);
	}

	if (view->maximized == VIEW_AXIS_BOTH) {
		wlr_scene_node_set_enabled(&ssd->border.tree->node, false);
		wlr_scene_node_set_enabled(&ssd->border.ring_tree->node, false);
	}

	if (view->current.width > 0 && view->current.height > 0) {
		/*
		 * The SSD is recreated by a Reconfigure request
		 * thus we may need to handle squared corners.
		 */
		ssd_border_update(ssd);
	}
}

void
ssd_border_update(struct ssd *ssd)
{
	assert(ssd);
	assert(ssd->border.tree);

	struct view *view = ssd->view;
	if (view->maximized == VIEW_AXIS_BOTH
			&& ssd->border.tree->node.enabled) {
		/* Disable borders on maximize */
		wlr_scene_node_set_enabled(&ssd->border.tree->node, false);
		wlr_scene_node_set_enabled(&ssd->border.ring_tree->node, false);
		ssd->margin = ssd_thickness(ssd->view);
	}

	if (view->maximized == VIEW_AXIS_BOTH) {
		return;
	} else if (!ssd->border.tree->node.enabled) {
		/* And re-enabled them when unmaximized */
		wlr_scene_node_set_enabled(&ssd->border.tree->node, true);
		wlr_scene_node_set_enabled(&ssd->border.ring_tree->node, true);
		ssd->margin = ssd_thickness(ssd->view);
	}

	struct theme *theme = rc.theme;

	int width = view->current.width;
	int height = view_effective_height(view, /* use_pending */ false);
	int full_width = width + 2 * theme->border_width;
	int corner_width = ssd_get_corner_width();

	/*
	 * From here on we have to cover the following border scenarios:
	 * Non-tiled (partial border, rounded corners):
	 *    _____________
	 *   o           oox
	 *  |---------------|
	 *  |_______________|
	 *
	 * Tiled (full border, squared corners):
	 *   _______________
	 *  |o           oox|
	 *  |---------------|
	 *  |_______________|
	 *
	 * Tiled or non-tiled with zero title height (full boarder, no title):
	 *   _______________
	 *  |_______________|
	 */

	int side_height = ssd->state.was_squared
		? height + ssd->titlebar.height
		: height;
	int side_y = ssd->state.was_squared
		? -ssd->titlebar.height
		: 0;
	int top_width = ssd->titlebar.height <= 0 || ssd->state.was_squared
		? full_width
		: MAX(width - 2 * corner_width, 0);
	int top_x = ssd->titlebar.height <= 0 || ssd->state.was_squared
		? 0
		: theme->border_width + corner_width;

	/* SekaiOS: 테두리 고리 (scenefx 0003) — 노드 상자 = 안쪽 상자(제목줄 위 ~ 내용 아래)를 (두께 + 1) 만큼 넓힌 것 */
	if (ssd->border.subtrees[SSD_ACTIVE].ring) {
		int rbw = theme->border_width;
		int m = rbw + 1;
		int top = ssd->titlebar.height > 0 ? -ssd->titlebar.height : 0;
		int r_in = MAX(rc.corner_radius - rbw, 0);
		int rt = (top < 0 && !ssd->state.was_squared) ? r_in : 0;
		int rb = ssd_sekai_bottom_radius(ssd) > 0 ? r_in : 0;   /* 내용 아래 모서리와 같은 조건 (ssd.c) */
		/* 내용이 나중에 만들어지거나 올라가도 고리가 늘 맨 위 */
		struct wlr_scene_node *rn = &ssd->border.ring_tree->node;
		if (rn->parent && rn->link.next != &rn->parent->children) {
			wlr_scene_node_raise_to_top(rn);
		}
		enum ssd_active_state st;
		FOR_EACH_ACTIVE_STATE(st) {
			struct ssd_border_subtree *sub = &ssd->border.subtrees[st];
			wlr_scene_node_set_enabled(&sub->left->node, false);
			wlr_scene_node_set_enabled(&sub->right->node, false);
			wlr_scene_node_set_enabled(&sub->top->node, false);
			wlr_scene_node_set_enabled(&sub->bottom->node, false);
			/* 고리 나무는 창 나무 원점(내용 왼쪽 위) — 안쪽 상자의 왼쪽이 0 이 되게 */
			wlr_scene_node_set_position(&sub->ring->node, -m, top - m);
			wlr_scene_rect_set_size(sub->ring, width + 2 * m, (height - top) + 2 * m);
			wlr_scene_rect_set_corner_radii(sub->ring, (struct fx_corner_radii){
				.top_left = rt, .top_right = rt, .bottom_left = rb, .bottom_right = rb });
		}
		return;
	}

	/*
	 * SekaiOS: 아래쪽 둥근 모서리 — 아래 테두리를 "바깥 둥근 사각형 − 안쪽 둥근 상자"(SceneFX clipped_region)로
	 * 그려 U 자로 돌리고, 옆 테두리는 그 조각 위에서 멈춘다. 각진 상태면 원래대로
	 */
	int bw = theme->border_width;
	int round = ssd_sekai_bottom_radius(ssd);
	if (round <= bw || height + bw - round < 0) {
		round = 0;
	}
	int lift = round ? round - bw : 0;

	enum ssd_active_state active;
	FOR_EACH_ACTIVE_STATE(active) {
		struct ssd_border_subtree *subtree = &ssd->border.subtrees[active];

		if (round) {
			wlr_scene_rect_set_size(subtree->left, bw, MAX(side_height - lift, 0));
			wlr_scene_node_set_position(&subtree->left->node, 0, side_y);
			wlr_scene_rect_set_size(subtree->right, bw, MAX(side_height - lift, 0));
			wlr_scene_node_set_position(&subtree->right->node, bw + width, side_y);
			wlr_scene_rect_set_corner_radii(subtree->bottom, (struct fx_corner_radii){0});
			wlr_scene_rect_set_clipped_region(subtree->bottom, clipped_region_get_default());
			wlr_scene_rect_set_size(subtree->bottom, MAX(full_width - 2 * round, 0), bw);
			wlr_scene_node_set_position(&subtree->bottom->node, round, height);
			if (subtree->corner_bl && subtree->corner_br) {
				wlr_scene_node_set_position(&subtree->corner_bl->node, 0, height + bw - round);
				wlr_scene_node_set_position(&subtree->corner_br->node,
					full_width - round, height + bw - round);
				wlr_scene_node_set_enabled(&subtree->corner_bl->node, true);
				wlr_scene_node_set_enabled(&subtree->corner_br->node, true);
			}
			wlr_scene_rect_set_size(subtree->top, top_width, bw);
			wlr_scene_node_set_position(&subtree->top->node,
				top_x, -(ssd->titlebar.height + bw));
			continue;
		}
		wlr_scene_rect_set_corner_radii(subtree->bottom, (struct fx_corner_radii){0});
		wlr_scene_rect_set_clipped_region(subtree->bottom, clipped_region_get_default());
		if (subtree->corner_bl && subtree->corner_br) {
			wlr_scene_node_set_enabled(&subtree->corner_bl->node, false);
			wlr_scene_node_set_enabled(&subtree->corner_br->node, false);
		}

		wlr_scene_rect_set_size(subtree->left,
			theme->border_width, side_height);
		wlr_scene_node_set_position(&subtree->left->node,
			0, side_y);

		wlr_scene_rect_set_size(subtree->right,
			theme->border_width, side_height);
		wlr_scene_node_set_position(&subtree->right->node,
			theme->border_width + width, side_y);

		wlr_scene_rect_set_size(subtree->bottom,
			full_width, theme->border_width);
		wlr_scene_node_set_position(&subtree->bottom->node,
			0, height);

		wlr_scene_rect_set_size(subtree->top,
			top_width, theme->border_width);
		wlr_scene_node_set_position(&subtree->top->node,
			top_x, -(ssd->titlebar.height + theme->border_width));
	}
}

void
ssd_border_destroy(struct ssd *ssd)
{
	assert(ssd);
	assert(ssd->border.tree);

	wlr_scene_node_destroy(&ssd->border.tree->node);
	if (ssd->border.ring_tree) {
		wlr_scene_node_destroy(&ssd->border.ring_tree->node);
	}
	enum ssd_active_state active;
	FOR_EACH_ACTIVE_STATE(active) {
		for (int i = 0; i < 2; i++) {
			struct lab_data_buffer *b = ssd->border.subtrees[active].corner_buf[i];
			if (b) {
				wlr_buffer_unlock(&b->base);
				wlr_buffer_drop(&b->base);
			}
		}
	}
	ssd->border = (struct ssd_border_scene){0};
}
