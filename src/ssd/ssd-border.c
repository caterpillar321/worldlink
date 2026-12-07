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

/*
 * SekaiOS: 아래 둥근 귀퉁이 조각 (r × r) — 테두리 색 4분의 1 고리를 2배 해상도로 그린다. 둥근 사각형에서 안쪽을
 * 잘라 내는 방식(SceneFX clipped_region)은 분수 배율에서 남아야 할 1 픽셀 줄이 위치에 따라 사라져, 창을 옮기면
 * 아래 테두리가 깜박였다 (메인 PC 녹화로 확인). 곧은 부분은 보통 사각형, 귀퉁이만 이 그림
 */
static struct wlr_scene_buffer *
sekai_corner_create(struct wlr_scene_tree *parent, int r, int bw, const float color[4], bool right,
		struct lab_data_buffer **hold)
{
	*hold = NULL;
	if (r <= bw || r <= 0) {
		return NULL;
	}
	struct lab_data_buffer *buf = buffer_create_cairo(r, r, 2.0f);
	if (!buf) {
		return NULL;
	}
	cairo_t *cr = cairo_create(buf->surface);
	cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
	cairo_paint(cr);
	cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
	cairo_set_source_rgba(cr, color[0], color[1], color[2], color[3]);
	/* 원의 중심 — 왼쪽 귀퉁이는 조각의 오른쪽 위, 오른쪽 귀퉁이는 왼쪽 위 (고리가 옆 테두리·아래 테두리에 이어진다) */
	double cx = right ? 0.0 : r;
	const double pi = 3.14159265358979323846;
	double a0 = right ? 0.0 : pi / 2.0, a1 = right ? pi / 2.0 : pi;
	cairo_new_path(cr);
	cairo_arc(cr, cx, 0.0, r, a0, a1);
	cairo_arc_negative(cr, cx, 0.0, r - bw, a1, a0);
	cairo_close_path(cr);
	cairo_fill(cr);
	cairo_destroy(cr);
	cairo_surface_flush(buf->surface);
	struct wlr_scene_buffer *sb = lab_wlr_scene_buffer_create(parent, &buf->base);
	/* 붙잡아 둔다 — 놓으면 SceneFX 가 텍스처만 남기고 버퍼를 끊어 닫기 애니메이션 복사본에서 빠진다 (theme.c sekai_hold) */
	wlr_buffer_lock(&buf->base);
	*hold = buf;
	if (sb) {
		wlr_scene_buffer_set_dest_size(sb, r, r);
		wlr_scene_node_set_enabled(&sb->node, false);
	}
	return sb;
}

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

		subtree->corner_bl = sekai_corner_create(parent, rc.corner_radius, theme->border_width, color, false,
			&subtree->corner_buf[0]);
		subtree->corner_br = sekai_corner_create(parent, rc.corner_radius, theme->border_width, color, true,
			&subtree->corner_buf[1]);
	}

	if (view->maximized == VIEW_AXIS_BOTH) {
		wlr_scene_node_set_enabled(&ssd->border.tree->node, false);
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
		ssd->margin = ssd_thickness(ssd->view);
	}

	if (view->maximized == VIEW_AXIS_BOTH) {
		return;
	} else if (!ssd->border.tree->node.enabled) {
		/* And re-enabled them when unmaximized */
		wlr_scene_node_set_enabled(&ssd->border.tree->node, true);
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
