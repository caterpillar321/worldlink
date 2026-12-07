// SPDX-License-Identifier: GPL-2.0-only
#include "input/gestures.h"
#include <math.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_pointer_gestures_v1.h>
#include "common/macros.h"
#include "labwc.h"
#include "idle.h"
#include "sekai-shell.h"

/*
 * SekaiOS: 세 손가락 이상 쓸기는 셸 몫 (윈도우 정밀 터치패드처럼) — 셸이 붙어 있으면 앱에 넘기지 않고
 * 움직인 양을 모았다가, 끝날 때 방향을 우리 규약으로 알린다 (WorldLink 의 sekaigesture 와 같은 일)
 */
#define SEKAI_SWIPE_MIN 40.0     /* 이만큼(터치패드 단위 ≈ 픽셀)은 움직여야 쓸기 */
static struct {
	bool active;
	uint32_t fingers;
	double dx, dy;
} sekai_swipe;

static void
handle_pinch_begin(struct wl_listener *listener, void *data)
{
	struct seat *seat = wl_container_of(listener, seat, pinch_begin);
	struct wlr_pointer_pinch_begin_event *event = data;

	idle_manager_notify_activity(seat->wlr_seat);
	cursor_set_visible(seat, /* visible */ true);

	wlr_pointer_gestures_v1_send_pinch_begin(seat->pointer_gestures,
		seat->wlr_seat, event->time_msec, event->fingers);
}

static void
handle_pinch_update(struct wl_listener *listener, void *data)
{
	struct seat *seat = wl_container_of(listener, seat, pinch_update);
	struct wlr_pointer_pinch_update_event *event = data;

	idle_manager_notify_activity(seat->wlr_seat);
	cursor_set_visible(seat, /* visible */ true);

	wlr_pointer_gestures_v1_send_pinch_update(seat->pointer_gestures,
		seat->wlr_seat, event->time_msec, event->dx, event->dy,
		event->scale, event->rotation);
}

static void
handle_pinch_end(struct wl_listener *listener, void *data)
{
	struct seat *seat = wl_container_of(listener, seat, pinch_end);
	struct wlr_pointer_pinch_end_event *event = data;

	idle_manager_notify_activity(seat->wlr_seat);
	cursor_set_visible(seat, /* visible */ true);

	wlr_pointer_gestures_v1_send_pinch_end(seat->pointer_gestures,
		seat->wlr_seat, event->time_msec, event->cancelled);
}

static void
handle_swipe_begin(struct wl_listener *listener, void *data)
{
	struct seat *seat = wl_container_of(listener, seat, swipe_begin);
	struct wlr_pointer_swipe_begin_event *event = data;

	idle_manager_notify_activity(seat->wlr_seat);
	cursor_set_visible(seat, /* visible */ true);

	if (event->fingers >= 3 && sekai_shell_wants_gestures()) {
		sekai_swipe.active = true;
		sekai_swipe.fingers = event->fingers;
		sekai_swipe.dx = sekai_swipe.dy = 0;
		return;
	}
	wlr_pointer_gestures_v1_send_swipe_begin(seat->pointer_gestures,
		seat->wlr_seat, event->time_msec, event->fingers);
}

static void
handle_swipe_update(struct wl_listener *listener, void *data)
{
	struct seat *seat = wl_container_of(listener, seat, swipe_update);
	struct wlr_pointer_swipe_update_event *event = data;

	idle_manager_notify_activity(seat->wlr_seat);
	cursor_set_visible(seat, /* visible */ true);

	if (sekai_swipe.active) {
		sekai_swipe.dx += event->dx;
		sekai_swipe.dy += event->dy;
		return;
	}
	wlr_pointer_gestures_v1_send_swipe_update(seat->pointer_gestures,
		seat->wlr_seat, event->time_msec, event->dx, event->dy);
}

static void
handle_swipe_end(struct wl_listener *listener, void *data)
{
	struct seat *seat = wl_container_of(listener, seat, swipe_end);
	struct wlr_pointer_swipe_end_event *event = data;

	idle_manager_notify_activity(seat->wlr_seat);
	cursor_set_visible(seat, /* visible */ true);

	if (sekai_swipe.active) {
		sekai_swipe.active = false;
		double ax = fabs(sekai_swipe.dx), ay = fabs(sekai_swipe.dy);
		if (!event->cancelled && (ax >= SEKAI_SWIPE_MIN || ay >= SEKAI_SWIPE_MIN)) {
			const char *dir = ax > ay ? (sekai_swipe.dx > 0 ? "right" : "left")
				: (sekai_swipe.dy > 0 ? "down" : "up");
			sekai_shell_gesture("swipe", sekai_swipe.fingers, dir);
		}
		return;
	}
	wlr_pointer_gestures_v1_send_swipe_end(seat->pointer_gestures,
		seat->wlr_seat, event->time_msec, event->cancelled);
}

static void
handle_hold_begin(struct wl_listener *listener, void *data)
{
	struct seat *seat = wl_container_of(listener, seat, hold_begin);
	struct wlr_pointer_hold_begin_event *event = data;

	idle_manager_notify_activity(seat->wlr_seat);
	cursor_set_visible(seat, /* visible */ true);

	wlr_pointer_gestures_v1_send_hold_begin(seat->pointer_gestures,
		seat->wlr_seat, event->time_msec, event->fingers);
}

static void
handle_hold_end(struct wl_listener *listener, void *data)
{
	struct seat *seat = wl_container_of(listener, seat, hold_end);
	struct wlr_pointer_hold_end_event *event = data;

	idle_manager_notify_activity(seat->wlr_seat);
	cursor_set_visible(seat, /* visible */ true);

	wlr_pointer_gestures_v1_send_hold_end(seat->pointer_gestures,
		seat->wlr_seat, event->time_msec, event->cancelled);
}

void
gestures_init(struct seat *seat)
{
	seat->pointer_gestures = wlr_pointer_gestures_v1_create(server.wl_display);

	CONNECT_SIGNAL(seat->cursor, seat, pinch_begin);
	CONNECT_SIGNAL(seat->cursor, seat, pinch_update);
	CONNECT_SIGNAL(seat->cursor, seat, pinch_end);
	CONNECT_SIGNAL(seat->cursor, seat, swipe_begin);
	CONNECT_SIGNAL(seat->cursor, seat, swipe_update);
	CONNECT_SIGNAL(seat->cursor, seat, swipe_end);
	CONNECT_SIGNAL(seat->cursor, seat, hold_begin);
	CONNECT_SIGNAL(seat->cursor, seat, hold_end);
}

void
gestures_finish(struct seat *seat)
{
	wl_list_remove(&seat->pinch_begin.link);
	wl_list_remove(&seat->pinch_update.link);
	wl_list_remove(&seat->pinch_end.link);
	wl_list_remove(&seat->swipe_begin.link);
	wl_list_remove(&seat->swipe_update.link);
	wl_list_remove(&seat->swipe_end.link);
	wl_list_remove(&seat->hold_begin.link);
	wl_list_remove(&seat->hold_end.link);
}
