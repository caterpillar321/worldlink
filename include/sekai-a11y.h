/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef LABWC_SEKAI_A11Y_H
#define LABWC_SEKAI_A11Y_H
/* SekaiOS 접근성 키 — 고정 키·필터 키·접근성 단축키·내레이터 키보드 감시 (src/sekai-a11y.c) */
#include <stdbool.h>

struct keyboard;
struct wlr_keyboard_key_event;

void sekai_a11y_init(const char *wayland_display);
void sekai_a11y_finish(void);
void sekai_a11y_reconfigure(void);

/* 키 이벤트를 더 넘기지 않으면(버림·미룸·내레이터가 가로챔) true. clear_latch: 넘긴 뒤 sekai_a11y_key_done 에 */
bool sekai_a11y_key(struct keyboard *keyboard, struct wlr_keyboard_key_event *ev, bool *clear_latch);
void sekai_a11y_key_done(bool clear_latch);
/* 마우스 단추를 누른 뒤 — 걸린 수식 키를 푼다 */
void sekai_a11y_pointer_button(void);

/* keyboard.c — 단축키 판정·앱에 넘기기 (필터 키가 미뤘던 누름을 다시 보낼 때도) */
void keyboard_sekai_process_key(struct keyboard *keyboard, struct wlr_keyboard_key_event *event);

#endif
