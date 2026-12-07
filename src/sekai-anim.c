// SPDX-License-Identifier: GPL-2.0-only
/*
 * SekaiOS: 창 애니메이션 (열기 · 닫기 · 최소화 · 복원) — WorldLink(Hyprland 포크)의 windows / windowsOut 과 비슷하게.
 *
 * wlroots 의 변환 노드(MR 5482, 라즈베리파이 애니메이션 PR #3767 이 쓰는 것)는 아직 wlroots 0.20·SceneFX 0.5 에 없다.
 * 그래서 창 트리 안의 그림 조각(버퍼·사각형)마다 위치·크기에 비율을 곱하고 투명도를 바꿔 같은 효과를 낸다.
 * 앱이 그 사이에 내용을 바꾸면(크기 등) 바뀐 값을 새 원래 값으로 삼는다. 끝나면 모두 원래 값으로 되돌린다.
 * 닫기는 사라지는 순간의 그림을 복사해(sway 의 저장 버퍼와 같은 방법) 그 복사본을 줄이며 지운다.
 * 끄기: SEKAI_ANIM=0
 */
#include "sekai-anim.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_buffer.h>
#include <scenefx/types/wlr_scene.h>
#include <wlr/util/log.h>
#include "common/mem.h"
#include "labwc.h"
#include "view.h"

#define TICK_MS 7

struct anim_node {
	struct wl_list link;           /* anim.nodes */
	struct wlr_scene_node *node;
	struct wl_listener destroy;
	int ox, oy;                    /* 원래 위치 (부모 기준) */
	int ow, oh;                    /* 원래 크기 (버퍼·사각형) */
	float oalpha;                  /* 원래 투명도 / 사각형 색의 알파 */
	int ax, ay, aw, ah;            /* 마지막으로 우리가 넣은 값 — 누가 바꿨는지 알려고 */
	float aalpha;
	bool sized;
};

struct anim {
	struct wl_list link;           /* anims */
	struct view *view;             /* 닫기 복사본이면 NULL */
	struct wlr_scene_tree *tree;
	bool own_tree;                 /* 복사본 — 끝나면 지운다 */
	struct wl_list nodes;
	int64_t start_ms;
	int dur_ms;
	double s0, s1, a0, a1;
	int pivot_x, pivot_y;          /* tree 기준 가운데 */
	void (*done)(struct view *view);
	struct wl_listener tree_destroy;
};

static struct wl_list anims = { &anims, &anims };
static struct wl_event_source *timer;
static int enabled = -1;

static bool
anim_enabled(void)
{
	if (enabled < 0) {
		const char *e = getenv("SEKAI_ANIM");
		enabled = !(e && !strcmp(e, "0"));
	}
	return enabled;
}

static int64_t
now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* 끝에서 살짝 넘치는 곡선 (WorldLink sekaiOut 0.05, 0.9, 0.1, 1.02 에 가깝게) */
static double
ease_out(double t)
{
	double u = 1.0 - t;
	return 1.0 - u * u * u;
}

static double
ease_in(double t)
{
	return t * t * t;
}

static void
node_size(struct wlr_scene_node *node, int *w, int *h, bool *sized)
{
	*w = *h = 0;
	*sized = false;
	if (node->type == WLR_SCENE_NODE_BUFFER) {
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
	} else if (node->type == WLR_SCENE_NODE_RECT) {
		struct wlr_scene_rect *r = wlr_scene_rect_from_node(node);
		*w = r->width;
		*h = r->height;
		*sized = true;
	}
}

static float
node_alpha(struct wlr_scene_node *node)
{
	if (node->type == WLR_SCENE_NODE_BUFFER) {
		return wlr_scene_buffer_from_node(node)->opacity;
	} else if (node->type == WLR_SCENE_NODE_RECT) {
		return wlr_scene_rect_from_node(node)->color[3];
	}
	return 1.0f;
}

static void
set_alpha(struct wlr_scene_node *node, float a)
{
	if (node->type == WLR_SCENE_NODE_BUFFER) {
		wlr_scene_buffer_set_opacity(wlr_scene_buffer_from_node(node), a);
	} else if (node->type == WLR_SCENE_NODE_RECT) {
		struct wlr_scene_rect *r = wlr_scene_rect_from_node(node);
		float c[4] = { r->color[0], r->color[1], r->color[2], a };
		wlr_scene_rect_set_color(r, c);
	}
}

static void
set_size(struct wlr_scene_node *node, int w, int h)
{
	if (node->type == WLR_SCENE_NODE_BUFFER) {
		wlr_scene_buffer_set_dest_size(wlr_scene_buffer_from_node(node), w, h);
	} else if (node->type == WLR_SCENE_NODE_RECT) {
		wlr_scene_rect_set_size(wlr_scene_rect_from_node(node), w, h);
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
	an->oalpha = an->aalpha = node_alpha(node);
	an->destroy.notify = handle_node_destroy;
	wl_signal_add(&node->events.destroy, &an->destroy);
	wl_list_insert(&anim->nodes, &an->link);
	return an;
}

/* 트리 아래 노드마다 (원래 값 × 비율) — 위치는 부모 기준이라 단계마다 비율을 곱하면 전체가 비율만큼 줄어든다 */
static void
apply_subtree(struct anim *anim, struct wlr_scene_tree *tree, double s, float a)
{
	struct wlr_scene_node *child;
	wl_list_for_each(child, &tree->children, link) {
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
			float cur = node_alpha(child);
			if (fabsf(cur - an->aalpha) > 0.001f) {
				an->oalpha = cur;
			}
		}
		an->ax = (int)lround(an->ox * s);
		an->ay = (int)lround(an->oy * s);
		wlr_scene_node_set_position(child, an->ax, an->ay);
		if (an->sized) {
			an->aw = (int)fmax(1, lround(an->ow * s));
			an->ah = (int)fmax(1, lround(an->oh * s));
			set_size(child, an->aw, an->ah);
		}
		an->aalpha = an->oalpha * a;
		set_alpha(child, an->aalpha);
		if (child->type == WLR_SCENE_NODE_TREE) {
			apply_subtree(anim, wlr_scene_tree_from_node(child), s, a);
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
		if (fabsf(node_alpha(an->node) - an->aalpha) < 0.001f) {
			set_alpha(an->node, an->oalpha);
		}
		wl_list_remove(&an->destroy.link);
		wl_list_remove(&an->link);
		free(an);
	}
}

static void anim_free(struct anim *anim, bool run_done);

static void
step(struct anim *anim, double t)
{
	/* 처음 뜨는 창은 map 순간에 크기를 아직 모를 수 있다 — 크기가 잡히는 첫 프레임에 가운데를 정한다 */
	if (anim->view && (anim->pivot_x == 0 || anim->pivot_y == 0)) {
		anim->pivot_x = anim->view->current.width / 2;
		anim->pivot_y = anim->view->current.height / 2;
	}
	double k = (anim->s1 >= anim->s0) ? ease_out(t) : ease_in(t);
	double s = anim->s0 + (anim->s1 - anim->s0) * k;
	float a = (float)(anim->a0 + (anim->a1 - anim->a0) * (anim->a1 >= anim->a0 ? ease_out(t) : t));
	apply_subtree(anim, anim->tree, s, a);
	/* 가운데 고정: 자식들을 s 배 했으니 그만큼 옮긴다 (트리 노드 자신은 건드리지 않고 자식에 더한다) */
	int dx = (int)lround(anim->pivot_x * (1.0 - s));
	int dy = (int)lround(anim->pivot_y * (1.0 - s));
	struct wlr_scene_node *child;
	wl_list_for_each(child, &anim->tree->children, link) {
		struct anim_node *an = find_node(anim, child);
		if (an) {
			an->ax += dx;
			an->ay += dy;
			wlr_scene_node_set_position(child, an->ax, an->ay);
		}
	}
}

static int
handle_timer(void *data)
{
	int64_t now = now_ms();
	struct anim *anim, *tmp;
	wl_list_for_each_safe(anim, tmp, &anims, link) {
		double t = (double)(now - anim->start_ms) / anim->dur_ms;
		if (t >= 1.0) {
			anim_free(anim, true);
			continue;
		}
		step(anim, t < 0 ? 0 : t);
	}
	if (!wl_list_empty(&anims)) {
		wl_event_source_timer_update(timer, TICK_MS);
	}
	return 0;
}

static void
handle_tree_destroy(struct wl_listener *listener, void *data)
{
	struct anim *anim = wl_container_of(listener, anim, tree_destroy);
	/* 트리가 먼저 사라졌다 (창이 닫힘) — 노드 기록은 각자 destroy 로 지워진다 */
	anim->tree = NULL;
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
		run_done = false;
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
	if (run_done && anim->done && anim->view) {
		anim->done(anim->view);
	}
	free(anim);
}

static void
cancel_for_view(struct view *view)
{
	struct anim *anim, *tmp;
	wl_list_for_each_safe(anim, tmp, &anims, link) {
		if (anim->view == view) {
			anim_free(anim, false);
		}
	}
}

static struct anim *
start(struct view *view, struct wlr_scene_tree *tree, bool own, int dur_ms,
		double s0, double s1, double a0, double a1, void (*done)(struct view *))
{
	if (!timer) {
		timer = wl_event_loop_add_timer(server.wl_event_loop, handle_timer, NULL);
	}
	struct anim *anim = znew(*anim);
	anim->view = view;
	anim->tree = tree;
	anim->own_tree = own;
	wl_list_init(&anim->nodes);
	anim->start_ms = now_ms();
	anim->dur_ms = dur_ms;
	anim->s0 = s0; anim->s1 = s1; anim->a0 = a0; anim->a1 = a1;
	anim->done = done;
	if (view) {
		anim->pivot_x = view->current.width / 2;
		anim->pivot_y = view->current.height / 2;
	}
	anim->tree_destroy.notify = handle_tree_destroy;
	wl_signal_add(&tree->node.events.destroy, &anim->tree_destroy);
	wl_list_insert(&anims, &anim->link);
	step(anim, 0.0);                /* 첫 프레임부터 시작 모양으로 — 번쩍임 없이 */
	wl_event_source_timer_update(timer, TICK_MS);
	return anim;
}

static bool
animatable(struct view *view)
{
	return anim_enabled() && view && view->scene_tree && !view->fullscreen;
}

void
sekai_anim_open(struct view *view)
{
	if (!animatable(view) || view->minimized) {
		return;
	}
	cancel_for_view(view);
	start(view, view->scene_tree, false, 220, 0.94, 1.0, 0.0, 1.0, NULL);
}

bool
sekai_anim_minimize(struct view *view, void (*done)(struct view *view))
{
	if (!animatable(view) || !view->scene_tree->node.enabled) {
		return false;
	}
	cancel_for_view(view);
	start(view, view->scene_tree, false, 160, 1.0, 0.86, 1.0, 0.0, done);
	return true;
}

void
sekai_anim_unminimize(struct view *view)
{
	if (!animatable(view)) {
		return;
	}
	cancel_for_view(view);
	start(view, view->scene_tree, false, 200, 0.86, 1.0, 0.0, 1.0, NULL);
}

/* 닫기: 사라지기 직전의 트리를 복사해 그 자리에 두고 줄이며 지운다 */
static void
copy_tree(struct wlr_scene_tree *dst, struct wlr_scene_tree *src)
{
	struct wlr_scene_node *child;
	wl_list_for_each(child, &src->children, link) {
		if (!child->enabled) {
			continue;
		}
		if (child->type == WLR_SCENE_NODE_TREE) {
			struct wlr_scene_tree *t = wlr_scene_tree_create(dst);
			if (!t) {
				continue;
			}
			wlr_scene_node_set_position(&t->node, child->x, child->y);
			copy_tree(t, wlr_scene_tree_from_node(child));
		} else if (child->type == WLR_SCENE_NODE_BUFFER) {
			struct wlr_scene_buffer *b = wlr_scene_buffer_from_node(child);
			if (!b->buffer) {
				continue;
			}
			struct wlr_scene_buffer *c = wlr_scene_buffer_create(dst, b->buffer);
			if (!c) {
				continue;
			}
			wlr_scene_node_set_position(&c->node, child->x, child->y);
			wlr_scene_buffer_set_source_box(c, &b->src_box);
			wlr_scene_buffer_set_dest_size(c, b->dst_width, b->dst_height);
			wlr_scene_buffer_set_transform(c, b->transform);
			wlr_scene_buffer_set_opacity(c, b->opacity);
		} else if (child->type == WLR_SCENE_NODE_RECT) {
			struct wlr_scene_rect *r = wlr_scene_rect_from_node(child);
			struct wlr_scene_rect *c = wlr_scene_rect_create(dst, r->width, r->height, r->color);
			if (c) {
				wlr_scene_node_set_position(&c->node, child->x, child->y);
			}
		}
	}
}

void
sekai_anim_close(struct view *view)
{
	if (!animatable(view) || !view->scene_tree->node.enabled || view->minimized
			|| !view->scene_tree->node.parent) {
		return;
	}
	cancel_for_view(view);
	struct wlr_scene_tree *copy = wlr_scene_tree_create(view->scene_tree->node.parent);
	if (!copy) {
		return;
	}
	wlr_scene_node_set_position(&copy->node, view->scene_tree->node.x, view->scene_tree->node.y);
	wlr_scene_node_place_above(&copy->node, &view->scene_tree->node);
	copy_tree(copy, view->scene_tree);
	struct anim *anim = start(NULL, copy, true, 160, 1.0, 0.88, 1.0, 0.0, NULL);
	anim->pivot_x = view->current.width / 2;
	anim->pivot_y = view->current.height / 2;
	wlr_log(WLR_DEBUG, "sekai: close animation");
}

void
sekai_anim_view_destroy(struct view *view)
{
	cancel_for_view(view);
}
