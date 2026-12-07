/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef LABWC_MAGNIFIER_H
#define LABWC_MAGNIFIER_H

#include <stdbool.h>

struct server;
struct output;
struct wlr_buffer;
struct wlr_box;

enum magnify_dir {
	MAGNIFY_INCREASE,
	MAGNIFY_DECREASE
};

void magnifier_toggle(void);
void magnifier_set_scale(enum magnify_dir dir);
bool output_wants_magnification(struct output *output);
void magnifier_draw(struct output *output, struct wlr_buffer *output_buffer,
	struct wlr_box *damage);
bool magnifier_is_enabled(void);
/* SekaiOS: 배율을 직접 (1.0 이상) */
void magnifier_set_absolute_scale(double scale);
/* SekaiOS: 커서 대신 이 점(레이아웃 좌표)을 가운데로 — 커서가 움직이면 다시 커서를 */
void magnifier_set_focus(bool enabled, int x, int y);
void magnifier_reset(void);

#endif /* LABWC_MAGNIFIER_H */
