/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef LABWC_FOREIGN_TOPLEVEL_H
#define LABWC_FOREIGN_TOPLEVEL_H

struct view;
struct foreign_toplevel;

struct foreign_toplevel *foreign_toplevel_create(struct view *view);
void foreign_toplevel_set_parent(struct foreign_toplevel *toplevel,
	struct foreign_toplevel *parent);
void foreign_toplevel_destroy(struct foreign_toplevel *toplevel);
/* SekaiOS: ext-foreign-toplevel-list 핸들의 identifier (없으면 NULL) — 우리 규약이 창 캡처용으로 알린다 */
const char *foreign_toplevel_ext_identifier(struct foreign_toplevel *toplevel);

#endif /* LABWC_FOREIGN_TOPLEVEL_H */
