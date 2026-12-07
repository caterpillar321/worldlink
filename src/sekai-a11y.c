// SPDX-License-Identifier: GPL-2.0-only
/*
 * SekaiOS 접근성 키 — WorldLink(SEKAI_A11Y_KEYS · SEKAI_A11Y_MONITOR)를 labwc 로 옮김.
 *
 * 고정 키  수식 키를 혼자 눌렀다 떼면 다음 키 하나에 걸린다(걸림), 한 번 더 누르면 계속(잠금), 또 누르면 풀린다.
 *          xkb 의 latched·locked 수식 키로 넣어, 앱(wl_keyboard.modifiers)과 단축키가 모두 같이 본다.
 *          걸린 수식 키는 마우스 클릭 한 번에도 풀린다 (Ctrl 걸고 클릭 = Ctrl+클릭, 윈도우처럼)
 * 필터 키  반복 입력 무시(같은 키를 N ms 안에 다시 누르면 버림) · 누르고 있어야 입력(N ms 눌러야 들어감)
 * 단축키   Shift 다섯 번 → 고정 키, 오른쪽 Shift 8초 → 필터 키 — 셸에 알려 켤지 묻는다
 *          (규약 sekai_shell_v1.a11y: "sekaisticky" "걸림,잠금" · "sekaia11y" "sticky|filter")
 * 내레이터 화면 읽기(Orca)용 키보드 감시 — 셸의 a11yd 가 D-Bus(org.freedesktop.a11y.KeyboardMonitor) 쪽을 맡고,
 *          합성기는 키마다 가로챌지 판정해 소켓 $XDG_RUNTIME_DIR/.sekaia11y-$WAYLAND_DISPLAY.sock 으로 흘린다.
 *            데몬 → 합성기 (줄 단위):  grab 0|1 · watch 0|1 · mods <keysym>… · strokes <keysym>:<수식 마스크>…
 *            합성기 → 데몬:            k <뗌 0|1> <수식 마스크> <keysym> <유니코드> <키코드(evdev+8)> <가로챔 0|1>
 *          연결이 끊기면 가로채기를 모두 푼다 (데몬이 죽어도 키보드가 잠기지 않게)
 * 가상 키보드(화상 키보드)는 고정·필터 키에서 뺀다 — 진짜 키보드만
 */
#define _GNU_SOURCE   /* accept4 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/interfaces/wlr_keyboard.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/util/log.h>
#include <xkbcommon/xkbcommon.h>
#include <xkbcommon/xkbcommon-keysyms.h>
#include "config/rcxml.h"
#include "input/keyboard.h"
#include "labwc.h"
#include "sekai-a11y.h"
#include "sekai-shell.h"
#include "session-lock.h"

#define STICKY_ALL (WLR_MODIFIER_SHIFT | WLR_MODIFIER_CTRL | WLR_MODIFIER_ALT | WLR_MODIFIER_LOGO)

static int64_t
now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* ── 작은 집합 — (키보드, 키코드) ── */
struct key_id {
	const void *kb;
	uint32_t key;
	int64_t t;
	bool used;
};
#define KEYSET_N 64

static struct key_id *
keyset_find(struct key_id *set, const void *kb, uint32_t key)
{
	for (int i = 0; i < KEYSET_N; i++) {
		if (set[i].used && set[i].kb == kb && set[i].key == key) {
			return &set[i];
		}
	}
	return NULL;
}

static void
keyset_put(struct key_id *set, const void *kb, uint32_t key, int64_t t)
{
	struct key_id *e = keyset_find(set, kb, key);
	if (!e) {
		struct key_id *oldest = &set[0];
		for (int i = 0; i < KEYSET_N; i++) {
			if (!set[i].used) {
				oldest = &set[i];
				break;
			}
			if (set[i].t < oldest->t) {
				oldest = &set[i];
			}
		}
		e = oldest;
	}
	*e = (struct key_id){ kb, key, t, true };
}

static bool
keyset_take(struct key_id *set, const void *kb, uint32_t key)
{
	struct key_id *e = keyset_find(set, kb, key);
	if (!e) {
		return false;
	}
	e->used = false;
	return true;
}

/* ── 고정 키 ── */
static uint32_t st_latched, st_locked, st_down;
static bool st_used;

/* ── 단축키 (Shift 다섯 번 · 오른쪽 Shift 8초) ── */
static int shift_taps;
static int64_t shift_tap_at, rshift_at;
static bool rshift_down;

/* ── 필터 키 ── */
static struct key_id last_up[KEYSET_N];   /* 반복 입력 무시 — 키마다 마지막으로 뗀 때 */
static struct key_id dropped[KEYSET_N];   /* 버린 누름 — 그 뗌도 버린다 (앱이 누름 없는 뗌을 받지 않게) */
static struct {
	bool active;
	struct keyboard *kb;
	struct wlr_keyboard_key_event ev;
} slow;
static struct wl_event_source *slow_timer;
static bool slow_pass;

static uint32_t
mod_of(struct wlr_keyboard *kb, uint32_t keycode)
{
	if (!kb || !kb->xkb_state) {
		return 0;
	}
	switch (xkb_state_key_get_one_sym(kb->xkb_state, keycode + 8)) {
	case XKB_KEY_Shift_L:
	case XKB_KEY_Shift_R:
		return WLR_MODIFIER_SHIFT;
	case XKB_KEY_Control_L:
	case XKB_KEY_Control_R:
		return WLR_MODIFIER_CTRL;
	case XKB_KEY_Alt_L:
	case XKB_KEY_Alt_R:
	case XKB_KEY_Meta_L:
	case XKB_KEY_Meta_R:
		return WLR_MODIFIER_ALT;
	case XKB_KEY_Super_L:
	case XKB_KEY_Super_R:
		return WLR_MODIFIER_LOGO;
	default:
		return 0;   /* 한/영(오른쪽 Alt → Hangul)·한자 키는 수식 키가 아니다 */
	}
}

/* 진짜 키보드 하나 — 그룹 멤버에 넣으면 그룹이 나머지와 그룹 키보드에 맞춘다 */
static struct wlr_keyboard *
physical_keyboard(void)
{
	struct input *input;
	wl_list_for_each(input, &server.seat.inputs, link) {
		if (input->wlr_input_device->type != WLR_INPUT_DEVICE_KEYBOARD) {
			continue;
		}
		struct keyboard *k = (struct keyboard *)input;
		if (!k->is_virtual) {
			return k->wlr_keyboard;
		}
	}
	return NULL;
}

static void
sticky_post(void)
{
	char arg[32];
	snprintf(arg, sizeof(arg), "%u,%u", st_latched, st_locked);
	sekai_shell_a11y("sekaisticky", arg);
}

static void
sticky_apply(void)
{
	struct wlr_keyboard *kb = physical_keyboard();
	if (!kb) {
		return;
	}
	uint32_t locked = (kb->modifiers.locked & ~STICKY_ALL) | st_locked;
	wlr_keyboard_notify_modifiers(kb, kb->modifiers.depressed, st_latched, locked,
		kb->modifiers.group);
}

void
sekai_a11y_pointer_button(void)
{
	if (!st_latched) {
		return;
	}
	st_latched = 0;
	sticky_apply();
	sticky_post();
}

void
sekai_a11y_reconfigure(void)
{
	if (!rc.sekai_sticky_keys && (st_latched || st_locked)) {
		st_latched = st_locked = 0;
		sticky_apply();
		sticky_post();
	}
	if (rc.sekai_slow_ms <= 0 && slow.active) {
		slow.active = false;
		if (slow_timer) {
			wl_event_source_timer_update(slow_timer, 0);
		}
	}
}

static bool
keyboard_alive(struct keyboard *kb)
{
	struct input *input;
	wl_list_for_each(input, &server.seat.inputs, link) {
		if ((struct keyboard *)input == kb) {
			return true;
		}
	}
	return false;
}

static int
handle_slow_timer(void *data)
{
	if (!slow.active) {
		return 0;
	}
	slow.active = false;
	if (!keyboard_alive(slow.kb)) {
		return 0;
	}
	struct wlr_keyboard_key_event ev = slow.ev;
	slow_pass = true;
	keyboard_sekai_process_key(slow.kb, &ev);
	slow_pass = false;
	return 0;
}

/* ── 내레이터(Orca) 키보드 감시 ── */
#define MON_MODS 16
#define MON_STROKES 128
static struct {
	bool grab_all;   /* GrabKeyboard — 모든 키 */
	bool watch;      /* WatchKeyboard — 모든 키를 알린다 (가로채지는 않음) */
	uint32_t mods[MON_MODS];   /* Orca 수식 키 (Insert·KP_Insert·Caps_Lock 등) */
	int n_mods;
	uint32_t stroke_sym[MON_STROKES], stroke_mask[MON_STROKES];   /* 수식 키 없이 가로챌 조합 */
	int n_strokes;
} mon;
static int mon_listen_fd = -1, mon_client_fd = -1;
static struct wl_event_source *mon_listen_src, *mon_client_src;
static char mon_buf[8192];
static size_t mon_len;
static char *mon_path;

static struct key_id swallowed[KEYSET_N];   /* 누름을 가로챈 키 — 뗌도 가로챈다 (앱에 눌린 채 남지 않게) */
static struct key_id pass_mods[KEYSET_N];   /* 두 번 눌러 그대로 넘긴 Orca 수식 키 */
static struct key_id mod_down[KEYSET_N];    /* 눌려 있는 Orca 수식 키 (t 에 keysym) */
static bool mod_used;
static uint32_t solo_sym;                   /* 혼자 눌렀다 뗀 Orca 수식 키 — 곧 또 누르면 그건 그대로 */
static int64_t solo_at;

static bool
keyset_empty(struct key_id *set)
{
	for (int i = 0; i < KEYSET_N; i++) {
		if (set[i].used) {
			return false;
		}
	}
	return true;
}

static void
mon_close_client(void)
{
	if (mon_client_src) {
		wl_event_source_remove(mon_client_src);
		mon_client_src = NULL;
	}
	if (mon_client_fd >= 0) {
		close(mon_client_fd);
		mon_client_fd = -1;
	}
	mon_len = 0;
	memset(&mon, 0, sizeof(mon));   /* 가로채기를 모두 푼다 (가로챈 채 눌린 키의 뗌은 swallowed 로 마저) */
	memset(mod_down, 0, sizeof(mod_down));
	solo_sym = 0;
}

static void
mon_apply_line(char *line)
{
	char *save = NULL;
	char *cmd = strtok_r(line, " \t", &save);
	if (!cmd) {
		return;
	}
	if (!strcmp(cmd, "grab") || !strcmp(cmd, "watch")) {
		char *v = strtok_r(NULL, " \t", &save);
		bool on = v && atoi(v) != 0;
		if (!strcmp(cmd, "grab")) {
			mon.grab_all = on;
		} else {
			mon.watch = on;
		}
	} else if (!strcmp(cmd, "mods")) {
		mon.n_mods = 0;
		char *t;
		while ((t = strtok_r(NULL, " \t", &save)) && mon.n_mods < MON_MODS) {
			mon.mods[mon.n_mods++] = (uint32_t)strtoul(t, NULL, 10);
		}
	} else if (!strcmp(cmd, "strokes")) {
		mon.n_strokes = 0;
		char *t;
		while ((t = strtok_r(NULL, " \t", &save)) && mon.n_strokes < MON_STROKES) {
			char *c = strchr(t, ':');
			if (!c) {
				continue;
			}
			*c = '\0';
			mon.stroke_sym[mon.n_strokes] = (uint32_t)strtoul(t, NULL, 10);
			mon.stroke_mask[mon.n_strokes] = (uint32_t)strtoul(c + 1, NULL, 10);
			mon.n_strokes++;
		}
	}
}

static int
mon_on_client(int fd, uint32_t mask, void *data)
{
	if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
		mon_close_client();
		return 0;
	}
	for (;;) {
		if (mon_len >= sizeof(mon_buf) - 1) {
			mon_len = 0;   /* 줄이 너무 길다 — 버린다 */
		}
		ssize_t n = read(fd, mon_buf + mon_len, sizeof(mon_buf) - 1 - mon_len);
		if (n > 0) {
			mon_len += (size_t)n;
			continue;
		}
		if (n == 0) {
			mon_close_client();
			return 0;
		}
		if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
			mon_close_client();
			return 0;
		}
		break;
	}
	mon_buf[mon_len] = '\0';
	char *start = mon_buf, *nl;
	while ((nl = strchr(start, '\n'))) {
		*nl = '\0';
		mon_apply_line(start);
		start = nl + 1;
	}
	size_t rest = mon_len - (size_t)(start - mon_buf);
	memmove(mon_buf, start, rest);
	mon_len = rest;
	return 0;
}

static int
mon_on_listen(int fd, uint32_t mask, void *data)
{
	if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
		return 0;
	}
	int c = accept4(fd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
	if (c < 0) {
		return 0;
	}
	mon_close_client();   /* 새 데몬이 붙으면 옛 연결은 버린다 */
	mon_client_fd = c;
	mon_client_src = wl_event_loop_add_fd(server.wl_event_loop, c, WL_EVENT_READABLE,
		mon_on_client, NULL);
	wlr_log(WLR_INFO, "sekai-a11y: 접근성 데몬이 붙음");
	return 0;
}

static void
mon_send(bool released, uint32_t state, uint32_t sym, uint32_t uni, uint32_t keycode, bool consumed)
{
	if (mon_client_fd < 0) {
		return;
	}
	char line[96];
	int n = snprintf(line, sizeof(line), "k %d %u %u %u %u %d\n", released ? 1 : 0, state, sym, uni,
		keycode, consumed ? 1 : 0);
	if (send(mon_client_fd, line, (size_t)n, MSG_NOSIGNAL | MSG_DONTWAIT) < 0
			&& errno != EAGAIN && errno != EWOULDBLOCK) {
		mon_close_client();
	}
}

static bool
mon_is_mod(uint32_t sym)
{
	for (int i = 0; i < mon.n_mods; i++) {
		if (mon.mods[i] == sym) {
			return true;
		}
	}
	return false;
}

/* 가로챈 잠금 키(Caps Lock 을 Orca 수식 키로 쓸 때)는 켜짐 상태도 바꾸지 않는다 — 처리 뒤 되돌린다 */
static struct {
	bool pending;
	uint32_t locked;
} restore_lock;

static void
handle_restore_lock(void *data)
{
	if (!restore_lock.pending) {
		return;
	}
	restore_lock.pending = false;
	struct wlr_keyboard *kb = physical_keyboard();
	if (kb && kb->modifiers.locked != restore_lock.locked) {
		wlr_keyboard_notify_modifiers(kb, kb->modifiers.depressed, kb->modifiers.latched,
			restore_lock.locked, kb->modifiers.group);
	}
}

static bool
mon_on_key(struct keyboard *keyboard, struct wlr_keyboard_key_event *ev)
{
	if (mon_client_fd < 0 && keyset_empty(swallowed) && keyset_empty(pass_mods)) {
		return false;   /* 데몬이 없고 가로챘던 키도 없으면 할 일 없음 */
	}
	struct wlr_keyboard *kb = keyboard->wlr_keyboard;
	if (!kb || !kb->xkb_state) {
		return false;
	}
	bool pressed = ev->state == WL_KEYBOARD_KEY_STATE_PRESSED;
	uint32_t kc = ev->keycode + 8;
	uint32_t sym = xkb_state_key_get_one_sym(kb->xkb_state, kc);
	uint32_t uni = xkb_state_key_get_utf32(kb->xkb_state, kc);
	uint32_t state = xkb_state_serialize_mods(kb->xkb_state, XKB_STATE_MODS_EFFECTIVE) & 0xff;
	bool is_mod = mon_is_mod(sym);
	int64_t now = now_ms();
	bool consume = false;
	/*
	 * 잠긴 동안은 Orca 명령 키를 가로채지 않는다 — 암호를 모르는 사람이 잠금 화면에서 Orca 명령으로 알림·화면
	 * 내용을 들을 수 있었다. 읽기(키 알림)는 그대로, 잠기기 전에 누른 키의 뗌은 마저 가로챈다
	 */
	bool locked = server.session_lock_manager && server.session_lock_manager->locked;

	if (pressed && locked) {
		solo_sym = 0;
	} else if (pressed) {
		if (keyset_find(swallowed, kb, ev->keycode)) {
			consume = true;
		} else if (mon.grab_all) {
			consume = true;
		} else if (is_mod) {
			int delay = kb->repeat_info.delay > 0 ? kb->repeat_info.delay : 600;
			if (solo_sym == sym && now - solo_at <= delay) {
				solo_sym = 0;   /* 두 번째 누름은 그대로 (Insert·Caps Lock 본래 기능) */
				keyset_put(pass_mods, kb, ev->keycode, now);
			} else {
				consume = true;
				keyset_put(mod_down, kb, ev->keycode, (int64_t)sym);
				mod_used = false;
			}
		} else {
			solo_sym = 0;
			if (!keyset_empty(mod_down)) {
				consume = true;   /* Orca 수식 키를 누른 채 — Orca 명령 */
				mod_used = true;
			} else {
				for (int i = 0; i < mon.n_strokes; i++) {
					if (mon.stroke_sym[i] == sym && mon.stroke_mask[i] == state) {
						consume = true;
						break;
					}
				}
			}
		}
		if (consume) {
			keyset_put(swallowed, kb, ev->keycode, now);
		}
	} else {
		if (keyset_take(pass_mods, kb, ev->keycode)) {
			consume = false;
		} else if (keyset_take(swallowed, kb, ev->keycode)) {
			consume = true;
			struct key_id *m = keyset_find(mod_down, kb, ev->keycode);
			if (m) {
				if (!mod_used) {
					solo_sym = (uint32_t)m->t;
					solo_at = now;
				}
				m->used = false;
			}
		}
	}

	if (consume || mon.watch) {
		mon_send(!pressed, state, sym, uni, kc, consume);
	}
	if (consume && pressed && (sym == XKB_KEY_Caps_Lock || sym == XKB_KEY_Num_Lock)) {
		restore_lock.pending = true;
		restore_lock.locked = kb->modifiers.locked;
		wl_event_loop_add_idle(server.wl_event_loop, handle_restore_lock, NULL);
	}
	return consume;
}

void
sekai_a11y_init(const char *wayland_display)
{
	const char *rt = getenv("XDG_RUNTIME_DIR");
	if (!rt || !wayland_display) {
		return;
	}
	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	int n = snprintf(addr.sun_path, sizeof(addr.sun_path), "%s/.sekaia11y-%s.sock", rt,
		wayland_display);
	if (n < 0 || (size_t)n >= sizeof(addr.sun_path)) {
		return;
	}
	mon_listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (mon_listen_fd < 0) {
		return;
	}
	unlink(addr.sun_path);
	if (bind(mon_listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0
			|| listen(mon_listen_fd, 2) < 0) {
		wlr_log_errno(WLR_ERROR, "sekai-a11y: 소켓을 열 수 없음 %s", addr.sun_path);
		close(mon_listen_fd);
		mon_listen_fd = -1;
		return;
	}
	chmod(addr.sun_path, 0600);
	mon_path = strdup(addr.sun_path);
	mon_listen_src = wl_event_loop_add_fd(server.wl_event_loop, mon_listen_fd, WL_EVENT_READABLE,
		mon_on_listen, NULL);
}

void
sekai_a11y_finish(void)
{
	mon_close_client();
	if (mon_listen_src) {
		wl_event_source_remove(mon_listen_src);
		mon_listen_src = NULL;
	}
	if (mon_listen_fd >= 0) {
		close(mon_listen_fd);
		mon_listen_fd = -1;
	}
	if (mon_path) {
		unlink(mon_path);
		free(mon_path);
		mon_path = NULL;
	}
	if (slow_timer) {
		wl_event_source_remove(slow_timer);
		slow_timer = NULL;
	}
	slow.active = false;
}

bool
sekai_a11y_key(struct keyboard *keyboard, struct wlr_keyboard_key_event *ev, bool *clear_latch)
{
	*clear_latch = false;
	struct wlr_keyboard *kb = keyboard->wlr_keyboard;
	if (!keyboard->is_virtual && !slow_pass) {
		bool pressed = ev->state == WL_KEYBOARD_KEY_STATE_PRESSED;
		uint32_t mod = mod_of(kb, ev->keycode);
		int64_t now = now_ms();

		if (rc.sekai_a11y_shortcuts) {
			if (mod == WLR_MODIFIER_SHIFT && pressed) {
				if (now - shift_tap_at > 2000) {
					shift_taps = 0;
				}
				shift_tap_at = now;
				if (++shift_taps >= 5) {
					shift_taps = 0;
					sekai_shell_a11y("sekaia11y", "sticky");
				}
			} else if (pressed && mod != WLR_MODIFIER_SHIFT) {
				shift_taps = 0;
			}
			if (ev->keycode == 54 /* KEY_RIGHTSHIFT */) {
				if (pressed && !rshift_down) {
					rshift_down = true;
					rshift_at = now;
				} else if (!pressed && rshift_down) {
					rshift_down = false;
					if (now - rshift_at >= 8000) {
						sekai_shell_a11y("sekaia11y", "filter");
					}
				}
			}
		}
		/* 버린 누름의 뗌은 (반복 입력 무시·누르고 있어야 입력 어느 쪽이 버렸든) 같이 버린다 */
		if (!pressed && keyset_take(dropped, kb, ev->keycode)) {
			return true;
		}
		/* 반복 입력 무시 — 같은 키를 방금 뗐는데 또 누르면 (손떨림) 버린다 */
		if (rc.sekai_bounce_ms > 0 && !mod) {
			if (pressed) {
				struct key_id *e = keyset_find(last_up, kb, ev->keycode);
				if (e && now - e->t < rc.sekai_bounce_ms) {
					keyset_put(dropped, kb, ev->keycode, now);
					return true;
				}
			} else {
				keyset_put(last_up, kb, ev->keycode, now);
			}
		}
		/* 누르고 있어야 입력 — N ms 동안 눌려 있어야 그 누름을 넘긴다. 그 전에 떼면 둘 다 버린다 */
		if (rc.sekai_slow_ms > 0 && !mod) {
			if (pressed) {
				if (!slow_timer) {
					slow_timer = wl_event_loop_add_timer(server.wl_event_loop,
						handle_slow_timer, NULL);
				}
				/* 기다리던 다른 키는 버린다 — 윈도우처럼 한 번에 한 키만 (그 뗌도 버린다) */
				if (slow.active && (slow.ev.keycode != ev->keycode || slow.kb != keyboard)) {
					keyset_put(dropped, slow.kb->wlr_keyboard, slow.ev.keycode, now);
				}
				slow.active = true;
				slow.kb = keyboard;
				slow.ev = *ev;
				if (slow_timer) {
					wl_event_source_timer_update(slow_timer, rc.sekai_slow_ms);
				}
				return true;
			} else if (slow.active && slow.ev.keycode == ev->keycode && slow.kb == keyboard) {
				slow.active = false;
				if (slow_timer) {
					wl_event_source_timer_update(slow_timer, 0);
				}
				return true;
			}
		}
		if (rc.sekai_sticky_keys) {
			if (mod) {
				if (pressed) {
					if (!st_down) {
						st_used = false;
					}
					st_down |= mod;
				} else {
					st_down &= ~mod;
					if (!st_used) {
						if (st_locked & mod) {
							st_locked &= ~mod;
						} else if (st_latched & mod) {
							st_latched &= ~mod;
							st_locked |= mod;
						} else {
							st_latched |= mod;
						}
						sticky_apply();
						sticky_post();
					}
				}
			} else if (pressed) {
				st_used = true;
				*clear_latch = st_latched != 0;   /* 이 키를 넘긴 뒤 걸림을 푼다 */
			}
		}
	}
	/* 화면 읽기(Orca)가 가로챈 키는 단축키·앱에 넘기지 않는다 */
	if (mon_on_key(keyboard, ev)) {
		*clear_latch = false;
		return true;
	}
	return false;
}

void
sekai_a11y_key_done(bool clear_latch)
{
	if (clear_latch && st_latched) {
		st_latched = 0;
		sticky_apply();
		sticky_post();
	}
}
