// SPDX-License-Identifier: GPL-2.0-only
/*
 * SekaiOS: 모니터를 처음 켤 때부터 사용자 설정(해상도·주사율·위치·배율·방향)으로.
 *
 * 예전엔 기본 모드(preferred, 27Q 는 60Hz)로 켠 뒤 autostart 의 wlr-randr 가 165Hz 로 바꿨다. 부팅 화면은 이미 165Hz 라
 * 로그인 화면이 뜰 때마다 모드가 165 → 60 → 165 로 두 번 바뀌어 화면이 꺼졌다 켜졌고, 그 순간 NVIDIA 드라이버가
 * 화면 전환 신호를 놓치면(Flip event timeout) 모니터가 새로 잡히며 설정이 다 풀렸다 (메인 PC, 2026-12-29).
 * 이제 새 출력이 생길 때마다 — 켤 때도, 뺐다 꽂거나 드라이버가 다시 잡을 때도 — 여기서 읽는다.
 *
 * 환경 변수 WORLDLINK_OUTPUTS = 파일 경로. 줄 형식은 셸이 쓰는 그대로:
 *   monitor = <이름 | desc:제조사 모델 일련번호>, <WxH[@Hz] | preferred …>, <XxY | auto>, <배율 | auto>[, transform, N][, vrr, N]
 * 끄기(disable) 줄은 무시한다 — 켤 때 화면이 하나도 없게 되는 일을 막으려고. 끄는 것은 세션이 뜬 뒤 셸이 한다.
 */
#define _GNU_SOURCE   /* strsep · O_NOFOLLOW · O_CLOEXEC */
#include "sekai-outputs.h"
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <wlr/types/wlr_output.h>
#include <wlr/util/log.h>

#define MAX_FILE (64 * 1024)
#define MAX_FIELDS 12

/* 다른 사용자가 쓸 수 있는 폴더의 파일일 수 있다 — 일반 파일만, 막히지 않게, 크기를 정해 읽는다 */
static char *
read_file(const char *path)
{
	int fd = open(path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0) {
		return NULL;
	}
	struct stat st;
	char *buf = NULL;
	if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size <= MAX_FILE) {
		buf = calloc(1, MAX_FILE + 1);
		size_t len = 0;
		while (buf && len < MAX_FILE) {
			ssize_t n = read(fd, buf + len, MAX_FILE - len);
			if (n < 0 && errno == EINTR) {
				continue;
			}
			if (n <= 0) {
				break;
			}
			len += n;
		}
	}
	close(fd);
	return buf;
}

static char *
trim(char *s)
{
	s += strspn(s, " \t\r");
	size_t len = strlen(s);
	while (len > 0 && strchr(" \t\r", s[len - 1])) {
		s[--len] = '\0';
	}
	return s;
}

/* 셸의 wlrctl._desc 와 같은 꼴: "제조사 모델 일련번호" (없는 것은 뺀다) */
static bool
name_matches(struct wlr_output *o, const char *want)
{
	if (strncmp(want, "desc:", 5) != 0) {
		return strcmp(o->name, want) == 0;
	}
	want += 5;
	want += strspn(want, " ");
	if (!*want) {
		return false;
	}
	/* wlroots 의 description 은 "제조사 모델 일련번호 (커넥터)" */
	if (o->description && strncmp(o->description, want, strlen(want)) == 0) {
		return true;
	}
	char desc[512] = "";
	const char *part[] = { o->make, o->model, o->serial };
	for (size_t i = 0; i < 3; i++) {
		if (part[i] && *part[i]) {
			size_t n = strlen(desc);
			snprintf(desc + n, sizeof(desc) - n, "%s%s", n ? " " : "", part[i]);
		}
	}
	return strncmp(desc, want, strlen(want)) == 0;
}

static void
parse_fields(char *f[], int n, struct sekai_output_conf *conf)
{
	*conf = (struct sekai_output_conf){0};
	int w, h, x, y;
	double hz = 0;
	if (n > 1) {
		int got = sscanf(f[1], "%5dx%5d@%lf", &w, &h, &hz);
		if (got >= 2 && w > 0 && h > 0) {
			conf->width = w;
			conf->height = h;
			if (got == 3 && hz > 0 && hz < 2000) {
				conf->refresh = (int)lround(hz * 1000);
			}
		}
	}
	if (n > 2 && sscanf(f[2], "%6dx%6d", &x, &y) == 2) {
		conf->has_pos = true;
		conf->x = x;
		conf->y = y;
	}
	if (n > 3) {
		char *end;
		double s = strtod(f[3], &end);
		if (end != f[3] && s >= 0.25 && s <= 10) {
			/* 1/120 단위 — output.c 의 화면 설정과 같은 까닭 */
			conf->scale = roundf((float)s * 120.0f) / 120.0f;
		}
	}
	for (int i = 4; i + 1 < n; i += 2) {
		int v = atoi(f[i + 1]);
		if (!strcmp(f[i], "transform") && v >= 0 && v <= 7) {
			conf->transform = v;
		} else if (!strcmp(f[i], "vrr")) {
			conf->vrr = v > 0;
		}
	}
}

/*
 * 같은 모니터가 켜지자마자 자꾸 새로 잡히면 그 설정이 화면을 떨어뜨리고 있는 것일 수 있다 — 되풀이하지 않게
 * 6초를 못 버티고 새로 잡히기를 잇달아 여섯 번 하면 그만 쓴다 (기본 모드로 켜진다). 6초 넘게 버티면 처음부터 다시 센다
 * — 손으로 뺐다 꽂거나 가상 터미널을 오가는 것으로는 걸리지 않게 (VM 에서 20초에 네 번이면 걸리던 것)
 */
static bool
flapping(const char *name)
{
	static struct { char name[32]; time_t last; int n; } seen[8];
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	int slot = -1, oldest = 0;
	for (int i = 0; i < 8; i++) {
		if (!strncmp(seen[i].name, name, sizeof(seen[i].name) - 1)) {
			slot = i;
			break;
		}
		if (seen[i].last < seen[oldest].last) {
			oldest = i;
		}
	}
	if (slot < 0) {
		slot = oldest;
		snprintf(seen[slot].name, sizeof(seen[slot].name), "%s", name);
		seen[slot].n = 0;
	} else if (ts.tv_sec - seen[slot].last > 6) {
		seen[slot].n = 0;
	}
	seen[slot].last = ts.tv_sec;
	return ++seen[slot].n > 6;
}

bool
sekai_output_conf_find(struct wlr_output *wlr_output, struct sekai_output_conf *conf)
{
	const char *path = getenv("WORLDLINK_OUTPUTS");
	if (!path || !*path) {
		return false;
	}
	char *text = read_file(path);
	if (!text) {
		return false;
	}
	bool found = false;
	char *save = NULL;
	for (char *line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
		line = trim(line);
		if (strncmp(line, "monitor", 7) != 0) {
			continue;
		}
		line += 7;
		line += strspn(line, " \t");
		if (*line != '=') {
			continue;
		}
		char *f[MAX_FIELDS];
		int n = 0;
		char *rest = line + 1, *tok;
		while (n < MAX_FIELDS && (tok = strsep(&rest, ","))) {
			f[n++] = trim(tok);
		}
		if (n < 2 || !strcmp(f[1], "disable") || !name_matches(wlr_output, f[0])) {
			continue;
		}
		parse_fields(f, n, conf);   /* 같은 모니터가 여러 줄이면 마지막 것 */
		found = true;
	}
	free(text);
	if (found && flapping(wlr_output->name)) {
		wlr_log(WLR_INFO, "%s: 켜지자마자 자꾸 새로 잡혀 저장된 설정을 쓰지 않음", wlr_output->name);
		return false;
	}
	return found;
}

static struct wlr_output_mode *
find_mode(struct wlr_output *o, const struct sekai_output_conf *conf)
{
	struct wlr_output_mode *mode, *best = NULL;
	wl_list_for_each(mode, &o->modes, link) {
		if (mode->width != conf->width || mode->height != conf->height) {
			continue;
		}
		if (!best || (conf->refresh
				? abs(mode->refresh - conf->refresh) < abs(best->refresh - conf->refresh)
				: mode->refresh > best->refresh)) {
			best = mode;
		}
	}
	return best;
}

bool
sekai_output_conf_apply(struct wlr_output *wlr_output,
		const struct sekai_output_conf *conf, struct wlr_output_state *state)
{
	struct wlr_output_mode *mode = conf->width ? find_mode(wlr_output, conf) : NULL;
	if (!mode) {
		mode = wlr_output_preferred_mode(wlr_output);
	}
	if (mode) {
		wlr_output_state_set_mode(state, mode);
	}
	if (conf->scale > 0) {
		wlr_output_state_set_scale(state, conf->scale);
	}
	wlr_output_state_set_transform(state, conf->transform);
	if (mode && wlr_output_test_state(wlr_output, state)) {
		wlr_log(WLR_INFO, "%s: 저장된 설정으로 켬 — %dx%d@%d 배율 %.3f 방향 %d", wlr_output->name,
			mode->width, mode->height, mode->refresh, conf->scale, conf->transform);
		return true;
	}
	wlr_log(WLR_INFO, "%s: 저장된 설정을 쓸 수 없어 기본값으로", wlr_output->name);
	state->committed &= ~(WLR_OUTPUT_STATE_MODE | WLR_OUTPUT_STATE_SCALE | WLR_OUTPUT_STATE_TRANSFORM);
	return false;
}
