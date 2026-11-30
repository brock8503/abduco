/* Tall repaint after a resize (-R rows[:never]).
 *
 * Many programs print their output once, hard-wrapped to the width at that
 * moment, so a terminal can't reflow it when the width changes. Most of them
 * do redraw their visible lines on SIGWINCH, though, and when the terminal
 * gets taller they redraw more of them. So once a width change has settled,
 * the server briefly reports a terminal `reflow_rows` tall, holds back the
 * redraw until the program goes quiet, and sends it on. When the redraw used
 * fewer rows than it was offered, it holds everything the program can show,
 * and unless the policy is "never" the clients' scrollback is cleared first
 * (ESC[3J) so one copy remains. Then the real size comes back and the program
 * redraws its visible lines below.
 *
 * It is off unless -R is given, never runs while the program is in the
 * alternate screen, and ignores changes of height alone. */

/* defaults for a config.h made before these existed */
#ifndef REFLOW_SETTLE_MS
#define REFLOW_SETTLE_MS  150
#endif
#ifndef REFLOW_FIRST_MS
#define REFLOW_FIRST_MS   500
#endif
#ifndef REFLOW_QUIET_MS
#define REFLOW_QUIET_MS   80
#endif
#ifndef REFLOW_TIMEOUT_MS
#define REFLOW_TIMEOUT_MS 1500
#endif
#ifndef REFLOW_MAX_BYTES
#define REFLOW_MAX_BYTES  (8 << 20)
#endif
/* a repaint this many lines short of the tall size still counts as full */
#define REFLOW_MARGIN     8

enum { REFLOW_IDLE, REFLOW_SETTLING, REFLOW_TALL };

static long long now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void reflow_set_pty_size(unsigned short rows, unsigned short cols) {
	struct winsize ws = { .ws_row = rows, .ws_col = cols };
	ioctl(server.pty, TIOCSWINSZ, &ws);
	server_winch();
}

static void reflow_send(const char *buf, size_t len) {
	Packet pkt = { .type = MSG_CONTENT };
	while (len > 0) {
		size_t n = len < sizeof(pkt.u.msg) ? len : sizeof(pkt.u.msg);
		memcpy(pkt.u.msg, buf, n);
		pkt.len = n;
		for (Client *c = server.clients; c; c = c->next)
			if (c->state != STATE_DISCONNECTED)
				server_send_packet(c, &pkt);
		buf += n;
		len -= n;
	}
}

/* Track whether the program is in the alternate screen: a tall terminal
 * would wreck a fullscreen program, so the repaint only runs outside it.
 * A sequence split across two reads is missed; the next one corrects it. */
static void reflow_track_alt_screen(const char *buf, size_t len) {
	static const char *modes[] = { "\033[?1049", "\033[?1047", "\033[?47" };
	for (size_t i = 0; i < len; i++) {
		if (buf[i] != '\033')
			continue;
		for (size_t m = 0; m < countof(modes); m++) {
			size_t n = strlen(modes[m]);
			if (i + n < len && !memcmp(buf + i, modes[m], n)) {
				if (buf[i + n] == 'h')
					server.alt_screen = true;
				else if (buf[i + n] == 'l')
					server.alt_screen = false;
			}
		}
	}
}

/* Send the held repaint on and restore the real size. A repaint that was cut
 * short (another resize, too much output) never clears the scrollback. */
static void reflow_finish(bool complete) {
	if (server.reflow_state == REFLOW_TALL) {
		bool fits = server.reflow_lines + REFLOW_MARGIN < reflow_rows;
		debug("reflow: finish lines=%zu bytes=%zu fits=%d\n",
		      server.reflow_lines, server.reflow_len, fits);
		if (complete && fits && reflow_clear && server.reflow_len > 0)
			reflow_send("\033[3J", 4);
		reflow_send(server.reflow_buf, server.reflow_len);
		reflow_set_pty_size(server.winsize.ws_row, server.winsize.ws_col);
	}
	server.reflow_len = server.reflow_lines = 0;
	server.reflow_state = REFLOW_IDLE;
}

static void reflow_arm(long long delay_ms) {
	if (!reflow_rows)
		return;
	if (server.reflow_state == REFLOW_TALL)
		reflow_finish(false);
	if (server.alt_screen)
		return;
	server.reflow_state = REFLOW_SETTLING;
	server.reflow_deadline = now_ms() + delay_ms;
}

/* hooks for the server */

/* The primary client resized: a pending repaint is cut short, and a width
 * change (or one arriving while a repaint is still settling) starts one. */
static void reflow_resized(unsigned short old_cols, unsigned short new_cols) {
	if (!reflow_rows)
		return;
	bool width_changed = old_cols != 0 && new_cols != old_cols;
	if (server.reflow_state == REFLOW_TALL)
		reflow_finish(false);
	if (width_changed || server.reflow_state == REFLOW_SETTLING)
		reflow_arm(REFLOW_SETTLE_MS);
}

/* KEY_REFLOW: repaint now, whatever the width did */
static void reflow_requested(void) {
	reflow_arm(0);
}

/* Output from the program. Returns true when it was held back. */
static bool reflow_output(const char *buf, size_t len) {
	if (!reflow_rows)
		return false;
	reflow_track_alt_screen(buf, len);
	if (server.reflow_state != REFLOW_TALL)
		return false;
	if (server.reflow_len + len > REFLOW_MAX_BYTES) {
		reflow_finish(false);
		return false;
	}
	if (server.reflow_len + len > server.reflow_cap) {
		size_t cap = server.reflow_cap ? server.reflow_cap : 64 * 1024;
		while (cap < server.reflow_len + len)
			cap *= 2;
		char *p = realloc(server.reflow_buf, cap);
		if (!p) {
			reflow_finish(false);
			return false;
		}
		server.reflow_buf = p;
		server.reflow_cap = cap;
	}
	memcpy(server.reflow_buf + server.reflow_len, buf, len);
	server.reflow_len += len;
	for (size_t i = 0; i < len; i++)
		if (buf[i] == '\n')
			server.reflow_lines++;
	server.reflow_deadline = now_ms() + REFLOW_QUIET_MS;
	return true;
}

/* Run any due step: start the tall pass, or end it. */
static void reflow_tick(void) {
	if (server.reflow_state == REFLOW_IDLE)
		return;
	if (!server.clients || !server.running) {
		reflow_finish(false);
		return;
	}
	long long now = now_ms();
	if (server.reflow_state == REFLOW_SETTLING && now >= server.reflow_deadline) {
		if (server.alt_screen) {
			server.reflow_state = REFLOW_IDLE;
			return;
		}
		debug("reflow: tall pass %dx%d\n", reflow_rows, server.winsize.ws_col);
		server.reflow_state = REFLOW_TALL;
		server.reflow_started = now;
		server.reflow_deadline = now + REFLOW_FIRST_MS;
		reflow_set_pty_size(reflow_rows, server.winsize.ws_col);
	} else if (server.reflow_state == REFLOW_TALL &&
	           (now >= server.reflow_deadline || now - server.reflow_started >= REFLOW_TIMEOUT_MS)) {
		reflow_finish(true);
	}
}

/* select() timeout until the next step is due, or NULL to block */
static struct timeval *reflow_timeout(struct timeval *tv) {
	if (server.reflow_state == REFLOW_IDLE)
		return NULL;
	long long deadline = server.reflow_deadline;
	if (server.reflow_state == REFLOW_TALL && server.reflow_started + REFLOW_TIMEOUT_MS < deadline)
		deadline = server.reflow_started + REFLOW_TIMEOUT_MS;
	long long wait = deadline - now_ms();
	if (wait < 0)
		wait = 0;
	tv->tv_sec = wait / 1000;
	tv->tv_usec = (wait % 1000) * 1000;
	return tv;
}
