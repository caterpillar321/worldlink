// SPDX-License-Identifier: GPL-2.0-only
/*
 * SekaiOS: 창·셸 화면 애니메이션 — WorldLink(Hyprland 포크)의 animations 설정과 같은 곡선·시간·모양.
 *   (메인 PC 에서 WorldLink 를 10ms 간격으로 찍어 맞춤, 2026-12-05)
 *
 *   창 열기    windows 4 (400ms) sekaiOut slide — 가장 가까운 화면 가장자리에서 미끄러져 들어옴 · fade 5 (500ms) smooth
 *   창 닫기    windowsOut 3 (300ms) sekaiIn popin 85% (처음에 살짝 커졌다 줄어듦) · fade 500ms smooth
 *   최대화·스냅·복원  windows 400ms sekaiOut — 옛 상자에서 새 상자로
 *   최소화·복원  300ms sekaiIn → 85% · 400ms sekaiOut ← 85% (WorldLink 엔 없음 — 윈도우 11 처럼)
 *   셸 화면    layersIn 3 (300ms) sekaiOut popin 94% · fadeLayers 300ms smooth / layersOut 2 (200ms) smooth popin 96%
 *
 * wlroots 0.20·SceneFX 0.5 에는 변환 노드(wlroots MR 5482)가 없어서, 애니메이션하는 트리 안의 그림 조각(버퍼·사각형·그림자·
 * 흐림)마다 위치·크기에 비율을 곱하고 투명도를 바꾼다 — SceneFX 기반 합성기(Mango 등)와 같은 방법. 모든 조각을 트리의
 * 같은 기준점에서 절대 좌표로 계산·반올림한 뒤 부모와의 차이를 넣어 조각 사이에 틈이 생기지 않게 한다. 앱이 그 사이에
 * 바꾼 값(크기 등)은 새 원래 값으로 삼고, 끝나면 되돌린다. 닫기는 사라지는 순간의 트리를 복사해 그 복사본을 움직인다.
 * 진행은 출력 프레임마다(sekai_anim_output_frame) — 모니터 주사율에 맞춰.
 * 변환 노드가 wlroots·SceneFX 에 들어오면 라즈베리파이 애니메이션(labwc PR #3767) 방식으로 바꾼다.
 * 끄기: SEKAI_ANIM=0
 */
#include "sekai-anim.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/util/box.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/backend/interface.h>
#include <wlr/interfaces/wlr_output.h>
#include <drm_fourcc.h>
#include <limits.h>
#include <scenefx/types/wlr_scene.h>
#include <scenefx/types/fx/clipped_region.h>
#include <wlr/util/log.h>
#include "common/border.h"
#include "common/macros.h"
#include "common/mem.h"
#include "config/rcxml.h"
#include "labwc.h"
#include "output.h"
#include "ssd.h"
#include "view.h"
#include "workspaces.h"

/* ── 곡선 (CSS·Hyprland 와 같은 cubic-bezier) ─────────── */

struct bezier {
	double x1, y1, x2, y2;
};

static const struct bezier SEKAI_OUT = { 0.05, 0.9, 0.1, 1.02 };
static const struct bezier SEKAI_IN = { 0.36, 0.0, 0.66, -0.4 };
static const struct bezier SMOOTH = { 0.25, 0.1, 0.25, 1.0 };
/* 창 크기 바뀜(최대화·되돌리기·스냅) — 시작이 덜 급한 감속. SEKAI_OUT 은 처음 두 프레임에 거리의 57% 를 가고 남은 4% 를
 *   0.3초 넘게 기어가 "툭 튀고 질질 끄는" 느낌이었다 (사용자 지적, 12-07 — 프레임 단위로 잼) */
/* 12-07 2차: 윈도우 11 실측(60Hz)에 맞춤 — 첫 프레임 10%·3프레임 60%·5프레임 93% 뒤 꼬리. 늘어난 모습이 짧게만 보인다 */
static const struct bezier GEOMETRY = { 0.4, 0.85, 0.0, 1.0 };

static double
bez_axis(double a1, double a2, double t)
{
	double u = 1.0 - t;
	return 3 * u * u * t * a1 + 3 * u * t * t * a2 + t * t * t;
}

/* 진행률 x(0..1) → 곡선 값 y. x(t) 를 뉴턴법으로 풀고, 안 되면 이분법 */
static double
bez_eval(const struct bezier *b, double x)
{
	if (x <= 0.0) {
		return 0.0;
	}
	if (x >= 1.0) {
		return 1.0;
	}
	double t = x;
	for (int i = 0; i < 8; i++) {
		double cx = bez_axis(b->x1, b->x2, t) - x;
		if (fabs(cx) < 1e-5) {
			return bez_axis(b->y1, b->y2, t);
		}
		double u = 1.0 - t;
		double d = 3 * u * u * b->x1 + 6 * u * t * (b->x2 - b->x1) + 3 * t * t * (1.0 - b->x2);
		if (fabs(d) < 1e-6) {
			break;
		}
		t -= cx / d;
		if (t < 0.0 || t > 1.0) {
			break;
		}
	}
	double lo = 0.0, hi = 1.0;
	t = x;
	for (int i = 0; i < 40; i++) {
		double cx = bez_axis(b->x1, b->x2, t);
		if (fabs(cx - x) < 1e-6) {
			break;
		}
		if (cx < x) {
			lo = t;
		} else {
			hi = t;
		}
		t = (lo + hi) / 2;
	}
	return bez_axis(b->y1, b->y2, t);
}

/* ── 애니메이션 ───────────────────────────────────── */

struct anim_node {
	struct wl_list link;           /* anim.nodes */
	struct wlr_scene_node *node;
	struct wl_listener destroy;
	int ox, oy, ow, oh;            /* 원래 위치(부모 기준)·크기 */
	float oalpha;
	float ocolor[3];               /* 사각형·그림자의 원래 색 (알파가 곱해진 값 — wlroots 가 그렇게 섞는다) */
	int ax, ay, aw, ah;            /* 마지막으로 우리가 넣은 값 — 다른 쪽이 바꿨는지 알려고 */
	float aalpha;
	bool sized, has_alpha;
	/* CSD 창의 잘라 낼 상자(scenefx 0004 sekai_clip, 버퍼 기준) — 버퍼를 늘이고 줄일 때 같이 (안 그러면 늘어난 앱 그림자
	 *   여백이 상자 안으로 들어와 크롬·탐색기 최대화 되돌리기 때 어두운 사각형이 지나갔다 — 사용자 지적, 12-07) */
	struct wlr_box oclip, aclip;
	bool has_clip;
};

struct anim {
	struct wl_list link;           /* anims */
	struct view *view;             /* 복사본(닫기)이나 레이어면 NULL */
	struct wlr_scene_tree *tree;
	bool own_tree;                 /* 복사본 — 끝나면 지운다 */
	struct wl_list nodes;
	int64_t start_ns;
	int dur_ms, fade_ms;
	const struct bezier *curve, *fade_curve;
	/* 트리 좌표의 기준점(px, py)을 중심으로: 비율 (sx, sy), 이동 (tx, ty), 투명도 a */
	double sx0, sy0, sx1, sy1, tx0, ty0, tx1, ty1, a0, a1;
	double px, py;
	bool fixed_pivot;              /* 기준점을 준 그대로 (최대화·스냅 — 왼쪽 위 기준으로 계산했다) */
	/* 그림자 조각을 투명하게 (크기 애니메이션 — 창과 함께 2~3배로 커진 그림자가 진한 띠로 지나갔다). 끝나거나
	 *   취소되면 restore_all 이 원래 투명도로 되돌린다 */
	bool hide_shadow;
	int fade_delay_ms;             /* 사라지기(나타나기)를 이만큼 늦게 시작 */
	void (*done)(struct view *view);
	struct wl_listener tree_destroy;
};

static struct wl_list anims = { &anims, &anims };
static int enabled = -1;

static bool
anim_enabled(void)
{
	/* 설정(rc.xml <core><sekaiAnimations>, 다시 읽으면 바로) · 환경 변수 SEKAI_ANIM=0 (시험·문제 찾기) */
	if (enabled < 0) {
		const char *e = getenv("SEKAI_ANIM");
		enabled = !(e && !strcmp(e, "0"));
	}
	return enabled && rc.sekai_animations;
}

static int64_t
now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void
schedule_frames(void)
{
	struct output *output;
	wl_list_for_each(output, &server.outputs, link) {
		if (output_is_usable(output)) {
			wlr_output_schedule_frame(output->wlr_output);
		}
	}
}

/* ── 조각 ─────────────────────────────────────────── */

static void
node_size(struct wlr_scene_node *node, int *w, int *h, bool *sized)
{
	*w = *h = 0;
	*sized = false;
	switch (node->type) {
	case WLR_SCENE_NODE_BUFFER: {
		struct wlr_scene_buffer *b = wlr_scene_buffer_from_node(node);
		if (b->dst_width > 0 && b->dst_height > 0) {
			*w = b->dst_width;
			*h = b->dst_height;
		} else if (b->buffer) {
			*w = b->buffer->width;
			*h = b->buffer->height;
			if (b->transform & WL_OUTPUT_TRANSFORM_90) {
				int t = *w; *w = *h; *h = t;
			}
		}
		*sized = *w > 0 && *h > 0;
		break;
	}
	case WLR_SCENE_NODE_RECT: {
		struct wlr_scene_rect *r = wlr_scene_rect_from_node(node);
		*w = r->width;
		*h = r->height;
		*sized = true;
		break;
	}
	case WLR_SCENE_NODE_SHADOW: {
		struct wlr_scene_shadow *s = wlr_scene_shadow_from_node(node);
		*w = s->width;
		*h = s->height;
		*sized = true;
		break;
	}
	case WLR_SCENE_NODE_BLUR: {
		struct wlr_scene_blur *bl = wlr_scene_blur_from_node(node);
		*w = bl->width;
		*h = bl->height;
		*sized = true;
		break;
	}
	default:
		break;
	}
}

static void
set_size(struct wlr_scene_node *node, int w, int h)
{
	switch (node->type) {
	case WLR_SCENE_NODE_BUFFER:
		wlr_scene_buffer_set_dest_size(wlr_scene_buffer_from_node(node), w, h);
		break;
	case WLR_SCENE_NODE_RECT:
		wlr_scene_rect_set_size(wlr_scene_rect_from_node(node), w, h);
		break;
	case WLR_SCENE_NODE_SHADOW:
		wlr_scene_shadow_set_size(wlr_scene_shadow_from_node(node), w, h);
		break;
	case WLR_SCENE_NODE_BLUR:
		wlr_scene_blur_set_size(wlr_scene_blur_from_node(node), w, h);
		break;
	default:
		break;
	}
}

static bool
node_alpha(struct wlr_scene_node *node, float *a)
{
	switch (node->type) {
	case WLR_SCENE_NODE_BUFFER:
		*a = wlr_scene_buffer_from_node(node)->opacity;
		return true;
	case WLR_SCENE_NODE_RECT:
		*a = wlr_scene_rect_from_node(node)->color[3];
		return true;
	case WLR_SCENE_NODE_SHADOW:
		*a = wlr_scene_shadow_from_node(node)->color[3];
		return true;
	case WLR_SCENE_NODE_BLUR:
		*a = wlr_scene_blur_from_node(node)->alpha;
		return true;
	default:
		return false;
	}
}

/*
 * 사각형·그림자 색은 알파가 곱해진 값으로 섞인다 (wlroots·SceneFX) — 알파만 줄이고 RGB 를 두면 사라지기는커녕
 * 밝은 윤곽으로 남았다 (창을 닫을 때 테두리 잔상, 열 때 첫 프레임 테두리 — 메인 PC 녹화로 확인). 원래 색에 비율을 곱한다
 */
static void
set_alpha(struct anim_node *an, struct wlr_scene_node *node, float a)
{
	float k = an->oalpha > 0.0001f ? a / an->oalpha : 0.0f;
	switch (node->type) {
	case WLR_SCENE_NODE_BUFFER:
		wlr_scene_buffer_set_opacity(wlr_scene_buffer_from_node(node), a);
		break;
	case WLR_SCENE_NODE_RECT: {
		struct wlr_scene_rect *r = wlr_scene_rect_from_node(node);
		float c[4] = { an->ocolor[0] * k, an->ocolor[1] * k, an->ocolor[2] * k, a };
		wlr_scene_rect_set_color(r, c);
		break;
	}
	case WLR_SCENE_NODE_SHADOW: {
		struct wlr_scene_shadow *s = wlr_scene_shadow_from_node(node);
		float c[4] = { an->ocolor[0] * k, an->ocolor[1] * k, an->ocolor[2] * k, a };
		wlr_scene_shadow_set_color(s, c);
		break;
	}
	case WLR_SCENE_NODE_BLUR:
		wlr_scene_blur_set_alpha(wlr_scene_blur_from_node(node), a);
		break;
	default:
		break;
	}
}

static void
handle_node_destroy(struct wl_listener *listener, void *data)
{
	struct anim_node *an = wl_container_of(listener, an, destroy);
	wl_list_remove(&an->destroy.link);
	wl_list_remove(&an->link);
	free(an);
}

static struct anim_node *
find_node(struct anim *anim, struct wlr_scene_node *node)
{
	struct anim_node *an;
	wl_list_for_each(an, &anim->nodes, link) {
		if (an->node == node) {
			return an;
		}
	}
	return NULL;
}

static void
remember_color(struct anim_node *an, struct wlr_scene_node *node)
{
	const float *c = NULL;
	if (node->type == WLR_SCENE_NODE_RECT) {
		c = wlr_scene_rect_from_node(node)->color;
	} else if (node->type == WLR_SCENE_NODE_SHADOW) {
		c = wlr_scene_shadow_from_node(node)->color;
	}
	if (c) {
		an->ocolor[0] = c[0];
		an->ocolor[1] = c[1];
		an->ocolor[2] = c[2];
	}
}

static struct anim_node *
track(struct anim *anim, struct wlr_scene_node *node)
{
	struct anim_node *an = znew(*an);
	an->node = node;
	an->ox = an->ax = node->x;
	an->oy = an->ay = node->y;
	node_size(node, &an->ow, &an->oh, &an->sized);
	an->aw = an->ow;
	an->ah = an->oh;
	an->has_alpha = node_alpha(node, &an->oalpha);
	an->aalpha = an->oalpha;
	remember_color(an, node);
	if (node->type == WLR_SCENE_NODE_BUFFER) {
		struct wlr_scene_buffer *b = wlr_scene_buffer_from_node(node);
		if (!wlr_box_empty(&b->sekai_clip)) {
			an->oclip = an->aclip = b->sekai_clip;
			an->has_clip = true;
		}
	}
	an->destroy.notify = handle_node_destroy;
	wl_signal_add(&node->events.destroy, &an->destroy);
	wl_list_insert(&anim->nodes, &an->link);
	return an;
}

/*
 * 트리 아래 조각마다 원래 절대 위치(기준 = 트리)에 변환을 걸고, 반올림한 절대 좌표에서 부모의 반올림한 절대 좌표를
 * 빼 부모 기준 위치로 넣는다 — 이웃한 조각(제목줄·내용·테두리)의 가장자리가 같은 값으로 반올림되어 틈이 안 생긴다.
 */
struct xf {
	double sx, sy, tx, ty, px, py;
	float a;
};

static inline long
map_x(const struct xf *x, double v)
{
	return lround(x->px + (v - x->px) * x->sx + x->tx);
}

static inline long
map_y(const struct xf *x, double v)
{
	return lround(x->py + (v - x->py) * x->sy + x->ty);
}

static void
apply_subtree(struct anim *anim, struct wlr_scene_tree *tree, const struct xf *x,
		double parent_ox, double parent_oy, long parent_nx, long parent_ny, bool shadow)
{
	struct wlr_scene_node *child;
	wl_list_for_each(child, &tree->children, link) {
		bool in_shadow = shadow;
		if (!in_shadow && anim->hide_shadow && anim->view && child->type == WLR_SCENE_NODE_TREE) {
			struct wlr_scene_tree *st = ssd_sekai_shadow_tree(anim->view);
			in_shadow = (st && child == &st->node)
				|| (anim->view->sekai_csd_shadow_tree && child == &anim->view->sekai_csd_shadow_tree->node);
		}
		struct anim_node *an = find_node(anim, child);
		if (!an) {
			an = track(anim, child);
		} else {
			/* 우리가 넣은 값과 다르면 다른 쪽(앱·labwc)이 바꾼 것 — 그 값을 원래 값으로 */
			if (child->x != an->ax || child->y != an->ay) {
				an->ox = child->x;
				an->oy = child->y;
			}
			int w, h;
			bool sized;
			node_size(child, &w, &h, &sized);
			if (sized && (w != an->aw || h != an->ah)) {
				an->ow = w;
				an->oh = h;
				an->sized = true;
			}
			float cur;
			if (an->has_alpha && node_alpha(child, &cur) && fabsf(cur - an->aalpha) > 0.002f) {
				an->oalpha = cur;
				remember_color(an, child);
			}
		}
		double abs_x = parent_ox + an->ox, abs_y = parent_oy + an->oy;
		long nx = map_x(x, abs_x), ny = map_y(x, abs_y);
		an->ax = (int)(nx - parent_nx);
		an->ay = (int)(ny - parent_ny);
		wlr_scene_node_set_position(child, an->ax, an->ay);
		if (an->sized) {
			an->aw = (int)fmax(1, map_x(x, abs_x + an->ow) - nx);
			an->ah = (int)fmax(1, map_y(x, abs_y + an->oh) - ny);
			set_size(child, an->aw, an->ah);
		}
		if (child->type == WLR_SCENE_NODE_BUFFER) {
			struct wlr_scene_buffer *b = wlr_scene_buffer_from_node(child);
			if (!wlr_box_empty(&b->sekai_clip) && (!an->has_clip || !wlr_box_equal(&b->sekai_clip, &an->aclip))) {
				an->oclip = b->sekai_clip;       /* labwc 가 새로 넣은 상자 (앱 커밋) — 그것을 원래 값으로 */
				an->has_clip = true;
			}
			if (an->has_clip && !wlr_box_empty(&b->sekai_clip)) {
				long cx0 = map_x(x, abs_x + an->oclip.x), cy0 = map_y(x, abs_y + an->oclip.y);
				long cx1 = map_x(x, abs_x + an->oclip.x + an->oclip.width);
				long cy1 = map_y(x, abs_y + an->oclip.y + an->oclip.height);
				an->aclip = (struct wlr_box){ (int)(cx0 - nx), (int)(cy0 - ny),
					(int)fmax(1, cx1 - cx0), (int)fmax(1, cy1 - cy0) };
				wlr_scene_buffer_set_sekai_clip(b, &an->aclip);
			}
		}
		if (an->has_alpha) {
			an->aalpha = in_shadow ? 0.0f : an->oalpha * x->a;
			set_alpha(an, child, an->aalpha);
		}
		if (child->type == WLR_SCENE_NODE_TREE) {
			apply_subtree(anim, wlr_scene_tree_from_node(child), x, abs_x, abs_y, nx, ny, in_shadow);
		}
	}
}

static void
restore_all(struct anim *anim)
{
	struct anim_node *an, *tmp;
	wl_list_for_each_safe(an, tmp, &anim->nodes, link) {
		if (an->node->x == an->ax && an->node->y == an->ay) {
			wlr_scene_node_set_position(an->node, an->ox, an->oy);
		}
		if (an->sized) {
			int w, h;
			bool sized;
			node_size(an->node, &w, &h, &sized);
			if (w == an->aw && h == an->ah) {
				set_size(an->node, an->ow, an->oh);
			}
		}
		float cur;
		if (an->has_alpha && node_alpha(an->node, &cur) && fabsf(cur - an->aalpha) < 0.002f) {
			set_alpha(an, an->node, an->oalpha);
		}
		if (an->has_clip && an->node->type == WLR_SCENE_NODE_BUFFER) {
			struct wlr_scene_buffer *b = wlr_scene_buffer_from_node(an->node);
			if (wlr_box_equal(&b->sekai_clip, &an->aclip)) {
				wlr_scene_buffer_set_sekai_clip(b, &an->oclip);
			}
		}
		wl_list_remove(&an->destroy.link);
		wl_list_remove(&an->link);
		free(an);
	}
}

static void anim_free(struct anim *anim, bool run_done);

static bool
running_for_tree(struct wlr_scene_tree *tree)
{
	struct anim *anim;
	wl_list_for_each(anim, &anims, link) {
		if (anim->tree == tree) {
			return true;
		}
	}
	return false;
}

static void
step(struct anim *anim, int64_t now)
{
	/* 처음 뜨는 창은 map 순간에 크기를 아직 모를 수 있다 — 크기가 잡히는 첫 프레임에 가운데를 정한다 */
	/* (최대화·스냅은 왼쪽 위(0,0) 기준으로 비율·이동을 계산했으니 건너뛴다 — 가운데로 옮기면 첫 프레임이 오른쪽 아래로
	 *   튀고 한쪽 변만 늘어나 보였다, 메인 PC 녹화로 확인) */
	if (anim->view && !anim->fixed_pivot && anim->px == 0 && anim->py == 0 && anim->sx0 != 1.0) {
		anim->px = anim->view->current.width / 2.0;
		anim->py = anim->view->current.height / 2.0;
	}
	double el = (double)(now - anim->start_ns) / 1e6;
	double k = bez_eval(anim->curve, fmin(1.0, fmax(0.0, el / anim->dur_ms)));
	double ka = bez_eval(anim->fade_curve, fmin(1.0, fmax(0.0, (el - anim->fade_delay_ms) / anim->fade_ms)));
	struct xf x = {
		.sx = anim->sx0 + (anim->sx1 - anim->sx0) * k,
		.sy = anim->sy0 + (anim->sy1 - anim->sy0) * k,
		.tx = anim->tx0 + (anim->tx1 - anim->tx0) * k,
		.ty = anim->ty0 + (anim->ty1 - anim->ty0) * k,
		.px = anim->px, .py = anim->py,
		.a = (float)fmin(1.0, fmax(0.0, anim->a0 + (anim->a1 - anim->a0) * ka)),
	};
	apply_subtree(anim, anim->tree, &x, 0, 0, 0, 0, false);
}

void
sekai_anim_output_frame(void)
{
	if (wl_list_empty(&anims)) {
		return;
	}
	int64_t now = now_ns();
	struct anim *anim, *tmp;
	wl_list_for_each_safe(anim, tmp, &anims, link) {
		double el = (double)(now - anim->start_ns) / 1e6;
		if (el >= anim->dur_ms && el >= anim->fade_delay_ms + anim->fade_ms) {
			anim_free(anim, true);
			continue;
		}
		step(anim, now);
	}
	if (!wl_list_empty(&anims)) {
		schedule_frames();
	}
}

static void
handle_tree_destroy(struct wl_listener *listener, void *data)
{
	struct anim *anim = wl_container_of(listener, anim, tree_destroy);
	anim->tree = NULL;               /* 트리가 먼저 사라졌다 (창이 닫힘) — 조각 기록은 각자 destroy 로 지워진다 */
	anim_free(anim, false);
}

static void
anim_free(struct anim *anim, bool run_done)
{
	wl_list_remove(&anim->link);
	wl_list_remove(&anim->tree_destroy.link);
	/* 최소화: 먼저 숨기고 나서 되돌린다 — 반대면 원래 크기가 한 프레임 번쩍인다 */
	if (run_done && anim->done && anim->view) {
		anim->done(anim->view);
	}
	if (anim->tree) {
		restore_all(anim);
	}
	struct anim_node *an, *tmp;
	wl_list_for_each_safe(an, tmp, &anim->nodes, link) {
		wl_list_remove(&an->destroy.link);
		wl_list_remove(&an->link);
		free(an);
	}
	if (anim->own_tree && anim->tree) {
		wlr_scene_node_destroy(&anim->tree->node);
	}
	free(anim);
}

static void
cancel_for_tree(struct wlr_scene_tree *tree)
{
	struct anim *anim, *tmp;
	wl_list_for_each_safe(anim, tmp, &anims, link) {
		if (anim->tree == tree) {
			anim_free(anim, false);
		}
	}
}

struct anim_spec {
	int dur_ms, fade_ms;
	const struct bezier *curve, *fade_curve;
	double sx0, sy0, sx1, sy1, tx0, ty0, tx1, ty1, a0, a1;
	bool fixed_pivot;
	int fade_delay_ms;
};

static struct anim *
start(struct view *view, struct wlr_scene_tree *tree, bool own, const struct anim_spec *s,
		double px, double py, void (*done)(struct view *))
{
	struct anim *anim = znew(*anim);
	anim->view = view;
	anim->tree = tree;
	anim->own_tree = own;
	wl_list_init(&anim->nodes);
	anim->start_ns = now_ns();
	anim->dur_ms = s->dur_ms;
	anim->fade_ms = s->fade_ms;
	anim->fade_delay_ms = s->fade_delay_ms;
	anim->curve = s->curve;
	anim->fade_curve = s->fade_curve;
	anim->sx0 = s->sx0; anim->sy0 = s->sy0; anim->sx1 = s->sx1; anim->sy1 = s->sy1;
	anim->tx0 = s->tx0; anim->ty0 = s->ty0; anim->tx1 = s->tx1; anim->ty1 = s->ty1;
	anim->a0 = s->a0; anim->a1 = s->a1;
	anim->px = px;
	anim->py = py;
	anim->fixed_pivot = s->fixed_pivot;
	anim->done = done;
	anim->tree_destroy.notify = handle_tree_destroy;
	wl_signal_add(&tree->node.events.destroy, &anim->tree_destroy);
	wl_list_insert(&anims, &anim->link);
	step(anim, anim->start_ns);     /* 첫 프레임부터 시작 모양으로 — 번쩍임 없이 */
	schedule_frames();
	return anim;
}

static bool
animatable(struct view *view)
{
	return anim_enabled() && view && view->scene_tree && !view->fullscreen;
}

/* ── 창 ───────────────────────────────────────────── */

/* 창(장식 포함)이 가장 가까운 화면 가장자리 밖으로 완전히 나가는 이동 — Hyprland 의 windows slide 와 같게 */
static void
slide_from_nearest_edge(struct view *view, double *tx, double *ty)
{
	*tx = *ty = 0;
	if (!view->output || !view->output->wlr_output) {
		return;
	}
	struct wlr_box out;
	wlr_output_layout_get_box(server.output_layout, view->output->wlr_output, &out);
	struct border m = { 0 };
	if (view->ssd) {
		m = ssd_get_margin(view->ssd);
	}
	int x = view->pending.x - m.left, y = view->pending.y - m.top;
	int w = view->pending.width + m.left + m.right, h = view->pending.height + m.top + m.bottom;
	if (w <= 0 || h <= 0 || wlr_box_empty(&out)) {
		return;
	}
	/*
	 * 다른 모니터와 맞닿은 가장자리는 빼고 고른다 — 그쪽에서 미끄러져 오면 창이 옆 화면을 지나 들어왔다
	 * (가장자리 바로 바깥, 창 가운데 높이·너비의 점이 다른 출력 안이면 맞닿은 것). 다 맞닿았으면 미끄러짐 없이 나타나기만
	 */
	int cx = x + w / 2, cy = y + h / 2;
	struct { int d; double tx, ty; double px, py; } e[4] = {
		{ cy - out.y, 0, -(y + h - out.y), cx, out.y - 2 },
		{ out.y + out.height - cy, 0, out.y + out.height - y, cx, out.y + out.height + 2 },
		{ cx - out.x, -(x + w - out.x), 0, out.x - 2, cy },
		{ out.x + out.width - cx, out.x + out.width - x, 0, out.x + out.width + 2, cy },
	};
	int best = -1;
	for (int i = 0; i < 4; i++) {
		if (wlr_output_layout_output_at(server.output_layout, e[i].px, e[i].py)) {
			continue;
		}
		if (best < 0 || e[i].d < e[best].d) {
			best = i;
		}
	}
	if (best >= 0) {
		*tx = e[best].tx;
		*ty = e[best].ty;
	}
}

/*
 * 사라지기 직전 잡기: 앱이 스스로 창을 내릴 때는 빈 버퍼를 커밋하는데(foot·GTK 등), 그 상태가 반영되면 장면의 버퍼가
 * 먼저 비어 버려 unmap 때 복사하면 내용이 없다. 그래서 앱이 커밋을 부른 순간(상태 반영 전, client_commit)에 빈 버퍼면
 * 그때 복사한다. 앱이 그냥 끝나 표면이 없어지는 경우는 버퍼가 남아 있어 unmap 때 복사하면 된다.
 */
struct close_watch {
	struct wl_list link;
	struct wlr_surface *surface;
	struct view *view;                 /* 창 — 아니면 레이어 */
	struct wlr_scene_tree *tree;
	enum sekai_layer_anim kind;
	bool taken;                        /* 이미 복사해 애니메이션 중 */
	struct wl_listener client_commit;
	struct wl_listener surface_destroy;
};
static struct wl_list watches = { &watches, &watches };

static void close_view_now(struct view *view);
static void unmap_layer_now(struct wlr_scene_tree *tree, int width, int height, enum sekai_layer_anim kind);

static void
watch_free(struct close_watch *w)
{
	wl_list_remove(&w->link);
	wl_list_remove(&w->client_commit.link);
	wl_list_remove(&w->surface_destroy.link);
	free(w);
}

static void
handle_watch_client_commit(struct wl_listener *listener, void *data)
{
	struct close_watch *w = wl_container_of(listener, w, client_commit);
	struct wlr_surface *s = w->surface;
	if (w->taken || !(s->pending.committed & WLR_SURFACE_STATE_BUFFER) || s->pending.buffer) {
		return;
	}
	w->taken = true;                   /* 빈 버퍼 = 곧 사라진다 — 그림이 아직 남아 있는 지금 복사 */
	if (w->view) {
		close_view_now(w->view);
	} else {
		unmap_layer_now(w->tree, s->current.width, s->current.height, w->kind);
	}
}

static void
handle_watch_surface_destroy(struct wl_listener *listener, void *data)
{
	struct close_watch *w = wl_container_of(listener, w, surface_destroy);
	watch_free(w);
}

static struct close_watch *
find_watch(struct view *view, struct wlr_scene_tree *tree)
{
	struct close_watch *w;
	wl_list_for_each(w, &watches, link) {
		if ((view && w->view == view) || (tree && w->tree == tree)) {
			return w;
		}
	}
	return NULL;
}

static void
watch_surface(struct wlr_surface *surface, struct view *view, struct wlr_scene_tree *tree,
		enum sekai_layer_anim kind)
{
	if (!surface) {
		return;
	}
	struct close_watch *w = find_watch(view, tree);
	if (w) {
		watch_free(w);
	}
	w = znew(*w);
	w->surface = surface;
	w->view = view;
	w->tree = tree;
	w->kind = kind;
	w->client_commit.notify = handle_watch_client_commit;
	wl_signal_add(&surface->events.client_commit, &w->client_commit);
	w->surface_destroy.notify = handle_watch_surface_destroy;
	wl_signal_add(&surface->events.destroy, &w->surface_destroy);
	wl_list_insert(&watches, &w->link);
}

/* unmap 때: 이미 커밋 순간에 복사했으면 true (감시는 여기서 끝) */
static bool
watch_taken_and_clear(struct view *view, struct wlr_scene_tree *tree)
{
	struct close_watch *w = find_watch(view, tree);
	if (!w) {
		return false;
	}
	bool taken = w->taken;
	watch_free(w);
	return taken;
}

void
sekai_anim_open(struct view *view)
{
	if (anim_enabled() && view && view->surface && view->type == LAB_XDG_SHELL_VIEW) {
		watch_surface(view->surface, view, NULL, SEKAI_LAYER_ANIM_NONE);
	}
	if (!animatable(view) || view->minimized) {
		return;
	}
	cancel_for_tree(view->scene_tree);
	double tx, ty;
	slide_from_nearest_edge(view, &tx, &ty);
	struct anim_spec s = { 400, 500, &SEKAI_OUT, &SMOOTH,
		1.0, 1.0, 1.0, 1.0, tx, ty, 0, 0, 0.0, 1.0 };
	start(view, view->scene_tree, false, &s, 0, 0, NULL);
}

bool
sekai_anim_minimize(struct view *view, void (*done)(struct view *view))
{
	if (!animatable(view) || !view->scene_tree->node.enabled) {
		return false;
	}
	cancel_for_tree(view->scene_tree);
	static const struct anim_spec s = { 300, 300, &SEKAI_IN, &SMOOTH,
		1.0, 1.0, 0.85, 0.85, 0, 0, 0, 0, 1.0, 0.0 };
	start(view, view->scene_tree, false, &s, view->current.width / 2.0,
		view->current.height / 2.0, done);
	return true;
}

void
sekai_anim_unminimize(struct view *view)
{
	if (!animatable(view)) {
		return;
	}
	cancel_for_tree(view->scene_tree);
	static const struct anim_spec s = { 400, 400, &SEKAI_OUT, &SMOOTH,
		0.85, 0.85, 1.0, 1.0, 0, 0, 0, 0, 0.0, 1.0 };
	start(view, view->scene_tree, false, &s, view->current.width / 2.0,
		view->current.height / 2.0, NULL);
}

/* 최대화·스냅·복원: 바뀌기 전 상자를 기억해 두었다가 새 상자로 바뀌는 순간(view_moved) 옛 상자에서 늘려 보인다 */
struct geo_pending {
	struct wl_list link;
	struct view *view;
	struct wlr_box from;
	int64_t at_ns;
	struct wlr_scene_tree *snap;     /* 바뀌기 직전 모습 (한 장으로 평탄화, 꺼 둔 채) — 작아질 때 위에 얹어 사라지게 */
};
static struct wl_list geo_pendings = { &geo_pendings, &geo_pendings };
static struct wlr_scene_tree *snapshot(struct wlr_scene_tree *src, struct wlr_scene_tree *force, bool at_root);
static void flatten_copy(struct wlr_scene_tree *copy, float scale);

static void
geo_pending_free(struct geo_pending *p)
{
	if (p->snap) {
		wlr_scene_node_destroy(&p->snap->node);
	}
	wl_list_remove(&p->link);
	free(p);
}

static void
geo_take_snap(struct geo_pending *p, struct view *view)
{
	if (p->snap) {
		wlr_scene_node_destroy(&p->snap->node);
		p->snap = NULL;
	}
	if (!view->scene_tree->node.enabled) {
		return;
	}
	p->snap = snapshot(view->scene_tree, view->content_tree, false);
	if (p->snap) {
		flatten_copy(p->snap, view->output && view->output->wlr_output ? view->output->wlr_output->scale : 1.0f);
		wlr_scene_node_set_enabled(&p->snap->node, false);
	}
}

void
sekai_anim_geometry_begin(struct view *view)
{
	/*
	 * 끌어서 스냅·크기 조절 중이면 건너뛴다 — 그런데 labwc 는 창 위에서 단추를 누르기만 해도 끌기를 대비해
	 * grabbed_view 를 붙여 둔다(interactive_set_grab_context). 그것만 보면 제목줄의 최대화 단추를 누를 때도 끄는 중으로
	 * 알고 애니메이션을 건너뛰었다 (P5405: "버튼을 직접 누르면 적용 안 됨"). 실제로 끌거나 크기를 바꾸는 중일 때만
	 */
	bool dragging = server.grabbed_view == view && server.input_mode != LAB_INPUT_STATE_PASSTHROUGH;
	if (!animatable(view) || !view->mapped || view->minimized || dragging
			|| view->current.width <= 0 || view->current.height <= 0) {
		return;
	}
	struct geo_pending *p;
	wl_list_for_each(p, &geo_pendings, link) {
		if (p->view == view) {
			p->from = view->current;
			p->at_ns = now_ns();
			geo_take_snap(p, view);
			return;
		}
	}
	p = znew(*p);
	p->view = view;
	p->from = view->current;
	p->at_ns = now_ns();
	wl_list_insert(&geo_pendings, &p->link);
	geo_take_snap(p, view);
}

void
sekai_anim_view_moved(struct view *view)
{
	struct geo_pending *p, *tmp;
	wl_list_for_each_safe(p, tmp, &geo_pendings, link) {
		if (p->view != view) {
			continue;
		}
		/* 0.5초 안에 크기가 실제로 바뀌었을 때만 (앱이 응답 않으면 버린다) */
		if (now_ns() - p->at_ns > 500000000LL) {
			geo_pending_free(p);
			return;
		}
		struct wlr_box to = view->current, from = p->from;
		if (to.width == from.width && to.height == from.height) {
			return;                  /* 아직 위치만 — 크기가 바뀌는 커밋을 기다린다 */
		}
		struct wlr_scene_tree *snap = p->snap;
		p->snap = NULL;
		geo_pending_free(p);
		/* 열기·복원 애니메이션이 도는 중이면(셸이 첫 창을 기억한 크기로 옮길 때 등) 끊지 않는다 — 진행 중인 애니메이션이
		 *   새 위치·크기를 원래 값으로 받아 그대로 따라간다 */
		if (to.width <= 0 || to.height <= 0 || running_for_tree(view->scene_tree)) {
			if (snap) {
				wlr_scene_node_destroy(&snap->node);
			}
			return;
		}
		/* 새 상자 기준 좌표에서 옛 상자로 보이게 (비율 = 옛/새, 이동 = 옛 위치 − 새 위치) 시작해 제자리로 */
		/* 230ms — 윈도우처럼 빠르게 (사용자: "속도 자체도 좀 더 빠르게", 300ms 에서) */
		struct anim_spec s = { 250, 1, &GEOMETRY, &SMOOTH,
			(double)from.width / to.width, (double)from.height / to.height, 1.0, 1.0,
			from.x - to.x, from.y - to.y, 0, 0, 1.0, 1.0, true };
		struct anim *ga = start(view, view->scene_tree, false, &s, 0, 0, NULL);
		if (ga) {
			ga->hide_shadow = true;
		}
		/*
		 * 작아질 때(최대화 → 창으로 등): 새 창 그림을 옛 큰 상자까지 늘리면 첫 순간 흐릿하게 확대된 창이 보였다 (프레임 40 —
		 * 제목줄 글자가 커짐). 바뀌기 직전 모습을 위에 얹어 함께 새 상자로 바꾸면서 사라지게 — 밑의 새 창이 드러난다
		 */
		/*
		 * 커질 때(최대화)도 — 크롬 등은 큰 크기의 첫 그림을 내용이 왼쪽 위에 옛 배치로 남은 채(나머지는 빈) 보내고 약
		 * 150ms 뒤에야 제대로 다시 그린다 (반중력 창 프레임 111~119 → 120 에서 내용이 한꺼번에 바뀌어 "튀었다").
		 * 작은 창의 옛 모습을 150ms 까지 덮어 그 덜 그린 그림을 가린다 (키운 그림이라 잠깐 흐릿한 편이 낫다)
		 */
		if (snap) {
			wlr_scene_node_set_enabled(&snap->node, true);
			wlr_scene_node_raise_to_top(&snap->node);
			/*
			 * 옛 모습은 처음 2/3 동안 불투명 — 같은 경로로 움직이는 밑의 새 창을 완전히 가려, 배치가 다른 두 그림
			 * (사이드바 폭·글자 자리)이 겹쳐 글자가 두 겹으로 출렁이지 않게 (사용자 지적 "내용물이 튄다", 12-07 —
			 * 크롬 프레임 117~123 에 "Welcome back" 이 두 군데). 윈도우 11 처럼 빠르게 움직이는 앞부분(50~150ms)에 넘어간다 — 느린 중간에 섞으면 두 겹이 보였고(sekai58), 끝에 바꾸면 배치가 바뀌며 "틱" 했다(sekai59). 150ms 는 크롬이 새 크기로 다 그리는 시간
			 */
			struct anim_spec cs = { 250, 100, &GEOMETRY, &SMOOTH,
				1.0, 1.0, (double)to.width / from.width, (double)to.height / from.height,
				0, 0, to.x - from.x, to.y - from.y, 1.0, 0.0, true, 50 };
			start(NULL, snap, true, &cs, 0, 0, NULL);
		}
		return;
	}
}

/* 닫기·셸 화면 사라짐: 사라지기 직전의 트리를 복사해 그 자리에 둔다 */
/* force: 꺼져 있어도 복사할 트리 — 창이 닫히는 순간 wlroots 가 본문(앱 표면) 트리를 먼저 끈다 */
static void
copy_tree(struct wlr_scene_tree *dst, struct wlr_scene_tree *src, struct wlr_scene_tree *force)
{
	/* 본문 트리 안쪽(앱 표면들)은 켜짐과 상관없이 모두 — 바깥(제목줄 단추의 마우스 올림 그림 등)은 켜진 것만 */
	bool inside = force && src == force;
	struct wlr_scene_node *child;
	wl_list_for_each(child, &src->children, link) {
		if (!inside && !child->enabled && !(force && child == &force->node)) {
			continue;
		}
		switch (child->type) {
		case WLR_SCENE_NODE_TREE: {
			struct wlr_scene_tree *t = wlr_scene_tree_create(dst);
			if (t) {
				wlr_scene_node_set_position(&t->node, child->x, child->y);
				/* 본문 트리 안쪽이면 그 아래도 모두 */
				copy_tree(t, wlr_scene_tree_from_node(child), inside ? wlr_scene_tree_from_node(child) : force);
			}
			break;
		}
		case WLR_SCENE_NODE_BUFFER: {
			struct wlr_scene_buffer *b = wlr_scene_buffer_from_node(child);
			/* 닫히는 순간엔 앱 표면의 장면 버퍼가 이미 비었을 수 있다 — 표면에 남은 마지막 버퍼를 쓴다 (Mango 와 같게) */
			struct wlr_buffer *buf = b->buffer;
			int dw = b->dst_width, dh = b->dst_height;
			struct wlr_scene_surface *ss = wlr_scene_surface_try_from_buffer(b);
			if (!buf && ss && ss->surface && ss->surface->buffer) {
				buf = &ss->surface->buffer->base;
				if (dw <= 0 || dh <= 0) {
					dw = ss->surface->current.width;
					dh = ss->surface->current.height;
				}
			}
			if (!buf) {
				break;
			}
			struct wlr_scene_buffer *c = wlr_scene_buffer_create(dst, buf);
			if (!c) {
				break;
			}
			wlr_scene_node_set_position(&c->node, child->x, child->y);
			if (b->buffer) {
				wlr_scene_buffer_set_source_box(c, &b->src_box);
			}
			wlr_scene_buffer_set_dest_size(c, dw, dh);
			wlr_scene_buffer_set_transform(c, b->transform);
			wlr_scene_buffer_set_opacity(c, b->opacity);
			wlr_scene_buffer_set_filter_mode(c, b->filter_mode);
			wlr_scene_buffer_set_corner_radii(c, b->corners);
			/* CSD 창의 잘라 낼 상자도 — 안 옮기면 닫기·크기 애니메이션 복사본에 앱 그림자 여백이 어둡게 비쳤다 */
			if (!wlr_box_empty(&b->sekai_clip)) {
				wlr_scene_buffer_set_sekai_clip(c, &b->sekai_clip);
			}
			break;
		}
		case WLR_SCENE_NODE_RECT: {
			struct wlr_scene_rect *r = wlr_scene_rect_from_node(child);
			struct wlr_scene_rect *c = wlr_scene_rect_create(dst, r->width, r->height, r->color);
			if (c) {
				wlr_scene_node_set_position(&c->node, child->x, child->y);
				wlr_scene_rect_set_corner_radii(c, r->corners);
				/* 아래 둥근 테두리(0012)는 안쪽을 잘라 낸 U 자 — 안 옮기면 복사본이 꽉 찬 띠로 보였다 */
				wlr_scene_rect_set_clipped_region(c, r->clipped_region);
				wlr_scene_rect_set_sekai_ring(c, r->sekai_ring);     /* 테두리 고리 (scenefx 0003) */
			}
			break;
		}
		case WLR_SCENE_NODE_SHADOW: {
			/* 앱이 제목줄을 그리는 창의 그림자(SceneFX) — 안 옮기면 열고 닫을 때 그림자가 툭 나타나고 사라졌다 */
			struct wlr_scene_shadow *sh = wlr_scene_shadow_from_node(child);
			struct wlr_scene_shadow *c = wlr_scene_shadow_create(dst, sh->width, sh->height,
				sh->corner_radius, sh->blur_sigma, sh->color);
			if (c) {
				wlr_scene_node_set_position(&c->node, child->x, child->y);
				wlr_scene_shadow_set_clipped_region(c, sh->clipped_region);
			}
			break;
		}
		default:
			break;                  /* 흐림은 복사하지 않는다 */
		}
	}
}

/*
 * at_root: 셸 화면(레이어) — labwc 는 출력의 레이어 층(output->layer_tree[i]) 자식이 모두 진짜 레이어라고 여겨
 * 꼬리표(node->data) 없는 복사본이 끼면 assert 로 죽는다. 그래서 복사본은 장면 맨 위 트리에 두고, 원본을 담은
 * 맨 위 층 바로 위에 놓아 겹침 순서를 지킨다. 창 트리는 꼬리표 없는 노드를 건너뛰어 원본 바로 옆에 둬도 된다.
 */
/* src 의 복사본을 parent 안, above 바로 위에 — 화면에서 같은 자리에 보이게 좌표를 맞춘다 */
static struct wlr_scene_tree *
snapshot_into(struct wlr_scene_tree *src, struct wlr_scene_tree *force, struct wlr_scene_tree *parent,
		struct wlr_scene_node *above)
{
	int sx, sy, px, py;
	wlr_scene_node_coords(&src->node, &sx, &sy);
	wlr_scene_node_coords(&parent->node, &px, &py);
	struct wlr_scene_tree *copy = wlr_scene_tree_create(parent);
	if (!copy) {
		return NULL;
	}
	wlr_scene_node_set_position(&copy->node, sx - px, sy - py);
	wlr_scene_node_place_above(&copy->node, above);
	copy_tree(copy, src, force);
	return copy;
}

/*
 * 한 장으로 — 닫히는 창의 복사본을 화면 밖 버퍼 한 장에 그려 그 한 장만 흐리게 한다. 조각(제목줄 바탕·글자·단추·
 * 내용·테두리·그림자)을 따로 흐리게 하면 겹친 곳이 덜 투명해져 부분마다 사라지는 정도가 달랐다 (사용자 지적,
 * 2026-12-06). wlroots 의 장면 캡처(ext_image_capture_source_v1/scene.c)처럼, 백엔드에 안 붙은 가상 출력 하나를
 * 잠깐 만들어 임시 장면을 그린다 — labwc 의 출력 목록·클라이언트에는 안 보인다
 */
struct flat_out {
	struct wlr_backend backend;
	struct wlr_output output;
	struct wlr_buffer *got;
};

static bool
flat_test(struct wlr_output *output, const struct wlr_output_state *state)
{
	return true;
}

static bool
flat_commit(struct wlr_output *output, const struct wlr_output_state *state)
{
	struct flat_out *f = wl_container_of(output, f, output);
	if ((state->committed & WLR_OUTPUT_STATE_BUFFER) && state->buffer && !f->got) {
		f->got = wlr_buffer_lock(state->buffer);
	}
	return true;
}

static const struct wlr_output_impl flat_output_impl = {
	.test = flat_test,
	.commit = flat_commit,
};
static const struct wlr_backend_impl flat_backend_impl = {0};

static void
tree_extents(struct wlr_scene_tree *tree, int ox, int oy, int *x0, int *y0, int *x1, int *y1)
{
	struct wlr_scene_node *n;
	wl_list_for_each(n, &tree->children, link) {
		if (!n->enabled) {
			continue;
		}
		int x = ox + n->x, y = oy + n->y;
		if (n->type == WLR_SCENE_NODE_TREE) {
			tree_extents(wlr_scene_tree_from_node(n), x, y, x0, y0, x1, y1);
			continue;
		}
		int w, h;
		bool sized;
		node_size(n, &w, &h, &sized);
		if (!sized) {
			continue;
		}
		*x0 = MIN(*x0, x);
		*y0 = MIN(*y0, y);
		*x1 = MAX(*x1, x + w);
		*y1 = MAX(*y1, y + h);
	}
}

/* copy(장면 안의 복사본 트리)를 한 장으로 바꾼다 — 실패하면 그대로 둔다 (조각 복사본으로 애니메이션) */
static void
flatten_copy(struct wlr_scene_tree *copy, float scale)
{
	int x0 = INT_MAX, y0 = INT_MAX, x1 = INT_MIN, y1 = INT_MIN;
	tree_extents(copy, 0, 0, &x0, &y0, &x1, &y1);
	int w = x1 - x0, h = y1 - y0;
	if (w <= 0 || h <= 0 || w > 16384 || h > 16384 || scale <= 0) {
		return;
	}
	struct wlr_scene *ts = wlr_scene_create();
	if (!ts) {
		return;
	}
	copy_tree(&ts->tree, copy, NULL);

	struct flat_out *f = znew(*f);
	wlr_backend_init(&f->backend, &flat_backend_impl);
	f->backend.buffer_caps = WLR_BUFFER_CAP_DMABUF | WLR_BUFFER_CAP_SHM;
	wlr_output_init(&f->output, &f->backend, &flat_output_impl, server.wl_event_loop, NULL);
	wlr_output_set_name(&f->output, "SEKAI-FLAT");
	f->output.render_format = DRM_FORMAT_ARGB8888;      /* 알파 — SceneFX 0002 가 빈 곳을 투명으로 지운다 */
	bool ok = wlr_output_init_render(&f->output, server.allocator, server.renderer);
	struct wlr_scene_output *so = ok ? wlr_scene_output_create(ts, &f->output) : NULL;
	if (so) {
		wlr_scene_output_set_position(so, x0, y0);
		struct wlr_output_state st;
		wlr_output_state_init(&st);
		wlr_output_state_set_enabled(&st, true);
		wlr_output_state_set_scale(&st, scale);
		wlr_output_state_set_custom_mode(&st, (int)lround(w * scale), (int)lround(h * scale), 0);
		ok = wlr_scene_output_build_state(so, &st, NULL) && wlr_output_commit_state(&f->output, &st);
		wlr_output_state_finish(&st);
		wlr_scene_output_destroy(so);
	}
	struct wlr_buffer *buf = f->got;
	wlr_output_finish(&f->output);
	wlr_backend_finish(&f->backend);
	free(f);
	wlr_scene_node_destroy(&ts->tree.node);
	if (!ok || !buf) {
		if (buf) {
			wlr_buffer_unlock(buf);
		}
		wlr_log(WLR_INFO, "sekai: 닫히는 창을 한 장으로 그리지 못했다 — 조각 복사본으로");
		return;
	}
	/* 복사본의 조각을 지우고 한 장으로 */
	struct wlr_scene_node *n, *tmp;
	wl_list_for_each_safe(n, tmp, &copy->children, link) {
		wlr_scene_node_destroy(n);
	}
	struct wlr_scene_buffer *sb = wlr_scene_buffer_create(copy, buf);
	wlr_buffer_unlock(buf);
	if (sb) {
		wlr_scene_node_set_position(&sb->node, x0, y0);
		wlr_scene_buffer_set_dest_size(sb, w, h);
	}
}

static struct wlr_scene_tree *
snapshot(struct wlr_scene_tree *src, struct wlr_scene_tree *force, bool at_root)
{
	if (!src->node.parent) {
		return NULL;
	}
	if (!at_root) {
		return snapshot_into(src, force, src->node.parent, &src->node);
	}
	struct wlr_scene_tree *root = &server.scene->tree;
	struct wlr_scene_node *above = &src->node;
	while (above->parent && above->parent != root) {
		above = &above->parent->node;
	}
	if (above->parent != root) {
		return NULL;
	}
	return snapshot_into(src, force, root, above);
}

void
sekai_anim_close(struct view *view)
{
	if (watch_taken_and_clear(view, NULL)) {
		return;
	}
	close_view_now(view);
}

static void
close_view_now(struct view *view)
{
	if (!animatable(view) || !view->scene_tree->node.enabled || view->minimized) {
		return;
	}
	cancel_for_tree(view->scene_tree);
	struct wlr_scene_tree *copy = snapshot(view->scene_tree, view->content_tree, false);
	if (!copy) {
		return;
	}
	flatten_copy(copy, view->output && view->output->wlr_output ? view->output->wlr_output->scale : 1.0f);
	/*
	 * 윈도우 11 처럼 짧게 — 줄이기 200ms 와 흐려지기 180ms 가 같이 끝난다. (예전엔 흐려지기가 500ms 라 다 줄어든
	 * 뒤에도 반투명한 창이 0.2초 남아 잔상처럼 보였다 — 사용자 지적, 2026-12-06)
	 */
	static const struct anim_spec s = { 200, 180, &SEKAI_IN, &SMOOTH,
		1.0, 1.0, 0.9, 0.9, 0, 0, 0, 0, 1.0, 0.0 };
	start(NULL, copy, true, &s, view->current.width / 2.0, view->current.height / 2.0, NULL);
}

void
sekai_anim_view_destroy(struct view *view)
{
	struct anim *anim, *tmp;
	wl_list_for_each_safe(anim, tmp, &anims, link) {
		if (anim->view == view) {
			anim_free(anim, false);
		}
	}
	struct close_watch *w = find_watch(view, NULL);
	if (w) {
		watch_free(w);
	}
	struct geo_pending *p, *ptmp;
	wl_list_for_each_safe(p, ptmp, &geo_pendings, link) {
		if (p->view == view) {
			geo_pending_free(p);
		}
	}
}

/* ── 데스크톱 전환 ──────────────────────────────── */

/* 창이 있는 출력의 너비 (없으면 1920) — 데스크톱은 모니터 너비만큼 옆으로 미끄러진다 */
static int
view_output_width(struct view *view)
{
	if (view->output && view->output->wlr_output) {
		struct wlr_box box;
		wlr_output_layout_get_box(server.output_layout, view->output->wlr_output, &box);
		if (box.width > 0) {
			return box.width;
		}
	}
	return 1920;
}

/*
 * workspaces 4 (400ms) sekaiOut slide — 윈도우 11 처럼 가로로. 번호가 큰 쪽으로 가면 옛 데스크톱 창은 왼쪽으로
 * 빠지고 새 데스크톱 창은 오른쪽에서 들어온다. 옛 창은 트리가 곧 꺼지므로 복사본을 데스크톱 트리 밖(바로 위)에 둔다.
 * (변환 노드가 없어 모니터마다 자르지는 못한다 — 여러 모니터면 옆 모니터로 잠깐 넘어가 보인다)
 */
void
sekai_anim_workspace_switch(struct workspace *from, struct workspace *to)
{
	if (!anim_enabled() || !from || !to || from == to || !from->tree->node.parent) {
		return;
	}
	int dir = 1;
	struct workspace *ws;
	wl_list_for_each(ws, &server.workspaces.all, link) {
		if (ws == to) {
			dir = -1;                  /* 목록에서 to 를 먼저 만났다 = 왼쪽(작은 번호)으로 */
			break;
		}
		if (ws == from) {
			break;
		}
	}
	struct view *view;
	wl_list_for_each(view, &server.views, link) {
		if (!view->mapped || view->minimized || view->fullscreen || !view->scene_tree
				|| view->visible_on_all_workspaces) {
			continue;
		}
		int w = view_output_width(view);
		if (view->workspace == from && view->scene_tree->node.enabled) {
			struct wlr_scene_tree *copy = snapshot_into(view->scene_tree, view->content_tree,
				from->tree->node.parent, &from->tree->node);
			if (copy) {
				struct anim_spec s = { 400, 1, &SEKAI_OUT, &SMOOTH,
					1.0, 1.0, 1.0, 1.0, 0, 0, -dir * w, 0, 1.0, 1.0 };
				start(NULL, copy, true, &s, 0, 0, NULL);
			}
		} else if (view->workspace == to) {
			cancel_for_tree(view->scene_tree);
			struct anim_spec s = { 400, 1, &SEKAI_OUT, &SMOOTH,
				1.0, 1.0, 1.0, 1.0, dir * w, 0, 0, 0, 1.0, 1.0 };
			start(view, view->scene_tree, false, &s, 0, 0, NULL);
		}
	}
}

/* ── 셸 화면 (레이어) ─────────────────────────────── */

void
sekai_anim_layer_map(struct wlr_scene_tree *tree, struct wlr_surface *surface, int width, int height,
		enum sekai_layer_anim kind)
{
	if (!anim_enabled() || kind == SEKAI_LAYER_ANIM_NONE || !tree) {
		return;
	}
	watch_surface(surface, NULL, tree, kind);
	cancel_for_tree(tree);
	/* layersIn (sekaiOut 300ms) popin 94% · fadeLayers (smooth 300ms) — slide 는 위에서 내려온다 */
	struct anim_spec s = { 300, 300, &SEKAI_OUT, &SMOOTH,
		0.94, 0.94, 1.0, 1.0, 0, 0, 0, 0, 0.0, 1.0 };
	if (kind == SEKAI_LAYER_ANIM_FADE) {
		s.sx0 = s.sy0 = 1.0;
	} else if (kind == SEKAI_LAYER_ANIM_SLIDE_TOP) {
		s.sx0 = s.sy0 = 1.0;
		s.ty0 = -height;
	}
	start(NULL, tree, false, &s, width / 2.0, height / 2.0, NULL);
}

void
sekai_anim_layer_unmap(struct wlr_scene_tree *tree, int width, int height, enum sekai_layer_anim kind)
{
	if (watch_taken_and_clear(NULL, tree)) {
		return;
	}
	unmap_layer_now(tree, width, height, kind);
}

static void
unmap_layer_now(struct wlr_scene_tree *tree, int width, int height, enum sekai_layer_anim kind)
{
	if (!anim_enabled() || kind == SEKAI_LAYER_ANIM_NONE || !tree || !tree->node.enabled) {
		return;
	}
	cancel_for_tree(tree);
	struct wlr_scene_tree *copy = snapshot(tree, NULL, true);
	if (!copy) {
		return;
	}
	/* layersOut (smooth 200ms) popin 96% */
	struct anim_spec s = { 200, 200, &SMOOTH, &SMOOTH,
		1.0, 1.0, 0.96, 0.96, 0, 0, 0, 0, 1.0, 0.0 };
	if (kind == SEKAI_LAYER_ANIM_FADE) {
		s.sx1 = s.sy1 = 1.0;
	} else if (kind == SEKAI_LAYER_ANIM_SLIDE_TOP) {
		s.sx1 = s.sy1 = 1.0;
		s.ty1 = -height;
	}
	start(NULL, copy, true, &s, width / 2.0, height / 2.0, NULL);
}
