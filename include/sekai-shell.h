/* SPDX-License-Identifier: GPL-2.0-only */
/* SekaiOS: sekai-shell-unstable-v1 (src/sekai-shell.c) */
#ifndef LABWC_SEKAI_SHELL_H
#define LABWC_SEKAI_SHELL_H
#include <stdbool.h>
#include <stdint.h>
struct view;
void sekai_shell_init(void);
bool sekai_shell_active(void);
void sekai_shell_view_mapped(struct view *view);
void sekai_shell_view_unmapped(struct view *view);
void sekai_shell_view_changed(struct view *view);
/* 6판: 창이 주의를 끈다 (활성화 요청을 들어주지 않았을 때·X11 긴급 힌트) — 초점 창이면 아무것도 */
void sekai_shell_view_urgent(struct view *view);
void sekai_shell_drag_begin(struct view *view, int x, int y);
void sekai_shell_drag_motion(int x, int y);
void sekai_shell_drag_end(struct view *view, int x, int y, bool cancelled);
/* 셸에 창 메뉴를 보냈으면 true (셸이 없으면 false — 합성기 메뉴로) */
bool sekai_shell_window_menu(struct view *view, int x, int y);
/* 출력·배치·쓸 수 있는 영역이 바뀌었을 때 — 셸이 스냅·배치에 쓴다 */
void sekai_shell_outputs_changed(void);
/* 세 손가락 이상 쓸기를 셸이 받는가 (3판 이상으로 붙은 셸이 있다) · 끝난 쓸기의 방향을 셸에 */
bool sekai_shell_wants_gestures(void);
bool sekai_shell_gesture(const char *kind, uint32_t fingers, const char *direction);
/* 7판: 접근성 알림 (고정 키 상태·Shift 다섯 번·오른쪽 Shift 8초) */
void sekai_shell_a11y(const char *name, const char *arg);
/* 8판: 셸이 기억한 앱의 첫 창 크기 (내용 + 서버 제목줄, 테두리 빼고) — 없으면 false */
bool sekai_shell_app_size(const char *app_id, int *width, int *height);
#endif
