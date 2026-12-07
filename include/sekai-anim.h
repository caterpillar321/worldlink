/* SPDX-License-Identifier: GPL-2.0-only */
/* SekaiOS: 창 애니메이션 (src/sekai-anim.c) */
#ifndef LABWC_SEKAI_ANIM_H
#define LABWC_SEKAI_ANIM_H
#include <stdbool.h>
struct view;
void sekai_anim_open(struct view *view);
/* 애니메이션을 시작했으면 true — 끝나면 done(view) (숨기기) */
bool sekai_anim_minimize(struct view *view, void (*done)(struct view *view));
void sekai_anim_unminimize(struct view *view);
void sekai_anim_close(struct view *view);
void sekai_anim_view_destroy(struct view *view);
#endif
