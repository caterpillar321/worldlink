// SPDX-License-Identifier: GPL-2.0-only
/*
 * SekaiOS: sekai-shell-unstable-v1 — 셸(작업 표시줄·스냅·창 메뉴·작업 보기)과 합성기 사이의 규약.
 * 표준 규약(wlr-foreign-toplevel, ext-workspace)에 없는 것: 창의 위치·크기와 장식 두께, 데스크톱, 항상 위,
 * 정확한 배치, 끌기 알림(셸의 스냅 막대용), 제목줄 메뉴 요청, 돋보기 배율.
 * 샌드박스 앱에는 server_global_filter 의 허용 목록에 없어 자동으로 숨겨진다.
 */
#include <wlr/types/wlr_output_layout.h>
#include <scenefx/types/wlr_scene.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_cursor.h>
#include "sekai-shell.h"
#include "output.h"
#include "common/macros.h"
#include "node.h"
#include "layers.h"
#include "foreign-toplevel/foreign.h"
#include "sekai-anim.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-server-core.h>
#include <wlr/util/log.h>
#include "common/border.h"
#include "common/mem.h"
#include "labwc.h"
#include "magnifier.h"
#include "ssd.h"
#include "view.h"
#include "workspaces.h"
#include "sekai-shell-unstable-v1-protocol.h"
#include <wlr/types/wlr_xdg_shell.h>
#include "input/cursor.h"
#if HAVE_XWAYLAND
#include <wlr/xwayland.h>
#include <xcb/xcb_icccm.h>
#endif

#define SEKAI_SHELL_VERSION 8   /* 2: sekai_window_v1.pid · 3: gesture · 4: query_layers · 5: query_cursor
                                   6: warp_cursor · set_magnifier_focus · urgent · fixed_size · 7: a11y · 8: set_app_size */

struct shell_client {
	struct wl_resource *resource;
	struct wl_list link;            /* clients */
};

struct window_res {
	struct wl_resource *resource;
	struct shell_client *client;
	struct view_entry *entry;       /* NULL 이면 창이 사라진 뒤(inert) */
	struct wl_list link;            /* view_entry.resources */
};

struct view_entry {
	struct view *view;
	struct wl_list resources;       /* window_res.link */
	struct wl_list link;            /* entries */
	struct wl_listener new_title, new_app_id, maximized, minimized, fullscreened, activated,
		always_on_top, destroy;
};

static struct wl_global *global;
static struct wl_list clients = { &clients, &clients };
static struct wl_list entries = { &entries, &entries };
static bool dragging;

/* ── 상태 ─────────────────────────────────────────── */

/* 6판: 앱이 크기를 못 박았는가 (최소 = 최대) — 셸은 이런 창을 스냅하지 않는다 (WorldLink 의 sekaiFixed) */
static bool
view_fixed_size(struct view *view)
{
	if (!view->surface) {
		return false;
	}
	struct wlr_xdg_toplevel *t = wlr_xdg_toplevel_try_from_wlr_surface(view->surface);
	if (t) {
		struct wlr_xdg_toplevel_state *st = &t->current;
		return st->min_width > 0 && st->min_height > 0
			&& st->min_width == st->max_width && st->min_height == st->max_height;
	}
#if HAVE_XWAYLAND
	struct wlr_xwayland_surface *x = wlr_xwayland_surface_try_from_wlr_surface(view->surface);
	if (x && x->size_hints) {
		xcb_size_hints_t *h = x->size_hints;
		uint32_t both = XCB_ICCCM_SIZE_HINT_P_MIN_SIZE | XCB_ICCCM_SIZE_HINT_P_MAX_SIZE;
		return (h->flags & both) == both && h->min_width > 0 && h->min_height > 0
			&& h->min_width == h->max_width && h->min_height == h->max_height;
	}
#endif
	return false;
}

static uint32_t
view_state(struct view *view)
{
	uint32_t s = 0;
	if (view->maximized == VIEW_AXIS_BOTH) {
		s |= SEKAI_WINDOW_V1_STATE_MAXIMIZED;
	}
	if (view->minimized) {
		s |= SEKAI_WINDOW_V1_STATE_MINIMIZED;
	}
	if (view == server.active_view) {
		s |= SEKAI_WINDOW_V1_STATE_ACTIVATED;
	}
	if (view->fullscreen) {
		s |= SEKAI_WINDOW_V1_STATE_FULLSCREEN;
	}
	if (view->layer == VIEW_LAYER_ALWAYS_ON_TOP) {
		s |= SEKAI_WINDOW_V1_STATE_ALWAYS_ON_TOP;
	}
	if (view->visible_on_all_workspaces) {
		s |= SEKAI_WINDOW_V1_STATE_STICKY;
	}
	if (view->tiled || view->tiled_region) {
		s |= SEKAI_WINDOW_V1_STATE_TILED;
	}
	if (view_fixed_size(view)) {
		s |= SEKAI_WINDOW_V1_STATE_FIXED_SIZE;
	}
	return s;
}

static uint32_t
view_desktop(struct view *view)
{
	uint32_t i = 1;
	struct workspace *ws;
	wl_list_for_each(ws, &server.workspaces.all, link) {
		if (ws == view->workspace) {
			return i;
		}
		i++;
	}
	return 1;
}

static struct workspace *
desktop_nth(uint32_t n)
{
	uint32_t i = 1;
	struct workspace *ws;
	wl_list_for_each(ws, &server.workspaces.all, link) {
		if (i++ == n) {
			return ws;
		}
	}
	return NULL;
}

static void
send_geometry(struct window_res *r)
{
	struct view *v = r->entry->view;
	struct border m = { 0 };
	if (v->ssd) {
		m = ssd_get_margin(v->ssd);
	}
	sekai_window_v1_send_geometry(r->resource, v->current.x, v->current.y,
		v->current.width, v->current.height, m.top, m.right, m.bottom, m.left);
}

static void
send_all(struct window_res *r, bool first)
{
	struct view *v = r->entry->view;
	if (first) {
		sekai_window_v1_send_id(r->resource, (uint32_t)v->creation_id);
		const char *ident = foreign_toplevel_ext_identifier(v->foreign_toplevel);
		sekai_window_v1_send_toplevel_identifier(r->resource, ident ? ident : "");
		if (wl_resource_get_version(r->resource) >= SEKAI_WINDOW_V1_PID_SINCE_VERSION) {
			pid_t pid = v->impl->get_pid ? v->impl->get_pid(v) : -1;
			sekai_window_v1_send_pid(r->resource, pid > 0 ? (int32_t)pid : 0);
		}
	}
	sekai_window_v1_send_title(r->resource, v->title ? v->title : "");
	sekai_window_v1_send_app_id(r->resource, v->app_id ? v->app_id : "");
	struct view *parent = v->impl->get_parent ? v->impl->get_parent(v) : NULL;
	sekai_window_v1_send_parent(r->resource, parent ? (uint32_t)parent->creation_id : 0);
	uint32_t state = view_state(v);
	if (wl_resource_get_version(r->resource) < SEKAI_WINDOW_V1_STATE_FIXED_SIZE_SINCE_VERSION) {
		state &= ~(uint32_t)SEKAI_WINDOW_V1_STATE_FIXED_SIZE;     /* 옛 셸엔 모르는 비트를 보내지 않는다 */
	}
	sekai_window_v1_send_state(r->resource, state);
	send_geometry(r);
	sekai_window_v1_send_desktop(r->resource, view_desktop(v));
	sekai_window_v1_send_done(r->resource);
}

static void
entry_update(struct view_entry *e)
{
	struct window_res *r;
	wl_list_for_each(r, &e->resources, link) {
		send_all(r, false);
	}
}

/* ── sekai_window_v1 요청 ─────────────────────────── */

static struct view *
res_view(struct wl_resource *resource)
{
	struct window_res *r = wl_resource_get_user_data(resource);
	return (r && r->entry) ? r->entry->view : NULL;
}

static void
w_destroy(struct wl_client *c, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static void
w_activate(struct wl_client *c, struct wl_resource *resource)
{
	struct view *v = res_view(resource);
	if (!v) {
		return;
	}
	if (v->workspace != server.workspaces.current && !v->visible_on_all_workspaces) {
		workspaces_switch_to(v->workspace, /*update_focus*/ false);
	}
	if (v->minimized) {
		view_minimize(v, false);
	}
	desktop_focus_view(v, /*raise*/ true);
}

static void
w_close(struct wl_client *c, struct wl_resource *resource)
{
	struct view *v = res_view(resource);
	if (v) {
		view_close(v);
	}
}

static void
w_set_minimized(struct wl_client *c, struct wl_resource *resource, uint32_t on)
{
	struct view *v = res_view(resource);
	if (v) {
		view_minimize(v, on);
	}
}

static void
w_set_maximized(struct wl_client *c, struct wl_resource *resource, uint32_t on)
{
	struct view *v = res_view(resource);
	if (v) {
		view_maximize(v, on ? VIEW_AXIS_BOTH : VIEW_AXIS_NONE);
	}
}

static void
w_set_fullscreen(struct wl_client *c, struct wl_resource *resource, uint32_t on)
{
	struct view *v = res_view(resource);
	if (v) {
		view_set_fullscreen(v, on);
	}
}

static void
w_set_always_on_top(struct wl_client *c, struct wl_resource *resource, uint32_t on)
{
	struct view *v = res_view(resource);
	if (v && ((v->layer == VIEW_LAYER_ALWAYS_ON_TOP) != !!on)) {
		view_toggle_always_on_top(v);
	}
}

static void
w_move_to_desktop(struct wl_client *c, struct wl_resource *resource, uint32_t n)
{
	struct view *v = res_view(resource);
	struct workspace *ws = desktop_nth(n);
	if (v && ws && ws != v->workspace) {
		view_move_to_workspace(v, ws);
		desktop_focus_topmost_view();
		sekai_shell_view_changed(v);
	}
}

static void
w_set_geometry(struct wl_client *c, struct wl_resource *resource, int32_t x, int32_t y,
		int32_t w, int32_t h)
{
	struct view *v = res_view(resource);
	if (!v || w <= 0 || h <= 0) {
		return;
	}
	sekai_anim_geometry_begin(v);   /* 셸의 스냅도 옛 상자에서 새 상자로 */
	if (v->fullscreen) {
		view_set_fullscreen(v, false);
	}
	if (v->maximized != VIEW_AXIS_NONE) {
		view_maximize(v, VIEW_AXIS_NONE);
	}
	view_set_untiled(v);
	view_move_resize(v, (struct wlr_box){ .x = x, .y = y, .width = w, .height = h });
}

static const struct sekai_window_v1_interface window_impl = {
	.destroy = w_destroy,
	.activate = w_activate,
	.close = w_close,
	.set_minimized = w_set_minimized,
	.set_maximized = w_set_maximized,
	.set_fullscreen = w_set_fullscreen,
	.set_always_on_top = w_set_always_on_top,
	.move_to_desktop = w_move_to_desktop,
	.set_geometry = w_set_geometry,
};

static void
window_res_destroy(struct wl_resource *resource)
{
	struct window_res *r = wl_resource_get_user_data(resource);
	if (!r) {
		return;
	}
	wl_list_remove(&r->link);
	free(r);
}

static void
window_res_create(struct shell_client *sc, struct view_entry *e)
{
	struct wl_client *client = wl_resource_get_client(sc->resource);
	struct wl_resource *res = wl_resource_create(client, &sekai_window_v1_interface,
		wl_resource_get_version(sc->resource), 0);
	if (!res) {
		wl_client_post_no_memory(client);
		return;
	}
	struct window_res *r = znew(*r);
	r->resource = res;
	r->client = sc;
	r->entry = e;
	wl_list_insert(&e->resources, &r->link);
	wl_resource_set_implementation(res, &window_impl, r, window_res_destroy);
	sekai_shell_v1_send_window(sc->resource, res);
	send_all(r, true);
}

/* ── 창 신호 ──────────────────────────────────────── */

#define ON(name) \
	static void handle_##name(struct wl_listener *l, void *d) \
	{ struct view_entry *e = wl_container_of(l, e, name); entry_update(e); }
ON(new_title)
ON(new_app_id)
ON(maximized)
ON(minimized)
ON(fullscreened)
ON(activated)
ON(always_on_top)

static void entry_destroy(struct view_entry *e);

static void
handle_destroy(struct wl_listener *l, void *d)
{
	struct view_entry *e = wl_container_of(l, e, destroy);
	entry_destroy(e);
}

static struct view_entry *
entry_for(struct view *view)
{
	struct view_entry *e;
	wl_list_for_each(e, &entries, link) {
		if (e->view == view) {
			return e;
		}
	}
	return NULL;
}

static void
entry_destroy(struct view_entry *e)
{
	struct window_res *r, *tmp;
	wl_list_for_each_safe(r, tmp, &e->resources, link) {
		sekai_window_v1_send_closed(r->resource);
		r->entry = NULL;
		wl_list_remove(&r->link);
		wl_list_init(&r->link);
	}
	wl_list_remove(&e->new_title.link);
	wl_list_remove(&e->new_app_id.link);
	wl_list_remove(&e->maximized.link);
	wl_list_remove(&e->minimized.link);
	wl_list_remove(&e->fullscreened.link);
	wl_list_remove(&e->activated.link);
	wl_list_remove(&e->always_on_top.link);
	wl_list_remove(&e->destroy.link);
	wl_list_remove(&e->link);
	free(e);
}

void
sekai_shell_view_mapped(struct view *view)
{
	if (!global || entry_for(view)) {
		return;
	}
	struct view_entry *e = znew(*e);
	e->view = view;
	wl_list_init(&e->resources);
#define CONNECT(sig, fn) e->fn.notify = handle_##fn; wl_signal_add(&view->events.sig, &e->fn)
	CONNECT(new_title, new_title);
	CONNECT(new_app_id, new_app_id);
	CONNECT(maximized, maximized);
	CONNECT(minimized, minimized);
	CONNECT(fullscreened, fullscreened);
	CONNECT(activated, activated);
	CONNECT(always_on_top, always_on_top);
	CONNECT(destroy, destroy);
#undef CONNECT
	wl_list_insert(entries.prev, &e->link);
	struct shell_client *sc;
	wl_list_for_each(sc, &clients, link) {
		window_res_create(sc, e);
	}
}

void
sekai_shell_view_unmapped(struct view *view)
{
	struct view_entry *e = entry_for(view);
	if (e) {
		entry_destroy(e);
	}
}

/* 6판: 창이 주의를 끈다 — 초점은 뺏지 않고 셸이 작업 표시줄 단추를 깜빡이게 */
void
sekai_shell_view_urgent(struct view *view)
{
	struct view_entry *e = view ? entry_for(view) : NULL;
	if (!e || view == server.active_view) {
		return;
	}
	struct window_res *r;
	wl_list_for_each(r, &e->resources, link) {
		if (wl_resource_get_version(r->resource) >= SEKAI_WINDOW_V1_URGENT_SINCE_VERSION) {
			sekai_window_v1_send_urgent(r->resource);
		}
	}
}

void
sekai_shell_view_changed(struct view *view)
{
	struct view_entry *e = entry_for(view);
	if (e) {
		entry_update(e);
	}
}

/* ── 끌기 · 창 메뉴 ───────────────────────────────── */

static struct wl_resource *
res_for(struct shell_client *sc, struct view *view)
{
	struct view_entry *e = view ? entry_for(view) : NULL;
	if (!e) {
		return NULL;
	}
	struct window_res *r;
	wl_list_for_each(r, &e->resources, link) {
		if (r->client == sc) {
			return r->resource;
		}
	}
	return NULL;
}

bool
sekai_shell_active(void)
{
	return !wl_list_empty(&clients);
}

void
sekai_shell_drag_begin(struct view *view, int x, int y)
{
	dragging = true;
	struct shell_client *sc;
	wl_list_for_each(sc, &clients, link) {
		struct wl_resource *w = res_for(sc, view);
		if (w) {
			sekai_shell_v1_send_drag_begin(sc->resource, w, x, y);
		}
	}
}

void
sekai_shell_drag_motion(int x, int y)
{
	if (!dragging) {
		return;
	}
	struct shell_client *sc;
	wl_list_for_each(sc, &clients, link) {
		sekai_shell_v1_send_drag_motion(sc->resource, x, y);
	}
}

void
sekai_shell_drag_end(struct view *view, int x, int y, bool cancelled)
{
	if (!dragging) {
		return;
	}
	dragging = false;
	struct shell_client *sc;
	wl_list_for_each(sc, &clients, link) {
		sekai_shell_v1_send_drag_end(sc->resource, res_for(sc, view), x, y, cancelled);
	}
}

bool
sekai_shell_window_menu(struct view *view, int x, int y)
{
	bool sent = false;
	struct shell_client *sc;
	wl_list_for_each(sc, &clients, link) {
		struct wl_resource *w = res_for(sc, view);
		if (w) {
			sekai_shell_v1_send_window_menu(sc->resource, w, x, y);
			sent = true;
		}
	}
	return sent;
}

/* ── sekai_shell_v1 ───────────────────────────────── */

static void
m_destroy(struct wl_client *c, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static void
m_set_magnifier(struct wl_client *c, struct wl_resource *resource, uint32_t enabled,
		wl_fixed_t scale)
{
	magnifier_set_absolute_scale(wl_fixed_to_double(scale));
	if (!!enabled != magnifier_is_enabled()) {
		magnifier_toggle();
	}
}

/* 4판: 떠 있는 레이어(셸 화면)마다 이름·pid·출력·층·자리·크기 — 시험 하네스·접근성 도구가 화면에서 찾게 */
static void
m_query_layers(struct wl_client *c, struct wl_resource *resource)
{
	struct output *output;
	wl_list_for_each(output, &server.outputs, link) {
		if (!output_is_usable(output)) {
			continue;
		}
		for (size_t i = 0; i < ARRAY_SIZE(output->layer_tree); i++) {
			struct wlr_scene_node *node;
			wl_list_for_each(node, &output->layer_tree[i]->children, link) {
				if (!node->enabled || !node->data) {
					continue;
				}
				struct lab_layer_surface *layer = node_layer_surface_from_node(node);
				struct wlr_layer_surface_v1 *ls = layer->scene_layer_surface->layer_surface;
				if (!ls->surface->mapped) {
					continue;
				}
				pid_t pid = -1;
				wl_client_get_credentials(wl_resource_get_client(ls->resource), &pid, NULL, NULL);
				int lx = 0, ly = 0;
				wlr_scene_node_coords(&layer->scene_layer_surface->tree->node, &lx, &ly);
				sekai_shell_v1_send_layer(resource, ls->namespace ? ls->namespace : "",
					pid > 0 ? pid : 0, output->wlr_output->name, (uint32_t)i, lx, ly,
					ls->surface->current.width, ls->surface->current.height);
			}
		}
	}
	sekai_shell_v1_send_layers_done(resource);
}

/* 5판: 커서 자리 (레이아웃 좌표) — 셸의 마우스 올림 판단(작업 표시줄 미리보기)·커서 밑에 놓기 */
static void
m_query_cursor(struct wl_client *c, struct wl_resource *resource)
{
	sekai_shell_v1_send_cursor(resource, (int32_t)server.seat.cursor->x, (int32_t)server.seat.cursor->y);
}

/* 6판: 커서를 옮긴다 — 로그인·출력 변경 때 주 모니터로 (새 창은 커서가 있는 출력에 뜬다) */
static void
m_warp_cursor(struct wl_client *c, struct wl_resource *resource, int32_t x, int32_t y)
{
	wlr_cursor_warp(server.seat.cursor, NULL, x, y);
	cursor_update_focus();
}

/* 6판: 돋보기가 커서 대신 이 점을 — 키보드 초점·글자 커서 따라가기 (커서가 움직이면 다시 커서를) */
static void
m_set_magnifier_focus(struct wl_client *c, struct wl_resource *resource, uint32_t enabled,
		int32_t x, int32_t y)
{
	magnifier_set_focus(!!enabled, x, y);
}

/* 8판: 앱의 첫 창 크기 (셸이 기억한 것) — xdg.c 의 첫 configure 가 쓴다 */
struct app_size {
	struct wl_list link;
	char *app_id;
	int width, height;
};
static struct wl_list app_sizes = { &app_sizes, &app_sizes };

static void
m_set_app_size(struct wl_client *c, struct wl_resource *resource, const char *app_id,
		int32_t width, int32_t height)
{
	if (!app_id || !*app_id) {
		return;
	}
	struct app_size *a, *found = NULL;
	wl_list_for_each(a, &app_sizes, link) {
		if (!strcmp(a->app_id, app_id)) {
			found = a;
			break;
		}
	}
	if (width <= 0 || height <= 0) {
		if (found) {
			wl_list_remove(&found->link);
			free(found->app_id);
			free(found);
		}
		return;
	}
	if (!found) {
		found = znew(*found);
		found->app_id = xstrdup(app_id);
		wl_list_insert(&app_sizes, &found->link);
	}
	found->width = width;
	found->height = height;
}

bool
sekai_shell_app_size(const char *app_id, int *width, int *height)
{
	if (!app_id) {
		return false;
	}
	struct app_size *a;
	wl_list_for_each(a, &app_sizes, link) {
		if (!strcmp(a->app_id, app_id)) {
			*width = a->width;
			*height = a->height;
			return true;
		}
	}
	return false;
}

static const struct sekai_shell_v1_interface shell_impl = {
	.destroy = m_destroy,
	.set_magnifier = m_set_magnifier,
	.query_layers = m_query_layers,
	.query_cursor = m_query_cursor,
	.warp_cursor = m_warp_cursor,
	.set_magnifier_focus = m_set_magnifier_focus,
	.set_app_size = m_set_app_size,
};

static void
shell_res_destroy(struct wl_resource *resource)
{
	struct shell_client *sc = wl_resource_get_user_data(resource);
	/* 이 클라이언트의 창 객체는 클라이언트가 끝나며 각자 지워진다 */
	struct view_entry *e;
	wl_list_for_each(e, &entries, link) {
		struct window_res *r, *tmp;
		wl_list_for_each_safe(r, tmp, &e->resources, link) {
			if (r->client == sc) {
				r->entry = NULL;
				wl_list_remove(&r->link);
				wl_list_init(&r->link);
			}
		}
	}
	wl_list_remove(&sc->link);
	free(sc);
}

/* 출력마다 이름·상자·쓸 수 있는 상자(작업 표시줄 등 뺀 것), 그리고 outputs_done */
static void
send_outputs(struct shell_client *sc)
{
	struct output *output;
	wl_list_for_each(output, &server.outputs, link) {
		if (!output_is_usable(output)) {
			continue;
		}
		struct wlr_box box;
		wlr_output_layout_get_box(server.output_layout, output->wlr_output, &box);
		struct wlr_box u = output_usable_area_in_layout_coords(output);
		sekai_shell_v1_send_output(sc->resource, output->wlr_output->name, box.x, box.y,
			box.width, box.height, u.x, u.y, u.width, u.height);
	}
	sekai_shell_v1_send_outputs_done(sc->resource);
}

void
sekai_shell_outputs_changed(void)
{
	struct shell_client *sc;
	wl_list_for_each(sc, &clients, link) {
		send_outputs(sc);
	}
}

static void
bind(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
	struct wl_resource *res = wl_resource_create(client, &sekai_shell_v1_interface,
		version, id);
	if (!res) {
		wl_client_post_no_memory(client);
		return;
	}
	struct shell_client *sc = znew(*sc);
	sc->resource = res;
	wl_list_insert(&clients, &sc->link);
	wl_resource_set_implementation(res, &shell_impl, sc, shell_res_destroy);
	struct view_entry *e;
	wl_list_for_each(e, &entries, link) {
		window_res_create(sc, e);
	}
	send_outputs(sc);
}

void
sekai_shell_init(void)
{
	global = wl_global_create(server.wl_display, &sekai_shell_v1_interface,
		SEKAI_SHELL_VERSION, NULL, bind);
	if (!global) {
		wlr_log(WLR_ERROR, "sekai: failed to create sekai_shell_v1");
	}
}

bool
sekai_shell_gesture(const char *kind, uint32_t fingers, const char *direction)
{
	bool sent = false;
	struct shell_client *sc;
	wl_list_for_each(sc, &clients, link) {
		if (wl_resource_get_version(sc->resource) >= SEKAI_SHELL_V1_GESTURE_SINCE_VERSION) {
			sekai_shell_v1_send_gesture(sc->resource, kind, fingers, direction);
			sent = true;
		}
	}
	return sent;
}

void
sekai_shell_a11y(const char *name, const char *arg)
{
	struct shell_client *sc;
	wl_list_for_each(sc, &clients, link) {
		if (wl_resource_get_version(sc->resource) >= SEKAI_SHELL_V1_A11Y_SINCE_VERSION) {
			sekai_shell_v1_send_a11y(sc->resource, name, arg);
		}
	}
}

bool
sekai_shell_wants_gestures(void)
{
	struct shell_client *sc;
	wl_list_for_each(sc, &clients, link) {
		if (wl_resource_get_version(sc->resource) >= SEKAI_SHELL_V1_GESTURE_SINCE_VERSION) {
			return true;
		}
	}
	return false;
}
