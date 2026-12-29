/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef LABWC_SEKAI_OUTPUTS_H
#define LABWC_SEKAI_OUTPUTS_H

#include <stdbool.h>

struct wlr_output;
struct wlr_output_state;

/* SekaiOS: 모니터를 처음 켤 때 쓸 사용자 설정 (WORLDLINK_OUTPUTS 파일의 monitor 줄 하나) */
struct sekai_output_conf {
	int width, height;      /* 0 = 모드는 정하지 않음 */
	int refresh;            /* mHz, 0 = 가장 높은 것 */
	bool has_pos;
	int x, y;
	float scale;            /* 0 = 정하지 않음 */
	int transform;          /* enum wl_output_transform */
	bool vrr;
};

/* 이 모니터의 설정이 있으면 true */
bool sekai_output_conf_find(struct wlr_output *wlr_output, struct sekai_output_conf *conf);

/* conf 를 state 에 넣고 시험한다. 안 되면 state 의 모드·배율·방향을 되돌리고 false */
bool sekai_output_conf_apply(struct wlr_output *wlr_output,
	const struct sekai_output_conf *conf, struct wlr_output_state *state);

#endif /* LABWC_SEKAI_OUTPUTS_H */
