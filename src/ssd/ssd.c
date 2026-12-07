// SPDX-License-Identifier: GPL-2.0-only

/*
 * Helpers for view server side decorations
 *
 * Copyright (C) Johan Malm 2020-2021
 */

#include "ssd.h"
#include <assert.h>
#include <strings.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/types/wlr_compositor.h>
#include <scenefx/types/wlr_scene.h>
#include "common/mem.h"
#include "common/scene-helpers.h"
#include "config/rcxml.h"
#include "labwc.h"
#include "node.h"
#include "ssd-internal.h"
#include "theme.h"
#include "view.h"

struct border
ssd_thickness(struct view *view)
{
	assert(view);
	/*
	 * Check preconditions for displaying SSD. Note that this
	 * needs to work even before ssd_create() has been called.
	 *
	 * For that reason we are not using the .enabled state of
	 * the titlebar node here but rather check for the view
	 * boolean. If we were to use the .enabled state this would
	 * cause issues on Reconfigure events with views which were
	 * in border-only deco mode as view->ssd would only be set
	 * after ssd_create() returns.
	 */
	if (!view->ssd_mode || view->fullscreen) {
		return (struct border){ 0 };
	}

	struct theme *theme = rc.theme;

	if (view->maximized == VIEW_AXIS_BOTH) {
		struct border thickness = { 0 };
		if (view_titlebar_visible(view)) {
			thickness.top += theme->titlebar_height;
		}
		return thickness;
	}

	struct border thickness = {
		.top = theme->titlebar_height + theme->border_width,
		.right = theme->border_width,
		.bottom = theme->border_width,
		.left = theme->border_width,
	};

	if (!view_titlebar_visible(view)) {
		thickness.top -= theme->titlebar_height;
	}
	return thickness;
}

struct wlr_box
ssd_max_extents(struct view *view)
{
	assert(view);
	struct border border = ssd_thickness(view);

	int eff_width = view->current.width;
	int eff_height = view_effective_height(view, /* use_pending */ false);

	return (struct wlr_box){
		.x = view->current.x - border.left,
		.y = view->current.y - border.top,
		.width = eff_width + border.left + border.right,
		.height = eff_height + border.top + border.bottom,
	};
}

/*
 * Resizing and mouse contexts like 'Left', 'TLCorner', etc. in the vicinity of
 * SSD borders, titlebars and extents can have effective "corner regions" that
 * behave differently from single-edge contexts.
 *
 * Corner regions are active whenever the cursor is within a prescribed size
 * (generally rc.resize_corner_range, but clipped to view size) of the view
 * bounds, so check the cursor against the view here.
 */
enum lab_node_type
ssd_get_resizing_type(const struct ssd *ssd, struct wlr_cursor *cursor)
{
	struct view *view = ssd ? ssd->view : NULL;
	if (!view || !cursor || !view->ssd_mode || view->fullscreen) {
		return LAB_NODE_NONE;
	}

	struct wlr_box view_box = view->current;
	view_box.height = view_effective_height(view, /* use_pending */ false);

	if (view_titlebar_visible(view)) {
		/* If the titlebar is visible, consider it part of the view */
		int titlebar_height = rc.theme->titlebar_height;
		view_box.y -= titlebar_height;
		view_box.height += titlebar_height;
	}

	if (wlr_box_contains_point(&view_box, cursor->x, cursor->y)) {
		/* A cursor in bounds of the view is never in an SSD context */
		return LAB_NODE_NONE;
	}

	int corner_height = MAX(0, MIN(rc.resize_corner_range, view_box.height / 2));
	int corner_width = MAX(0, MIN(rc.resize_corner_range, view_box.width / 2));
	bool left = cursor->x < view_box.x + corner_width;
	bool right = cursor->x > view_box.x + view_box.width - corner_width;
	bool top = cursor->y < view_box.y + corner_height;
	bool bottom = cursor->y > view_box.y + view_box.height - corner_height;

	if (top && left) {
		return LAB_NODE_CORNER_TOP_LEFT;
	} else if (top && right) {
		return LAB_NODE_CORNER_TOP_RIGHT;
	} else if (bottom && left) {
		return LAB_NODE_CORNER_BOTTOM_LEFT;
	} else if (bottom && right) {
		return LAB_NODE_CORNER_BOTTOM_RIGHT;
	} else if (top) {
		return LAB_NODE_BORDER_TOP;
	} else if (bottom) {
		return LAB_NODE_BORDER_BOTTOM;
	} else if (left) {
		return LAB_NODE_BORDER_LEFT;
	} else if (right) {
		return LAB_NODE_BORDER_RIGHT;
	}

	return LAB_NODE_NONE;
}

struct ssd *
ssd_create(struct view *view, bool active)
{
	assert(view);
	struct ssd *ssd = znew(*ssd);

	ssd->view = view;
	ssd->tree = lab_wlr_scene_tree_create(view->scene_tree);

	/*
	 * Attach node_descriptor to the root node so that get_cursor_context()
	 * detect cursor hovering on borders and extents.
	 */
	node_descriptor_create(&ssd->tree->node,
		LAB_NODE_SSD_ROOT, view, /*data*/ NULL);

	wlr_scene_node_lower_to_bottom(&ssd->tree->node);
	/*
	 * Keep the ext-background-effect-v1 blur nodes below the SSD:
	 * SceneFX spills the blur ~1px outside the blur node at fractional
	 * scales, and the border (flush against the surface) has to be
	 * rendered on top of that spill. See view_get_blur_tree().
	 */
	if (view->blur_tree) {
		wlr_scene_node_lower_to_bottom(&view->blur_tree->node);
	}
	ssd->titlebar.height = rc.theme->titlebar_height;
	ssd_shadow_create(ssd);
	ssd_extents_create(ssd);
	/*
	 * We need to create the borders after the titlebar because it sets
	 * ssd->state.squared which ssd_border_create() reacts to.
	 * TODO: Set the state here instead so the order does not matter
	 * anymore.
	 */
	ssd_titlebar_create(ssd);
	ssd_border_create(ssd);
	if (!view_titlebar_visible(view)) {
		/* Ensure we keep the old state on Reconfigure or when exiting fullscreen */
		ssd_set_titlebar(ssd, false);
	}
	ssd->margin = ssd_thickness(view);
	ssd_set_active(ssd, active);
	ssd_enable_keybind_inhibit_indicator(ssd, view->inhibits_keybinds);
	ssd->state.geometry = view->current;

	return ssd;
}

struct border
ssd_get_margin(const struct ssd *ssd)
{
	return ssd ? ssd->margin : (struct border){ 0 };
}

int
ssd_get_corner_width(void)
{
	/* ensure a minimum corner width */
	return MAX(rc.corner_radius, 5);
}

int
ssd_sekai_bottom_radius(const struct ssd *ssd)
{
	/* SekaiOS: 제목줄이 있는 떠 있는 창만 — 각진 상태·최대화·전체 화면·말아 올림·제목줄 없음이면 각지게 */
	if (!ssd || ssd->state.was_squared || ssd->titlebar.height <= 0) {
		return 0;
	}
	struct view *view = ssd->view;
	if (view->maximized == VIEW_AXIS_BOTH || view->fullscreen || view->shaded) {
		return 0;
	}
	return MAX(rc.corner_radius, 0);
}

struct sekai_round_ctx {
	int width, height, radius;
	/* 앱이 제목줄을 그리는 xdg 창: 본 표면 버퍼를 앱이 알려 준 창 영역(geometry)으로 잘라 네 모서리를 깎는다
	 * (scenefx 0004 sekai_clip) — 크롬·GTK4 처럼 버퍼 둘레에 그림자 여백이 있어도 */
	struct wlr_surface *clip_surface;
	struct wlr_box clip;
	bool top;                  /* 위 두 모서리도 (앱이 제목줄을 그리는 창 — WorldLink 처럼 합성기가 네 모서리를 깎는다) */
	int origin_x, origin_y;    /* content_tree 자기 위치 — 열고 닫는 애니메이션이 옮긴다, 빼고 잰다 */
};

static bool
sekai_near(int a, int b)
{
	return a - b <= 1 && b - a <= 1;
}

static void
sekai_round_buffer(struct wlr_scene_buffer *buffer, int sx, int sy, void *data)
{
	struct sekai_round_ctx *ctx = data;
	sx -= ctx->origin_x;
	sy -= ctx->origin_y;
	if (ctx->clip_surface) {
		/*
		 * 본 표면만이 아니라 하위 표면(크롬의 웹 내용·링크 주소 말풍선 등)도 같은 창 영역으로 잘라 네 모서리를
		 * 깎는다 — 본 표면만 깎으니 아래 귀퉁이를 덮는 하위 표면이 네모로 테두리 밖에 삐져나왔다 (사용자 지적).
		 * 창 영역(view->current, 0,0 기준)을 이 버퍼 기준으로 옮긴 상자 — 본 표면이면 xdg geometry 와 같다
		 */
		int r = ctx->radius;
		struct wlr_scene_surface *ss = wlr_scene_surface_try_from_buffer(buffer);
		struct wlr_box clip = ctx->clip;
		if (!ss || ss->surface != ctx->clip_surface) {
			clip = (struct wlr_box){ -sx, -sy, ctx->width, ctx->height };
		}
		wlr_scene_buffer_set_sekai_clip(buffer, r > 0 ? &clip : NULL);
		wlr_scene_buffer_set_corner_radii(buffer, (struct fx_corner_radii){
			.top_left = r, .top_right = r, .bottom_left = r, .bottom_right = r });
		return;
	}
	int bw = buffer->dst_width, bh = buffer->dst_height;
	if ((bw <= 0 || bh <= 0) && buffer->buffer) {
		bw = buffer->buffer->width;
		bh = buffer->buffer->height;
	}
	/*
	 * 창의 아래 귀퉁이에 꼭 맞게 닿은 버퍼만 깎는다 (본 표면, 파이어폭스처럼 내용을 하위 표면에 그리는 앱의 그 표면).
	 * 그림자 여백이 있는 표면(창 가장자리를 넘는 버퍼)이나 안쪽의 하위 표면은 그대로
	 */
	struct fx_corner_radii radii = {0};
	if (ctx->radius > 0 && sekai_near(sy + bh, ctx->height)) {
		if (sekai_near(sx, 0)) {
			radii.bottom_left = ctx->radius;
		}
		if (sekai_near(sx + bw, ctx->width)) {
			radii.bottom_right = ctx->radius;
		}
	}
	if (ctx->radius > 0 && ctx->top && sekai_near(sy, 0)) {
		if (sekai_near(sx, 0)) {
			radii.top_left = ctx->radius;
		}
		if (sekai_near(sx + bw, ctx->width)) {
			radii.top_right = ctx->radius;
		}
	}
	wlr_scene_buffer_set_corner_radii(buffer, radii);   /* 같은 값이면 SceneFX 가 건너뛴다 */
}

/*
 * SekaiOS: 앱이 제목줄을 그리는 창의 그림자 — 앱이 그리던 그림자는 창 영역으로 잘라 냈으므로(0025) labwc 가
 * 기본 제목줄 창과 같은 진하기·퍼짐으로 붙인다. SceneFX 상자 그림자는 상자에서 흐림 값만큼 들어간 사각형을 흐리므로
 * 상자 = 창 ± s, 흐림 = s (s = 테마 그림자 크기의 절반 — 그래야 기본 제목줄 창과 퍼짐이 같다). 창 밑은 잘라 낸다(반투명 창)
 */
static void
sekai_csd_shadow_apply(struct view *view, bool active, int radius)
{
	struct wlr_scene_shadow *sh = view->sekai_csd_shadow;
	if (!sh) {
		return;
	}
	int i = active ? SSD_ACTIVE : SSD_INACTIVE;
	/* 기본 제목줄 창(labwc 그림자 그림)과 퍼짐을 맞춘 값 — 그림자 크기 그대로면 두 배 넓게 퍼졌다 (화면 없는 labwc 로 재어 맞춤) */
	int s = (rc.theme->window[i].shadow_size + 1) / 2;
	if (s <= 0) {
		wlr_scene_node_set_enabled(&sh->node, false);
		return;
	}
	int w = view->current.width, h = view->current.height;
	wlr_scene_node_set_enabled(&sh->node, true);
	wlr_scene_node_set_position(&sh->node, -s, -s);
	wlr_scene_shadow_set_size(sh, w + 2 * s, h + 2 * s);
	wlr_scene_shadow_set_blur_sigma(sh, (float)s);
	/*
	 * radius 는 고리 안쪽 반지름 — 겉으로 보이는 창 곡선(고리 바깥)은 그보다 테두리 두께만큼 크다. 그림자 모양은 그
	 * 바깥 곡선에 맞춘다. 창 밑 잘라 내기(반투명 창 밑에 그림자가 비치지 않게)는 가운데만 — 가장자리에서 그 반지름만큼
	 * 안쪽 네모. 곡선으로 자르면 SceneFX 가 곡선 근처를 넓게 지워 귀퉁이에서 테두리 바로 바깥까지 그림자가 빠졌고,
	 * 곡선 시작점의 밝은 칸 때문에 모서리가 "댕강" 잘린 듯 보였다 (사용자 지적, 12-07). 가장자리 띠는 창이 덮는다
	 */
	int ro = radius > 0 ? radius + MAX(rc.theme->border_width, 0) : 0;
	wlr_scene_shadow_set_corner_radius(sh, ro);
	wlr_scene_shadow_set_color(sh, rc.theme->window[i].shadow_color);
	int in = MAX(ro, 1);
	struct clipped_region clip = {0};
	if (w > 2 * in && h > 2 * in) {
		clip.area = (struct wlr_box){ s + in, s + in, w - 2 * in, h - 2 * in };
	}
	wlr_scene_shadow_set_clipped_region(sh, clip);
}

static void
sekai_csd_shadow_update(struct view *view, bool show, int radius)
{
	if (show && (!rc.shadows_enabled
			|| ((view->tiled || view->tiled_region) && !rc.shadows_on_tiled))) {
		show = false;
	}
	if (!show) {
		if (view->sekai_csd_shadow_tree) {
			wlr_scene_node_set_enabled(&view->sekai_csd_shadow_tree->node, false);
		}
		return;
	}
	if (!view->sekai_csd_shadow_tree) {
		view->sekai_csd_shadow_tree = wlr_scene_tree_create(view->scene_tree);
		if (!view->sekai_csd_shadow_tree) {
			return;
		}
		float none[4] = { 0, 0, 0, 0 };
		view->sekai_csd_shadow = wlr_scene_shadow_create(view->sekai_csd_shadow_tree, 1, 1, 0, 1.0f, none);
		if (view->sekai_csd_shadow) {
			view->sekai_csd_shadow->node.data = NULL;
		}
	}
	struct wlr_scene_node *tn = &view->sekai_csd_shadow_tree->node;
	wlr_scene_node_set_enabled(tn, true);
	if (tn->parent && tn->parent->children.next != &tn->link) {
		wlr_scene_node_lower_to_bottom(tn);              /* 창 내용보다 아래 */
	}
	view->sekai_csd_shadow_radius = MAX(radius, 0);
	sekai_csd_shadow_apply(view, view == server.active_view, radius);
}

struct wlr_scene_tree *
ssd_sekai_shadow_tree(struct view *view)
{
	return view && view->ssd ? view->ssd->shadow.tree : NULL;
}

void
ssd_sekai_csd_shadow_set_active(struct view *view, bool active)
{
	if (view && view->sekai_csd_shadow_tree && view->sekai_csd_shadow_tree->node.enabled) {
		sekai_csd_shadow_apply(view, active, view->sekai_csd_shadow_radius);
	}
}

/*
 * SekaiOS: 앱이 제목줄을 그리는 창의 테두리 고리 (scenefx 0003) — 안쪽 상자 = 창 영역(view->current, 0,0 기준),
 * 최대화·전체 화면이면 숨기고 타일·스냅이면 각지게. 고리는 클릭을 받지 않는다 (앱 가장자리 크기 조절은 그대로)
 */
static void
sekai_csd_ring_update(struct view *view, bool csd, int radius)
{
	bool show = csd && view->maximized != VIEW_AXIS_BOTH && !view->fullscreen
		&& view->current.width > 0 && view->current.height > 0;
	sekai_csd_shadow_update(view, show, radius);
	if (!show) {
		if (view->sekai_csd_ring_tree) {
			wlr_scene_node_set_enabled(&view->sekai_csd_ring_tree->node, false);
		}
		return;
	}
	int bw = rc.theme->border_width;
	if (bw <= 0) {
		return;
	}
	if (!view->sekai_csd_ring_tree) {
		view->sekai_csd_ring_tree = wlr_scene_tree_create(view->scene_tree);
		if (!view->sekai_csd_ring_tree) {
			return;
		}
		for (int i = 0; i < 2; i++) {
			struct wlr_scene_rect *r = wlr_scene_rect_create(view->sekai_csd_ring_tree, 1, 1,
				rc.theme->window[i].border_color);
			if (!r) {
				continue;
			}
			wlr_scene_rect_set_sekai_ring(r, bw);
			r->accepts_input = false;
			wlr_scene_node_set_enabled(&r->node, (i == SSD_ACTIVE) == (view == server.active_view));
			view->sekai_csd_ring[i] = r;
		}
	}
	struct wlr_scene_node *tn = &view->sekai_csd_ring_tree->node;
	wlr_scene_node_set_enabled(tn, true);
	if (tn->parent && tn->link.next != &tn->parent->children) {
		wlr_scene_node_raise_to_top(tn);
	}
	int m = bw + 1;
	int r_in = MAX(radius, 0);
	for (int i = 0; i < 2; i++) {
		struct wlr_scene_rect *r = view->sekai_csd_ring[i];
		if (!r) {
			continue;
		}
		wlr_scene_rect_set_color(r, rc.theme->window[i].border_color);   /* 테마가 바뀌었을 수 있다 */
		wlr_scene_node_set_position(&r->node, -m, -m);
		wlr_scene_rect_set_size(r, view->current.width + 2 * m, view->current.height + 2 * m);
		wlr_scene_rect_set_corner_radii(r, (struct fx_corner_radii){
			.top_left = r_in, .top_right = r_in, .bottom_left = r_in, .bottom_right = r_in });
	}
}

void
ssd_sekai_round_content(struct view *view)
{
	if (!view || !view->content_tree) {
		return;
	}
	/*
	 * 테두리 고리는 늘 내용 위 — labwc 는 SSD(고리 포함)를 앱 내용 나무보다 먼저 만들어, 처음 뜬 뒤 내용이 고리
	 * 위에 올라가 오른쪽·아래 1px 이 가려졌다 (분수 배율). 커밋마다 맨 위인지 본다 (이미 맨 위면 아무것도 안 함)
	 */
	if (view->ssd && view->ssd->border.ring_tree) {
		struct wlr_scene_node *rn = &view->ssd->border.ring_tree->node;
		if (rn->parent && rn->link.next != &rn->parent->children) {
			wlr_scene_node_raise_to_top(rn);
		}
	}
	/*
	 * 내용은 테두리 안쪽 — 바깥 반지름에서 테두리 두께를 뺀다. 앱이 제목줄을 그리는 창(CSD — 탐색기·터미널 등)은
	 * 테두리가 없으니 네 모서리를 반지름 그대로 (WorldLink 는 모든 창을 decoration:rounding 으로 깎았다 — 우리 GTK
	 * 테마가 창 모서리를 거의 직각으로 그리는 이유). 최대화·전체 화면·타일·말아 올림은 각지게
	 */
	int radius = 0;
	bool csd = !view->ssd && view->ssd_mode == LAB_SSD_MODE_NONE;
	if (view->ssd) {
		radius = ssd_sekai_bottom_radius(view->ssd) - rc.theme->border_width;
	} else if (csd && view->maximized != VIEW_AXIS_BOTH && !view->fullscreen && !view->shaded
			&& !view->tiled && !view->tiled_region) {
		/* 테두리 고리 안쪽 — 겉으로 보이는 곡선이 SSD 창과 같게 (반지름 − 두께) */
		radius = rc.corner_radius - rc.theme->border_width;
	}
	sekai_csd_ring_update(view, csd, radius);
	struct wlr_surface *clip_surface = NULL;
	struct wlr_box clip = {0};
	if (csd && view->type == LAB_XDG_SHELL_VIEW && view->surface) {
		struct wlr_xdg_surface *xs = wlr_xdg_surface_try_from_wlr_surface(view->surface);
		if (xs && !wlr_box_empty(&xs->geometry)) {
			clip_surface = view->surface;
			clip = xs->geometry;            /* 표면 기준 — 본 표면 버퍼의 노드 기준과 같다 */
		}
	}
	struct sekai_round_ctx ctx = {
		.clip_surface = clip_surface,
		.clip = clip,
		.top = csd,
		.width = view->current.width,
		.height = view->current.height,
		.radius = MAX(radius, 0),
		.origin_x = view->content_tree->node.x,
		.origin_y = view->content_tree->node.y,
	};
	/*
	 * 좌표는 content_tree 기준 — 앱의 여백 보정(xdg geometry)은 wlroots 가 그 안쪽 노드에서 하므로 view->current 상자
	 * (0,0,w,h)와 같은 기준이다. content_tree 자기 위치는 창 여는 애니메이션이 옮겨 두는 값이라 뺀다
	 * (안 빼면 애니메이션 중에 불린 깎기가 다 어긋나고, 끝난 뒤엔 앱이 다시 그리기 전까지 안 불린다)
	 */
	wlr_scene_node_for_each_buffer(&view->content_tree->node, sekai_round_buffer, &ctx);
}

void
ssd_update_margin(struct ssd *ssd)
{
	if (!ssd) {
		return;
	}
	ssd->margin = ssd_thickness(ssd->view);
}

void
ssd_update_geometry(struct ssd *ssd)
{
	if (!ssd) {
		return;
	}

	struct view *view = ssd->view;
	assert(view);

	struct wlr_box cached = ssd->state.geometry;
	struct wlr_box current = view->current;

	int eff_width = current.width;
	int eff_height = view_effective_height(view, /* use_pending */ false);

	bool update_area = eff_width != cached.width || eff_height != cached.height;
	bool update_extents = update_area
		|| current.x != cached.x || current.y != cached.y;

	bool maximized = view->maximized == VIEW_AXIS_BOTH;
	bool squared = ssd_should_be_squared(ssd);

	bool state_changed = ssd->state.was_maximized != maximized
		|| ssd->state.was_shaded != view->shaded
		|| ssd->state.was_squared != squared
		|| ssd->state.was_omnipresent != view->visible_on_all_workspaces;

	/*
	 * (Un)maximization updates titlebar visibility with
	 * maximizedDecoration=none
	 */
	ssd_set_titlebar(ssd, view_titlebar_visible(view));

	if (update_extents) {
		ssd_extents_update(ssd);
	}

	if (update_area || state_changed) {
		ssd_titlebar_update(ssd);
		ssd_border_update(ssd);
		ssd_shadow_update(ssd);
		ssd_sekai_round_content(view);
	}

	if (update_extents) {
		ssd->state.geometry = current;
	}
}

void
ssd_set_titlebar(struct ssd *ssd, bool enabled)
{
	if (!ssd || ssd->titlebar.tree->node.enabled == enabled) {
		return;
	}
	wlr_scene_node_set_enabled(&ssd->titlebar.tree->node, enabled);
	ssd->titlebar.height = enabled ? rc.theme->titlebar_height : 0;
	ssd_border_update(ssd);
	ssd_extents_update(ssd);
	ssd_shadow_update(ssd);
	ssd->margin = ssd_thickness(ssd->view);
}

void
ssd_destroy(struct ssd *ssd)
{
	if (!ssd) {
		return;
	}

	/* Maybe reset hover view */
	struct view *view = ssd->view;
	if (server.hovered_button && node_view_from_node(
			server.hovered_button->node) == view) {
		server.hovered_button = NULL;
	}

	/* Destroy subcomponents */
	ssd_titlebar_destroy(ssd);
	ssd_border_destroy(ssd);
	ssd_extents_destroy(ssd);
	ssd_shadow_destroy(ssd);
	wlr_scene_node_destroy(&ssd->tree->node);

	free(ssd);
}

enum lab_ssd_mode
ssd_mode_parse(const char *mode)
{
	if (!mode) {
		return LAB_SSD_MODE_INVALID;
	}
	if (!strcasecmp(mode, "none")) {
		return LAB_SSD_MODE_NONE;
	} else if (!strcasecmp(mode, "border")) {
		return LAB_SSD_MODE_BORDER;
	} else if (!strcasecmp(mode, "full")) {
		return LAB_SSD_MODE_FULL;
	} else {
		return LAB_SSD_MODE_INVALID;
	}
}

void
ssd_set_active(struct ssd *ssd, bool active)
{
	if (!ssd) {
		return;
	}
	enum ssd_active_state active_state;
	FOR_EACH_ACTIVE_STATE(active_state) {
		wlr_scene_node_set_enabled(
			&ssd->border.subtrees[active_state].tree->node,
			active == active_state);
		if (ssd->border.subtrees[active_state].ring) {
			wlr_scene_node_set_enabled(
				&ssd->border.subtrees[active_state].ring->node,
				active == active_state);
		}
		wlr_scene_node_set_enabled(
			&ssd->titlebar.subtrees[active_state].tree->node,
			active == active_state);
		if (ssd->shadow.subtrees[active_state].tree) {
			wlr_scene_node_set_enabled(
				&ssd->shadow.subtrees[active_state].tree->node,
				active == active_state);
		}
	}
}

void
ssd_enable_shade(struct ssd *ssd, bool enable)
{
	if (!ssd) {
		return;
	}
	ssd_titlebar_update(ssd);
	ssd_border_update(ssd);
	wlr_scene_node_set_enabled(&ssd->extents.tree->node, !enable);
	ssd_shadow_update(ssd);
}

void
ssd_enable_keybind_inhibit_indicator(struct ssd *ssd, bool enable)
{
	if (!ssd) {
		return;
	}

	float *color = enable
		? rc.theme->window_toggled_keybinds_color
		: rc.theme->window[SSD_ACTIVE].border_color;
	wlr_scene_rect_set_color(ssd->border.subtrees[SSD_ACTIVE].top, color);
}

bool
ssd_debug_is_root_node(const struct ssd *ssd, struct wlr_scene_node *node)
{
	if (!ssd || !node) {
		return false;
	}
	return node == &ssd->tree->node;
}

const char *
ssd_debug_get_node_name(const struct ssd *ssd, struct wlr_scene_node *node)
{
	if (!ssd || !node) {
		return NULL;
	}
	if (node == &ssd->tree->node) {
		return "view->ssd";
	}
	if (node == &ssd->titlebar.subtrees[SSD_ACTIVE].tree->node) {
		return "titlebar.active";
	}
	if (node == &ssd->titlebar.subtrees[SSD_INACTIVE].tree->node) {
		return "titlebar.inactive";
	}
	if (node == &ssd->border.subtrees[SSD_ACTIVE].tree->node) {
		return "border.active";
	}
	if (node == &ssd->border.subtrees[SSD_INACTIVE].tree->node) {
		return "border.inactive";
	}
	if (node == &ssd->extents.tree->node) {
		return "extents";
	}
	return NULL;
}
