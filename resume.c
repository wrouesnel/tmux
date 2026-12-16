/* $OpenBSD$ */

/*
 * Copyright (c) 2026 will-forge contributors
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF MIND, USE, DATA OR PROFITS, WHETHER
 * IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING
 * OUT OF OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/stat.h>

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

#include "tmux.h"

/*
 * Persistent server state.
 *
 * The server's structure (sessions, windows, panes, layouts, options,
 * environment and paste buffers) is written to <socket>.d/state shortly after
 * it changes. A server starting while that file exists rebuilds the structure
 * from it, keeping the same session, window and pane IDs, and adopts the
 * pane holders that are still alive.
 *
 * The file is line based. Each line is a record type followed by fields
 * separated by single spaces. Fields are escaped so they contain no spaces:
 * bytes other than a safe set are written as %XX, an empty string as a lone %
 * and a missing (NULL) value as a lone ~.
 */

#define RESUME_MAGIC "tmux-resume"
#define RESUME_VERSION 1
#define RESUME_INTERVAL 1	/* seconds between checks */
#define RESUME_MAX_FIELDS 64

static struct event	 resume_timer;
static char		*resume_last;
static size_t		 resume_last_size;
static int		 resume_restoring;
static int		 resume_rescuing;
static int		 resume_force;
static int		 resume_started;

static char	*resume_read(const char *, size_t *);

/* Restored panes still to be woken up. */
struct resume_kick {
	u_int			 id;
	TAILQ_ENTRY(resume_kick) entry;
};
static TAILQ_HEAD(, resume_kick) resume_kicks =
    TAILQ_HEAD_INITIALIZER(resume_kicks);
static struct event	 resume_kick_timer;

void
resume_buf_add(struct resume_buf *rb, const void *data, size_t size)
{
	if (rb->size + size + 1 > rb->space) {
		rb->space = (rb->size + size + 1) * 2;
		rb->data = xrealloc(rb->data, rb->space);
	}
	memcpy(rb->data + rb->size, data, size);
	rb->size += size;
	rb->data[rb->size] = '\0';
}

void
resume_buf_str(struct resume_buf *rb, const char *s)
{
	resume_buf_add(rb, s, strlen(s));
}

void
resume_buf_printf(struct resume_buf *rb, const char *fmt, ...)
{
	va_list	 ap;
	char	*s;

	va_start(ap, fmt);
	xvasprintf(&s, fmt, ap);
	va_end(ap);
	resume_buf_str(rb, s);
	free(s);
}

/* Add an escaped field with a leading space. */
void
resume_buf_field_data(struct resume_buf *rb, const char *s, size_t size)
{
	static const char	 hex[] = "0123456789ABCDEF";
	char			 tmp[3];
	u_char			 ch;
	size_t			 i;

	resume_buf_add(rb, " ", 1);
	if (s == NULL) {
		resume_buf_add(rb, "~", 1);
		return;
	}
	if (size == 0) {
		resume_buf_add(rb, "%", 1);
		return;
	}
	for (i = 0; i < size; i++) {
		ch = s[i];
		if (isalnum(ch) || strchr("-_./:@,+=#[]{}$!^&*()<>?;'\"|`", ch)
		    != NULL) {
			if (ch != '\0') {
				resume_buf_add(rb, &ch, 1);
				continue;
			}
		}
		tmp[0] = '%';
		tmp[1] = hex[ch >> 4];
		tmp[2] = hex[ch & 0xf];
		resume_buf_add(rb, tmp, 3);
	}
}

void
resume_buf_field(struct resume_buf *rb, const char *s)
{
	resume_buf_field_data(rb, s, s == NULL ? 0 : strlen(s));
}

void
resume_buf_number(struct resume_buf *rb, long long n)
{
	resume_buf_printf(rb, " %lld", n);
}

/* Unescape a field in place. Returns NULL for ~. */
static char *
resume_unescape(char *s, size_t *size)
{
	char	*in, *out;
	u_int	 ch;

	if (strcmp(s, "~") == 0) {
		if (size != NULL)
			*size = 0;
		return (NULL);
	}
	if (strcmp(s, "%") == 0) {
		*s = '\0';
		if (size != NULL)
			*size = 0;
		return (s);
	}
	for (in = out = s; *in != '\0'; in++) {
		if (*in == '%' && isxdigit((u_char)in[1]) &&
		    isxdigit((u_char)in[2]) &&
		    sscanf(in + 1, "%2x", &ch) == 1) {
			*out++ = ch;
			in += 2;
		} else
			*out++ = *in;
	}
	*out = '\0';
	if (size != NULL)
		*size = out - s;
	return (s);
}

/* Write an options tree. */
static void
resume_save_options(struct resume_buf *rb, const char *scope,
    struct options *oo)
{
	struct options_entry		*o;
	struct options_array_item	*a;
	const char			*name;
	char				*value, *key;

	for (o = options_first(oo); o != NULL; o = options_next(o)) {
		name = options_name(o);
		if (options_is_array(o)) {
			resume_buf_printf(rb, "o %s", scope);
			resume_buf_field(rb, name);
			resume_buf_str(rb, " clear\n");
			a = options_array_first(o);
			while (a != NULL) {
				key = xstrdup(options_array_item_key(a));
				value = options_to_string(o, key, 0);
				resume_buf_printf(rb, "o %s", scope);
				resume_buf_field(rb, name);
				resume_buf_str(rb, " item");
				resume_buf_field(rb, key);
				resume_buf_field(rb, value);
				resume_buf_str(rb, "\n");
				free(value);
				free(key);
				a = options_array_next(a);
			}
			continue;
		}
		value = options_to_string(o, NULL, 0);
		resume_buf_printf(rb, "o %s", scope);
		resume_buf_field(rb, name);
		resume_buf_str(rb, " set");
		resume_buf_field(rb, value);
		resume_buf_str(rb, "\n");
		free(value);
	}
}

/* Write an environment. */
static void
resume_save_environ(struct resume_buf *rb, const char *scope,
    struct environ *env)
{
	struct environ_entry	*envent;

	for (envent = environ_first(env); envent != NULL;
	    envent = environ_next(envent)) {
		resume_buf_printf(rb, "e %s", scope);
		resume_buf_field(rb, envent->name);
		resume_buf_field(rb, envent->value);
		resume_buf_number(rb, envent->flags);
		resume_buf_str(rb, "\n");
	}
}

/* Write one window and its panes. */
static void
resume_save_window(struct resume_buf *rb, struct window *w)
{
	struct window_pane	*wp;
	struct layout_cell	*lc;
	char			*layout;
	int			 i;

	if (w->flags & WINDOW_ZOOMED)
		lc = w->saved_layout_root;
	else
		lc = w->layout_root;
	layout = layout_dump(w, lc, 0);

	resume_buf_printf(rb, "window %u", w->id);
	resume_buf_field(rb, w->name);
	resume_buf_printf(rb, " %u %u %u %u", w->sx, w->sy, w->xpixel,
	    w->ypixel);
	resume_buf_number(rb, (w->flags & WINDOW_ZOOMED) ? 1 : 0);
	resume_buf_number(rb, w->active != NULL ? (long long)w->active->id :
	    -1);
	resume_buf_field(rb, layout);
	resume_buf_str(rb, "\n");
	free(layout);
	resume_save_options(rb, "w", w->options);

	TAILQ_FOREACH(wp, &w->panes, entry) {
		resume_buf_printf(rb, "pane %u", wp->id);
		resume_buf_field(rb, holder_get_path(wp));
		resume_buf_number(rb, wp->pid);
		resume_buf_number(rb, (wp->fd == -1) ? 1 : 0);
		resume_buf_number(rb, wp->status);
		resume_buf_field(rb, wp->shell);
		resume_buf_field(rb, wp->cwd);
		resume_buf_field(rb, wp->base.title);
		resume_buf_str(rb, "\n");
		if (wp->argc != 0) {
			resume_buf_str(rb, "argv");
			for (i = 0; i < wp->argc; i++)
				resume_buf_field(rb, wp->argv[i]);
			resume_buf_str(rb, "\n");
		}
		resume_save_options(rb, "p", wp->options);
	}
}

/* Write one session. */
static void
resume_save_session(struct resume_buf *rb, struct session *s)
{
	struct winlink		*wl;
	struct session_group	*sg;

	resume_buf_printf(rb, "session %u", s->id);
	resume_buf_field(rb, s->name);
	resume_buf_field(rb, s->cwd);
	resume_buf_number(rb, s->creation_time.tv_sec);
	resume_buf_number(rb, s->curw != NULL ? s->curw->idx : -1);
	resume_buf_str(rb, "\n");
	if ((sg = session_group_contains(s)) != NULL) {
		resume_buf_str(rb, "group");
		resume_buf_field(rb, sg->name);
		resume_buf_str(rb, "\n");
	}
	resume_save_options(rb, "s", s->options);
	resume_save_environ(rb, "s", s->environ);
	RB_FOREACH(wl, winlinks, &s->windows)
		resume_buf_printf(rb, "link %d %u\n", wl->idx, wl->window->id);
	resume_buf_str(rb, "last");
	TAILQ_FOREACH(wl, &s->lastw, sentry)
		resume_buf_printf(rb, " %d", wl->idx);
	resume_buf_str(rb, "\n");
}

/* Serialize the whole server. */
static char *
resume_serialize(size_t *size)
{
	struct resume_buf	 rb = { 0 };
	struct window		*w;
	struct session		*s;
	struct paste_buffer	*pb;
	const char		*data;
	size_t			 bufsize;
	u_int			 nw, np;

	window_get_next_ids(&nw, &np);
	resume_buf_printf(&rb, "%s %d\n", RESUME_MAGIC, RESUME_VERSION);
	resume_buf_printf(&rb, "ids %u %u %u\n", next_session_id, nw, np);

	resume_save_options(&rb, "S", global_options);
	resume_save_options(&rb, "G", global_s_options);
	resume_save_options(&rb, "W", global_w_options);
	resume_save_environ(&rb, "G", global_environ);

	RB_FOREACH(w, windows, &windows) {
		if (w->layout_root == NULL || TAILQ_EMPTY(&w->panes))
			continue;
		resume_save_window(&rb, w);
	}
	RB_FOREACH(s, sessions, &sessions) {
		if (!session_alive(s))
			continue;
		resume_save_session(&rb, s);
	}

	pb = NULL;
	while ((pb = paste_walk(pb)) != NULL) {
		data = paste_buffer_data(pb, &bufsize);
		resume_buf_str(&rb, "buffer");
		resume_buf_field(&rb, paste_buffer_name(pb));
		resume_buf_field_data(&rb, data, bufsize);
		resume_buf_str(&rb, "\n");
	}
	resume_buf_str(&rb, "end\n");

	*size = rb.size;
	return (rb.data);
}

/*
 * Screen persistence.
 *
 * Each pane's history is appended to p<id>.hist as lines scroll off the top
 * of the screen, so a busy pane costs only the new lines. The visible screen
 * (and the main screen behind the alternate screen), cursor and modes are
 * written to p<id>.screen once output pauses. Lines are stored as text with
 * SGR sequences and replayed through the input parser on restore.
 */

#define RESUME_JOURNAL_MAX (1024 * 1024) /* journal bytes between saves */

struct resume_pane {
	u_int			 id;
	int			 seen;

	uint64_t		 generation;	/* output generation saved */
	time_t			 screen_time;

	int			 hist_valid;
	u_int			 hist_added;
	u_int			 hist_generation;
	u_int			 hist_sx;
	u_int			 hist_lines;	/* lines in the file */

	int			 jfd;		/* journal, or -1 */
	u_int			 jseq;
	size_t			 jsize;
	int			 jfull;

	RB_ENTRY(resume_pane)	 entry;
};

static int
resume_pane_cmp(struct resume_pane *a, struct resume_pane *b)
{
	if (a->id < b->id)
		return (-1);
	return (a->id > b->id);
}
RB_HEAD(resume_panes, resume_pane);
RB_GENERATE_STATIC(resume_panes, resume_pane, entry, resume_pane_cmp);
static struct resume_panes resume_panes = RB_INITIALIZER(&resume_panes);

/* Path of a pane file. */
static char *
resume_pane_path(u_int id, const char *suffix)
{
	const char	*dir;
	char		*path;

	if ((dir = holder_dir()) == NULL)
		return (NULL);
	xasprintf(&path, "%s/p%u.%s", dir, id, suffix);
	return (path);
}

/* Remove a pane's files. */
static void
resume_pane_unlink(u_int id)
{
	char	*path;

	if ((path = resume_pane_path(id, "hist")) != NULL) {
		unlink(path);
		free(path);
	}
	if ((path = resume_pane_path(id, "screen")) != NULL) {
		unlink(path);
		free(path);
	}
	if ((path = resume_pane_path(id, "journal")) != NULL) {
		unlink(path);
		free(path);
	}
}

/* Find or create the tracking entry for a pane. */
static struct resume_pane *
resume_pane_get(struct window_pane *wp)
{
	struct resume_pane	*rp, find;

	find.id = wp->id;
	rp = RB_FIND(resume_panes, &resume_panes, &find);
	if (rp == NULL) {
		rp = xcalloc(1, sizeof *rp);
		rp->id = wp->id;
		rp->generation = wp->output_generation - 1;
		rp->jfd = -1;
		RB_INSERT(resume_panes, &resume_panes, rp);
	}
	return (rp);
}

/* Free a tracking entry. */
static void
resume_pane_free(struct resume_pane *rp)
{
	if (rp->jfd != -1)
		close(rp->jfd);
	RB_REMOVE(resume_panes, &resume_panes, rp);
	free(rp);
}

/* Start a new, empty journal for a pane, with the next sequence number. */
static void
resume_journal_reset(struct window_pane *wp, struct resume_pane *rp)
{
	char	*path, header[32];
	int	 n;

	if (rp->jfd == -1) {
		if ((path = resume_pane_path(wp->id, "journal")) == NULL)
			return;
		rp->jfd = open(path, O_WRONLY|O_CREAT|O_TRUNC|O_APPEND|O_CLOEXEC,
		    S_IRUSR|S_IWUSR);
		free(path);
		if (rp->jfd == -1)
			return;
	} else if (ftruncate(rp->jfd, 0) != 0) {
		close(rp->jfd);
		rp->jfd = -1;
		return;
	}
	rp->jseq++;
	n = xsnprintf(header, sizeof header, "J %u\n", rp->jseq);
	if (write(rp->jfd, header, n) != n) {
		close(rp->jfd);
		rp->jfd = -1;
		return;
	}
	rp->jsize = 0;
	rp->jfull = 0;
}

/*
 * Record output read from a pane before it is parsed. If the server dies
 * before the next save, the new server replays it after the saved screen,
 * so nothing that was read is lost.
 */
void
resume_journal(struct window_pane *wp, const void *data, size_t size)
{
	struct resume_pane	*rp;

	if (size == 0 || resume_restoring || !holder_enabled())
		return;
	rp = resume_pane_get(wp);
	if (rp->jfd == -1)
		resume_journal_reset(wp, rp);
	if (rp->jfd == -1 || rp->jfull)
		return;
	if (rp->jsize + size > RESUME_JOURNAL_MAX) {
		/* Too much: keep the prefix, which is still consistent. */
		rp->jfull = 1;
		return;
	}
	if (write(rp->jfd, data, size) != (ssize_t)size) {
		rp->jfull = 1;
		return;
	}
	rp->jsize += size;
}

/* Add one grid line as a record. */
static void
resume_buf_line(struct resume_buf *rb, const char *tag, struct screen *s,
    struct grid *gd, u_int y)
{
	const struct grid_line	*gl;
	struct grid_cell	*lastgc = NULL;
	char			*text;

	gl = grid_peek_line(gd, y);
	text = grid_string_cells(gd, 0, y, gd->sx, &lastgc,
	    GRID_STRING_WITH_SEQUENCES, s);
	resume_buf_str(rb, tag);
	resume_buf_number(rb, (gl != NULL && (gl->flags & GRID_LINE_WRAPPED)));
	resume_buf_field(rb, text);
	resume_buf_str(rb, "\n");
	free(text);
}

/* Write data to a file, either appending or replacing it. */
static int
resume_write_file(const char *path, const char *data, size_t size,
    int append)
{
	char	*tmp = NULL;
	size_t	 done;
	ssize_t	 n;
	int	 fd;

	if (append)
		fd = open(path, O_WRONLY|O_APPEND|O_CREAT|O_CLOEXEC,
		    S_IRUSR|S_IWUSR);
	else {
		xasprintf(&tmp, "%s.tmp", path);
		fd = open(tmp, O_WRONLY|O_CREAT|O_TRUNC|O_CLOEXEC,
		    S_IRUSR|S_IWUSR);
	}
	if (fd == -1)
		goto fail;
	for (done = 0; done < size; done += n) {
		n = write(fd, data + done, size - done);
		if (n == -1 && errno == EINTR) {
			n = 0;
			continue;
		}
		if (n <= 0) {
			close(fd);
			goto fail;
		}
	}
	close(fd);
	if (tmp != NULL) {
		if (rename(tmp, path) != 0)
			goto fail;
		free(tmp);
	}
	return (0);

fail:
	log_debug("%s: %s: %s", __func__, path, strerror(errno));
	if (tmp != NULL) {
		unlink(tmp);
		free(tmp);
	}
	return (-1);
}

/* Save new history lines for a pane. */
static void
resume_save_history(struct window_pane *wp, struct resume_pane *rp)
{
	struct screen		*s = &wp->base;
	struct grid		*gd = s->grid;
	struct resume_buf	 rb = { 0 };
	u_int			 added, y, start, hlimit;
	int			 append;
	char			*path;

	/*
	 * When the alternate screen is active the main screen's history is
	 * still in the grid but nothing new scrolls into it.
	 */
	added = gd->scroll_added - rp->hist_added;
	hlimit = gd->hlimit;
	append = rp->hist_valid &&
	    gd->scroll_generation == rp->hist_generation &&
	    gd->sx == rp->hist_sx &&
	    added <= gd->hsize &&
	    rp->hist_lines + added <= hlimit * 2 + 1000;
	if (append && added == 0)
		return;

	if (append)
		start = gd->hsize - added;
	else
		start = 0;
	for (y = start; y < gd->hsize; y++)
		resume_buf_line(&rb, "H", s, gd, y);

	path = resume_pane_path(wp->id, "hist");
	if (path == NULL ||
	    resume_write_file(path, rb.data == NULL ? "" : rb.data, rb.size,
	    append) != 0)
		rp->hist_valid = 0;
	else {
		rp->hist_valid = 1;
		rp->hist_added = gd->scroll_added;
		rp->hist_generation = gd->scroll_generation;
		rp->hist_sx = gd->sx;
		if (append)
			rp->hist_lines += gd->hsize - start;
		else
			rp->hist_lines = gd->hsize;
	}
	free(path);
	free(rb.data);
}

/* Save the visible screen for a pane. */
static void
resume_save_screen(struct window_pane *wp, struct resume_pane *rp)
{
	struct screen		*s = &wp->base;
	struct grid		*gd = s->grid;
	struct resume_buf	 rb = { 0 };
	u_int			 y, sy = screen_size_y(s);
	int			 alt = (s->saved_grid != NULL);
	char			*path;

	resume_buf_printf(&rb, "S %u %u %u %u %u %u %d %d %u %u %d %u\n",
	    screen_size_x(s), sy, s->cx, s->cy, s->rupper, s->rlower,
	    s->mode, alt, s->saved_cx, s->saved_cy, (int)s->cstyle, rp->jseq);
	if (alt) {
		for (y = 0; y < s->saved_grid->sy; y++)
			resume_buf_line(&rb, "M", s, s->saved_grid, y);
		for (y = 0; y < sy; y++)
			resume_buf_line(&rb, "A", s, gd, gd->hsize + y);
	} else {
		for (y = 0; y < sy; y++)
			resume_buf_line(&rb, "M", s, gd, gd->hsize + y);
	}

	if ((path = resume_pane_path(wp->id, "screen")) != NULL) {
		resume_write_file(path, rb.data, rb.size, 0);
		free(path);
	}
	free(rb.data);
}

/* Save screens and history that have changed. */
static void
resume_save_panes(void)
{
	struct window_pane	*wp;
	struct resume_pane	*rp, *rp1;

	RB_FOREACH(rp, resume_panes, &resume_panes)
		rp->seen = 0;

	RB_FOREACH(wp, window_pane_tree, &all_window_panes) {
		if (wp->flags & PANE_DESTROYED)
			continue;
		rp = resume_pane_get(wp);
		rp->seen = 1;
		if (rp->generation == wp->output_generation)
			continue;

		/*
		 * History, screen and journal are kept consistent: the screen
		 * records which journal it includes, then the journal starts
		 * again empty with the next sequence number.
		 */
		resume_save_history(wp, rp);
		resume_save_screen(wp, rp);
		resume_journal_reset(wp, rp);
		rp->generation = wp->output_generation;
	}

	RB_FOREACH_SAFE(rp, resume_panes, &resume_panes, rp1) {
		if (rp->seen)
			continue;
		resume_pane_unlink(rp->id);
		resume_pane_free(rp);
	}
}

/* Remove all pane files. */
static void
resume_remove_panes(void)
{
	struct resume_pane	*rp, *rp1;
	struct window_pane	*wp;

	RB_FOREACH_SAFE(rp, resume_panes, &resume_panes, rp1) {
		resume_pane_unlink(rp->id);
		resume_pane_free(rp);
	}
	RB_FOREACH(wp, window_pane_tree, &all_window_panes)
		resume_pane_unlink(wp->id);
}

/* Parse a line record: tag, wrapped flag and text. */
static int
resume_parse_line(char *line, char **tag, int *wrapped, char **text,
    size_t *size)
{
	char	*f[3], *cp;
	u_int	 n = 0;

	while (n < 3 && (cp = strsep(&line, " ")) != NULL)
		f[n++] = cp;
	if (n != 3)
		return (-1);
	*tag = f[0];
	*wrapped = atoi(f[1]);
	*text = resume_unescape(f[2], size);
	if (*text == NULL) {
		*text = f[2];
		**text = '\0';
		*size = 0;
	}
	return (0);
}

/* Add a line of text to the replay stream. */
static void
resume_replay_line(struct resume_buf *rb, const char *text, size_t size)
{
	resume_buf_add(rb, text, size);
	resume_buf_str(rb, "\033[0m");
}

/* Restore a pane's history and screen from its files. */
static void
resume_restore_screen(struct window_pane *wp)
{
	struct screen		*s = &wp->base;
	struct input_ctx	*ictx;
	struct resume_buf	 rb = { 0 };
	char			*path, *data = NULL, *hist = NULL, *line, *next;
	char			*tag, *text, **lines = NULL;
	size_t			 size, tsize;
	u_int			 nlines = 0, first, i, sx, sy, cx, cy, rupper;
	u_int			 rlower, scx, scy, row = 0;
	int			 wrapped, mode, alt, cstyle;
	int			 header = 0, last_wrapped = 0, any = 0;
	char			*journal = NULL, *cp;
	size_t			 jsize = 0;
	u_int			 jseq = 0, n;

	if (resume_rescuing)
		return;	/* screens may be what crashed the last restore */
	if ((path = resume_pane_path(wp->id, "screen")) != NULL) {
		data = resume_read(path, &size);
		free(path);
	}
	if ((path = resume_pane_path(wp->id, "hist")) != NULL) {
		hist = resume_read(path, &size);
		free(path);
	}
	/* Collect history lines, keeping only the last history-limit. */
	for (line = hist; line != NULL && *line != '\0'; line = next) {
		if ((next = strchr(line, '\n')) != NULL)
			*next++ = '\0';
		lines = xreallocarray(lines, nlines + 1, sizeof *lines);
		lines[nlines++] = line;
	}
	first = 0;
	if (nlines > s->grid->hlimit)
		first = nlines - s->grid->hlimit;
	for (i = first; i < nlines; i++) {
		if (resume_parse_line(lines[i], &tag, &wrapped, &text,
		    &tsize) != 0 || strcmp(tag, "H") != 0)
			continue;
		if (any && !last_wrapped)
			resume_buf_str(&rb, "\r\n");
		resume_replay_line(&rb, text, tsize);
		last_wrapped = wrapped;
		any = 1;
	}
	free(lines);

	/* Then the visible screen. */
	alt = 0;
	for (line = data; line != NULL && *line != '\0'; line = next) {
		if ((next = strchr(line, '\n')) != NULL)
			*next++ = '\0';
		if (*line == 'S') {
			if (sscanf(line, "S %u %u %u %u %u %u %d %d %u %u %d %u",
			    &sx, &sy, &cx, &cy, &rupper, &rlower, &mode, &alt,
			    &scx, &scy, &cstyle, &jseq) == 12)
				header = 1;
			continue;
		}
		if (resume_parse_line(line, &tag, &wrapped, &text,
		    &tsize) != 0)
			continue;
		if (strcmp(tag, "M") == 0) {
			if (any && !last_wrapped)
				resume_buf_str(&rb, "\r\n");
			resume_replay_line(&rb, text, tsize);
			last_wrapped = wrapped;
			any = 1;
		} else if (strcmp(tag, "A") == 0) {
			if (row == 0) {
				if (header)
					resume_buf_printf(&rb, "\033[%u;%uH",
					    scy + 1, scx + 1);
				resume_buf_str(&rb, "\033[?1049h");
			}
			resume_buf_printf(&rb, "\033[%u;1H", row + 1);
			resume_replay_line(&rb, text, tsize);
			row++;
		}
	}

	if (rb.size != 0) {
		ictx = input_init(wp, NULL, NULL, NULL);
		input_parse_screen(ictx, s, NULL, NULL, rb.data, rb.size);
		input_free(ictx);
	}
	free(rb.data);

	if (header) {
		sx = screen_size_x(s);
		sy = screen_size_y(s);
		s->mode = mode;
		if (rupper < rlower && rlower < sy) {
			s->rupper = rupper;
			s->rlower = rlower;
		}
		s->cx = (cx < sx) ? cx : sx - 1;
		s->cy = (cy < sy) ? cy : sy - 1;
		if (alt) {
			s->saved_cx = scx;
			s->saved_cy = scy;
		}
		s->cstyle = cstyle;
	}
	/* Replay output read after the screen was saved. */
	if ((path = resume_pane_path(wp->id, "journal")) != NULL) {
		journal = resume_read(path, &jsize);
		free(path);
	}
	if (journal != NULL &&
	    sscanf(journal, "J %u", &n) == 1 &&
	    (cp = memchr(journal, '\n', jsize)) != NULL &&
	    (!header || n != jseq)) {
		cp++;
		ictx = input_init(wp, NULL, NULL, NULL);
		input_parse_screen(ictx, s, NULL, NULL, cp,
		    jsize - (cp - journal));
		input_free(ictx);
	}
	free(journal);

	wp->flags |= PANE_REDRAW;

	free(data);
	free(hist);
}

/* Remove files for panes that no longer exist. */
static void
resume_tidy_files(void)
{
	DIR		*d;
	struct dirent	*de;
	const char	*dir;
	char		*end;
	u_long		 id;

	if ((dir = holder_dir()) == NULL || (d = opendir(dir)) == NULL)
		return;
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] != 'p' || !isdigit((u_char)de->d_name[1]))
			continue;
		id = strtoul(de->d_name + 1, &end, 10);
		if (strcmp(end, ".hist") != 0 && strcmp(end, ".screen") != 0 &&
		    strcmp(end, ".journal") != 0)
			continue;
		if (window_pane_find_by_id(id) == NULL)
			resume_pane_unlink(id);
	}
	closedir(d);
}

/* Path of the state file. */
static char *
resume_path(const char *suffix)
{
	const char	*dir;
	char		*path;

	if ((dir = holder_dir()) == NULL)
		return (NULL);
	xasprintf(&path, "%s/state%s", dir, suffix);
	return (path);
}

/* Write the state now if it has changed. */
void
resume_save(void)
{
	char	*data, *path, *tmp;
	size_t	 size;
	ssize_t	 n;
	size_t	 done;
	int	 fd;

	if (resume_restoring)
		return;
	if (!holder_enabled()) {
		resume_remove();
		return;
	}

	resume_save_panes();

	data = resume_serialize(&size);
	if (resume_last != NULL && size == resume_last_size &&
	    memcmp(data, resume_last, size) == 0) {
		free(data);
		return;
	}

	path = resume_path("");
	tmp = resume_path(".tmp");
	if (path == NULL || tmp == NULL)
		goto out;
	fd = open(tmp, O_WRONLY|O_CREAT|O_TRUNC|O_CLOEXEC, S_IRUSR|S_IWUSR);
	if (fd == -1) {
		log_debug("%s: %s: %s", __func__, tmp, strerror(errno));
		goto out;
	}
	for (done = 0; done < size; done += n) {
		n = write(fd, data + done, size - done);
		if (n == -1 && errno == EINTR) {
			n = 0;
			continue;
		}
		if (n <= 0) {
			log_debug("%s: write failed: %s", __func__,
			    strerror(errno));
			close(fd);
			unlink(tmp);
			goto out;
		}
	}
	close(fd);
	if (rename(tmp, path) != 0) {
		log_debug("%s: rename failed: %s", __func__, strerror(errno));
		unlink(tmp);
		goto out;
	}
	log_debug("%s: wrote %zu bytes", __func__, size);

	free(resume_last);
	resume_last = data;
	resume_last_size = size;
	data = NULL;

out:
	free(data);
	free(path);
	free(tmp);
}

/* Remove the state file, on clean exit. */
void
resume_remove(void)
{
	char			*path;

	static const char	*suffixes[] = { "", ".failed", ".stale",
				    ".rescue-failed", NULL };
	const char		**sfx;

	/* The state and anything kept from failed restores. */
	for (sfx = suffixes; *sfx != NULL; sfx++) {
		if ((path = resume_path(*sfx)) != NULL) {
			unlink(path);
			free(path);
		}
	}
	resume_remove_panes();
	holder_remove_dir();
	free(resume_last);
	resume_last = NULL;
	resume_last_size = 0;
}

/*
 * The timer is armed only after activity, so an idle server is never woken
 * up just to find nothing has changed.
 */
static int	resume_timer_fired;

static void
resume_timer_callback(__unused int fd, __unused short events,
    __unused void *data)
{
	resume_save();
	resume_timer_fired = 1;
}

/* Called each time round the server loop. */
void
resume_loop(void)
{
	struct timeval	tv = { .tv_sec = RESUME_INTERVAL };

	if (!resume_started)
		return;
	if (resume_timer_fired) {
		/* This loop was the timer itself, not activity. */
		resume_timer_fired = 0;
		return;
	}
	if (!evtimer_pending(&resume_timer, NULL))
		evtimer_add(&resume_timer, &tv);
}

/* Start saving state after activity. */
void
resume_start(void)
{
	evtimer_set(&resume_timer, resume_timer_callback, NULL);
	resume_started = 1;
	resume_loop();
}

/* Restore context. */
struct resume_ctx {
	struct window		*w;
	struct window_pane	*wp;
	struct session		*s;
	char			*layout;
	int			 zoomed;
	int			 active;
	u_int			 next_session, next_window, next_pane;
	u_int			 max_session, max_window, max_pane;
	u_int			 adopted, panes;
	int			 curw;
	char			*group;
};

/* Restore one option line. */
static void
resume_load_option(struct resume_ctx *ctx, char **f, u_int n)
{
	struct options				*oo = NULL;
	struct options_entry			*o;
	const struct options_table_entry	*oe;
	const char				*name;
	char					*value, *cause = NULL;

	if (n < 4)
		return;
	switch (*f[1]) {
	case 'S':
		oo = global_options;
		break;
	case 'G':
		oo = global_s_options;
		break;
	case 'W':
		oo = global_w_options;
		break;
	case 's':
		if (ctx->s != NULL)
			oo = ctx->s->options;
		break;
	case 'w':
		if (ctx->w != NULL)
			oo = ctx->w->options;
		break;
	case 'p':
		if (ctx->wp != NULL)
			oo = ctx->wp->options;
		break;
	}
	if (oo == NULL)
		return;
	name = resume_unescape(f[2], NULL);
	if (name == NULL)
		return;
	oe = options_search(name);
	if (oe == NULL && *name != '@')
		return;	/* option no longer exists */

	if (strcmp(f[3], "clear") == 0) {
		o = options_get_only(oo, name);
		if (o == NULL && oe != NULL)
			o = options_default(oo, oe);
		if (o != NULL && options_is_array(o))
			options_array_clear(o);
		return;
	}
	if (strcmp(f[3], "item") == 0 && n >= 6) {
		o = options_get_only(oo, name);
		if (o == NULL && oe != NULL)
			o = options_default(oo, oe);
		if (o == NULL || !options_is_array(o))
			return;
		value = resume_unescape(f[5], NULL);
		if (value != NULL &&
		    options_array_set(o, resume_unescape(f[4], NULL), value, 0,
		    &cause) != 0) {
			log_debug("%s: %s: %s", __func__, name, cause);
			free(cause);
		}
		return;
	}
	if (strcmp(f[3], "set") == 0 && n >= 5) {
		value = resume_unescape(f[4], NULL);
		if (value == NULL)
			return;
		if (oe == NULL) {
			options_set_string(oo, name, 0, "%s", value);
			return;
		}
		if (options_from_string(oo, oe, name, value, 0, &cause) != 0) {
			log_debug("%s: %s: %s", __func__, name, cause);
			free(cause);
		}
	}
}

/* Restore one environment line. */
static void
resume_load_environ(struct resume_ctx *ctx, char **f, u_int n)
{
	struct environ	*env = NULL;
	char		*name, *value;
	int		 flags;

	if (n < 5)
		return;
	if (*f[1] == 'G')
		env = global_environ;
	else if (*f[1] == 's' && ctx->s != NULL)
		env = ctx->s->environ;
	if (env == NULL)
		return;
	name = resume_unescape(f[2], NULL);
	value = resume_unescape(f[3], NULL);
	flags = atoi(f[4]);
	if (name == NULL)
		return;
	if (value == NULL)
		environ_clear(env, name);
	else
		environ_set(env, name, flags, "%s", value);
}

/* Finish the window being restored: apply its layout. */
static void
resume_finish_window(struct resume_ctx *ctx)
{
	struct window		*w = ctx->w;
	struct window_pane	*wp;
	char			*cause = NULL;

	if (w == NULL)
		return;
	ctx->w = NULL;
	ctx->wp = NULL;

	if (TAILQ_EMPTY(&w->panes)) {
		free(ctx->layout);
		ctx->layout = NULL;
		return;
	}
	layout_init(w, TAILQ_FIRST(&w->panes));
	if (ctx->layout != NULL &&
	    layout_parse(w, ctx->layout, &cause) != 0) {
		log_debug("%s: @%u: bad layout: %s", __func__, w->id, cause);
		free(cause);
		layout_set_select(w, layout_set_lookup("tiled"));
	}
	free(ctx->layout);
	ctx->layout = NULL;

	wp = NULL;
	if (ctx->active != -1)
		wp = window_pane_find_by_id(ctx->active);
	if (wp == NULL || wp->window != w)
		wp = TAILQ_FIRST(&w->panes);
	window_set_active_pane(w, wp, 0);
	if (ctx->zoomed)
		window_zoom(wp);

	TAILQ_FOREACH(wp, &w->panes, entry)
		resume_restore_screen(wp);
}

/* Restore a window line. */
static void
resume_load_window(struct resume_ctx *ctx, char **f, u_int n)
{
	struct window	*w;
	u_int		 id, sx, sy, xp, yp, np;
	char		*name, *layout;

	resume_finish_window(ctx);
	if (n < 10)
		return;
	id = strtoul(f[1], NULL, 10);
	name = resume_unescape(f[2], NULL);
	sx = strtoul(f[3], NULL, 10);
	sy = strtoul(f[4], NULL, 10);
	xp = strtoul(f[5], NULL, 10);
	yp = strtoul(f[6], NULL, 10);
	if (sx == 0 || sy == 0 || sx > WINDOW_MAXIMUM || sy > WINDOW_MAXIMUM)
		return;
	if (window_find_by_id(id) != NULL)
		return;

	window_get_next_ids(NULL, &np);
	window_set_next_ids(id, np);
	w = window_create(sx, sy, xp, yp);
	window_add_ref(w, __func__);	/* dropped in resume_tidy */
	free(w->name);
	w->name = xstrdup(name == NULL ? "" : name);
	if (id + 1 > ctx->max_window)
		ctx->max_window = id + 1;

	ctx->w = w;
	ctx->zoomed = atoi(f[7]);
	ctx->active = atoi(f[8]);
	layout = resume_unescape(f[9], NULL);
	ctx->layout = (layout == NULL) ? NULL : xstrdup(layout);
}

/* Restore a pane line. */
static void
resume_load_pane(struct resume_ctx *ctx, char **f, u_int n)
{
	struct window		*w = ctx->w;
	struct window_pane	*wp;
	struct resume_kick	*rk;
	u_int			 id, nw;
	char			*path, *s, *cause = NULL;
	int			 dead;

	ctx->wp = NULL;
	if (w == NULL || n < 9)
		return;
	id = strtoul(f[1], NULL, 10);
	if (window_pane_find_by_id(id) != NULL)
		return;

	window_get_next_ids(&nw, NULL);
	window_set_next_ids(nw, id);
	wp = window_add_pane(w, TAILQ_LAST(&w->panes, window_panes),
	    options_get_number(global_s_options, "history-limit"), 0);
	if (id + 1 > ctx->max_pane)
		ctx->max_pane = id + 1;
	ctx->wp = wp;
	ctx->panes++;

	if ((s = resume_unescape(f[5], NULL)) != NULL) {
		free(wp->shell);
		wp->shell = xstrdup(s);
	}
	if ((s = resume_unescape(f[6], NULL)) != NULL) {
		free((void *)wp->cwd);
		wp->cwd = xstrdup(s);
	}
	if ((s = resume_unescape(f[7], NULL)) != NULL)
		screen_set_title(&wp->base, s, 0);
	wp->status = atoi(f[4]);
	dead = atoi(f[3]);

	path = resume_unescape(f[2], NULL);
	if (path != NULL && holder_adopt(wp, path, &cause) == 0) {
		ctx->adopted++;
		window_pane_set_event(wp);
		if (wp->flags & PANE_STATUSREADY) {
			/* Program exited while there was no server. */
			wp->flags |= PANE_RESUMED;
		} else {
			rk = xcalloc(1, sizeof *rk);
			rk->id = wp->id;
			TAILQ_INSERT_TAIL(&resume_kicks, rk, entry);
		}
		return;
	}
	if (cause != NULL) {
		log_debug("%s: %%%u: %s", __func__, id, cause);
		free(cause);
	}

	/* No holder: the pane is dead. */
	wp->fd = -1;
	wp->pid = -1;
	wp->flags |= (PANE_EXITED|PANE_STATUSREADY);
	if (!dead)
		wp->flags |= PANE_RESUMED;
}

/* Restore an argv line. */
static void
resume_load_argv(struct resume_ctx *ctx, char **f, u_int n)
{
	struct window_pane	*wp = ctx->wp;
	u_int			 i;
	char			*s;

	if (wp == NULL || n < 2)
		return;
	cmd_free_argv(wp->argc, wp->argv);
	wp->argc = n - 1;
	wp->argv = xcalloc(n, sizeof *wp->argv);
	for (i = 1; i < n; i++) {
		s = resume_unescape(f[i], NULL);
		wp->argv[i - 1] = xstrdup(s == NULL ? "" : s);
	}
}

/* Restore a session line. */
static void
resume_load_session(struct resume_ctx *ctx, char **f, u_int n)
{
	struct session	*s;
	struct environ	*env;
	struct options	*oo;
	u_int		 id, saved;
	char		*name, *cwd;

	resume_finish_window(ctx);
	ctx->s = NULL;
	free(ctx->group);
	ctx->group = NULL;
	if (n < 6)
		return;
	id = strtoul(f[1], NULL, 10);
	name = resume_unescape(f[2], NULL);
	cwd = resume_unescape(f[3], NULL);
	if (name == NULL || session_find(name) != NULL ||
	    session_find_by_id(id) != NULL)
		return;

	env = environ_create();
	oo = options_create(global_s_options);
	saved = next_session_id;
	next_session_id = id;
	s = session_create(NULL, name, cwd == NULL ? "/" : cwd, env, oo, NULL);
	next_session_id = saved;
	if (id + 1 > ctx->max_session)
		ctx->max_session = id + 1;
	s->creation_time.tv_sec = strtoll(f[4], NULL, 10);
	ctx->curw = atoi(f[5]);
	ctx->s = s;
}

/* Restore a link line. */
static void
resume_load_link(struct resume_ctx *ctx, char **f, u_int n)
{
	struct session	*s = ctx->s;
	struct winlink	*wl;
	struct window	*w;

	if (s == NULL || n < 3)
		return;
	if ((w = window_find_by_id(strtoul(f[2], NULL, 10))) == NULL)
		return;
	if ((wl = winlink_add(&s->windows, atoi(f[1]))) == NULL)
		return;
	wl->session = s;
	winlink_set_window(wl, w);
}

/* Restore the last window stack and current window for a session. */
static void
resume_load_last(struct resume_ctx *ctx, char **f, u_int n)
{
	struct session		*s = ctx->s;
	struct session_group	*sg;
	struct winlink		*wl;
	int			 i, idx;

	if (s == NULL)
		return;
	idx = ctx->curw;
	s->curw = winlink_find_by_index(&s->windows, idx);
	if (s->curw == NULL)
		s->curw = RB_MIN(winlinks, &s->windows);
	for (i = n - 1; i >= 1; i--) {
		wl = winlink_find_by_index(&s->windows, atoi(f[i]));
		if (wl != NULL && wl != s->curw)
			winlink_stack_push(&s->lastw, wl);
	}

	/* Join the group now the session has a current window. */
	if (ctx->group != NULL && s->curw != NULL) {
		if ((sg = session_group_find(ctx->group)) == NULL)
			sg = session_group_new(ctx->group);
		session_group_add(sg, s);
	}
	free(ctx->group);
	ctx->group = NULL;
}

/* Restore a group line. */
static void
resume_load_group(struct resume_ctx *ctx, char **f, u_int n)
{
	char	*name;

	if (ctx->s == NULL || n < 2)
		return;
	if ((name = resume_unescape(f[1], NULL)) == NULL)
		return;
	free(ctx->group);
	ctx->group = xstrdup(name);
}

/* Restore a buffer line. */
static void
resume_load_buffer(char **f, u_int n)
{
	char	*name, *data, *copy;
	size_t	 size;

	if (n < 3)
		return;
	name = resume_unescape(f[1], NULL);
	data = resume_unescape(f[2], &size);
	if (name == NULL || data == NULL || size == 0)
		return;
	copy = xmalloc(size);
	memcpy(copy, data, size);
	if (paste_set(copy, size, name, NULL) != 0)
		free(copy);
}

/* Read the whole state file. */
static char *
resume_read(const char *path, size_t *size)
{
	struct stat	 sb;
	char		*data;
	ssize_t		 n;
	size_t		 done;
	int		 fd;

	if ((fd = open(path, O_RDONLY|O_CLOEXEC)) == -1)
		return (NULL);
	if (fstat(fd, &sb) != 0 || !S_ISREG(sb.st_mode) ||
	    sb.st_uid != getuid() || sb.st_size > 1024 * 1024 * 1024) {
		close(fd);
		return (NULL);
	}
	data = xmalloc(sb.st_size + 1);
	for (done = 0; done < (size_t)sb.st_size; done += n) {
		n = read(fd, data + done, sb.st_size - done);
		if (n == -1 && errno == EINTR) {
			n = 0;
			continue;
		}
		if (n <= 0)
			break;
	}
	close(fd);
	data[done] = '\0';
	*size = done;
	return (data);
}

/* Unlink sessions whose windows are all gone and windows with no links. */
static void
resume_tidy(void)
{
	struct session		*s, *s1;
	struct window		*w, *w1;
	struct window_pane	*wp;

	RB_FOREACH_SAFE(s, sessions, &sessions, s1) {
		if (RB_EMPTY(&s->windows)) {
			session_destroy(s, 0, __func__);
			continue;
		}
		if (s->curw == NULL)
			s->curw = RB_MIN(winlinks, &s->windows);
	}
	RB_FOREACH_SAFE(w, windows, &windows, w1) {
		if (TAILQ_EMPTY(&w->winlinks)) {
			/*
			 * Never release holders of a window that could not be
			 * restored, so the programs keep running for another
			 * try.
			 */
			TAILQ_FOREACH(wp, &w->panes, entry)
				holder_detach(wp);
		}
		window_remove_ref(w, __func__);
	}
}

/* Show dead panes and wake up live ones. */
static void
resume_kick_callback(__unused int fd, __unused short events,
    __unused void *data)
{
	struct resume_kick	*rk, *rk1;
	struct window_pane	*wp;
	struct winsize		 ws;

	TAILQ_FOREACH_SAFE(rk, &resume_kicks, entry, rk1) {
		TAILQ_REMOVE(&resume_kicks, rk, entry);
		wp = window_pane_find_by_id(rk->id);
		free(rk);
		if (wp == NULL || wp->fd == -1)
			continue;

		/*
		 * Programs do not know they have a new terminal, so make them
		 * redraw by changing the size and changing it back.
		 */
		memset(&ws, 0, sizeof ws);
		ws.ws_col = wp->sx;
		ws.ws_row = wp->sy;
		ws.ws_xpixel = wp->window->xpixel * ws.ws_col;
		ws.ws_ypixel = wp->window->ypixel * ws.ws_row;
		ioctl(wp->fd, TIOCSWINSZ, &ws);
	}
}

/* Shrink each live restored pane by one row, to be restored shortly. */
static void
resume_kick_start(void)
{
	struct resume_kick	*rk;
	struct window_pane	*wp;
	struct winsize		 ws;
	struct timeval		 tv = { .tv_usec = 200000 };

	TAILQ_FOREACH(rk, &resume_kicks, entry) {
		wp = window_pane_find_by_id(rk->id);
		if (wp == NULL || wp->fd == -1 || wp->sy < 2)
			continue;
		memset(&ws, 0, sizeof ws);
		ws.ws_col = wp->sx;
		ws.ws_row = wp->sy - 1;
		ioctl(wp->fd, TIOCSWINSZ, &ws);
	}
	evtimer_set(&resume_kick_timer, resume_kick_callback, NULL);
	evtimer_add(&resume_kick_timer, &tv);
}

/* Remove every pane's saved screen and history: they may be what crashed. */
static void
resume_unlink_pane_files(void)
{
	DIR		*d;
	struct dirent	*de;
	const char	*dir;
	char		*end;
	u_long		 id;

	if ((dir = holder_dir()) == NULL || (d = opendir(dir)) == NULL)
		return;
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] != 'p' || !isdigit((u_char)de->d_name[1]))
			continue;
		id = strtoul(de->d_name + 1, &end, 10);
		if (strcmp(end, ".hist") == 0 || strcmp(end, ".screen") == 0 ||
		    strcmp(end, ".journal") == 0)
			resume_pane_unlink(id);
	}
	closedir(d);
}

/* Remove commands left by adopt-server, so they are not run. */
static void
resume_unlink_import(void)
{
	const char	*dir;
	char		*import;

	if ((dir = holder_dir()) != NULL) {
		xasprintf(&import, "%s/import.conf", dir);
		unlink(import);
		free(import);
	}
}

/*
 * Build a minimal state from the holders still running, for when restoring
 * the saved state crashed the server: one window for each holder, all in
 * one session, without screens, layouts or anything else from the state.
 * Each holder's command line gives its pane, program and socket.
 */
static char *
resume_rescue_state(size_t *size)
{
	struct resume_buf	 rb = { 0 };
	const char		*dir;
	DIR			*d;
	struct dirent		*de;
	char			 path[PATH_MAX], buf[PATH_MAX * 2], comm[64];
	char			*argv[8], *cp, *end, *hpath;
	int			 fd;
	ssize_t			 n;
	u_int			 argc, count = 0, i;
	long			 hpid, pid;
	char			 cwd[PATH_MAX];

	if ((dir = holder_dir()) == NULL || (d = opendir(dir)) == NULL)
		return (NULL);
	resume_buf_str(&rb, RESUME_MAGIC " ");
	resume_buf_printf(&rb, "%d\nids 0 0 0\n", RESUME_VERSION);
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] != 'h' ||
		    (hpid = strtol(de->d_name + 1, &end, 10)) <= 0 ||
		    *end != '\0')
			continue;
		xsnprintf(path, sizeof path, "/proc/%ld/cmdline", hpid);
		if ((fd = open(path, O_RDONLY)) == -1)
			continue;
		n = read(fd, buf, sizeof buf - 1);
		close(fd);
		if (n <= 0)
			continue;
		buf[n] = '\0';
		argc = 0;
		for (cp = buf; cp < buf + n && argc < nitems(argv);
		    cp += strlen(cp) + 1)
			argv[argc++] = cp;
		xsnprintf(path, sizeof path, "%s/%s", dir, de->d_name);
		if (argc < 6 || strcmp(argv[1], HOLDER_ARGV1) != 0 ||
		    argv[2][0] != '%' || strcmp(argv[4], path) != 0)
			continue;
		pid = strtol(argv[3], NULL, 10);
		hpath = argv[4];

		xsnprintf(path, sizeof path, "/proc/%ld/comm", pid);
		comm[0] = '\0';
		if ((fd = open(path, O_RDONLY)) != -1) {
			if ((n = read(fd, comm, sizeof comm - 1)) > 0) {
				comm[n] = '\0';
				comm[strcspn(comm, "\n")] = '\0';
			}
			close(fd);
		}
		xsnprintf(path, sizeof path, "/proc/%ld/cwd", pid);
		if ((n = readlink(path, cwd, sizeof cwd - 1)) <= 0)
			n = 0;
		cwd[n] = '\0';

		resume_buf_printf(&rb, "window %u", count);
		resume_buf_field(&rb, *comm != '\0' ? comm : "rescued");
		resume_buf_str(&rb, " 80 24 0 0 0 -1");
		resume_buf_field(&rb, NULL);
		resume_buf_printf(&rb, "\npane %s", argv[2] + 1);
		resume_buf_field(&rb, hpath);
		resume_buf_number(&rb, pid);
		resume_buf_str(&rb, " 0 0");
		resume_buf_field(&rb, NULL);
		resume_buf_field(&rb, *cwd != '\0' ? cwd : NULL);
		resume_buf_field(&rb, NULL);
		resume_buf_str(&rb, "\n");
		count++;
	}
	closedir(d);
	if (count == 0) {
		free(rb.data);
		return (NULL);
	}
	resume_buf_str(&rb, "session 0");
	resume_buf_field(&rb, "rescued");
	resume_buf_field(&rb, NULL);
	resume_buf_printf(&rb, " %lld 0\n", (long long)time(NULL));
	for (i = 0; i < count; i++)
		resume_buf_printf(&rb, "link %u %u\n", i, i);
	resume_buf_str(&rb, "last\nend\n");
	*size = rb.size;
	return (rb.data);
}

/*
 * Restore state from a previous server. Returns the number of panes
 * adopted.
 */
u_int
resume_restore(void)
{
	struct resume_ctx	 ctx;
	struct window_pane	*wp;
	u_int			*ids;
	char			*path, *data, *line, *next, *f[RESUME_MAX_FIELDS];
	char			*stale, *cp, *restoring, *import, *rescuing;
	const char		*dir;
	size_t			 size;
	u_int			 n, nw, np;
	int			 ok = 0;

	if (!holder_enabled())
		return (0);
	if ((path = resume_path("")) == NULL)
		return (0);
	restoring = resume_path(".restoring");

	/*
	 * If a previous restore never finished, it probably crashed the
	 * server, so don't try again: keep the file for debugging and start
	 * empty. The holders are left alone.
	 */
	rescuing = resume_path(".rescuing");
	if (access(rescuing, F_OK) == 0) {
		/* Rescuing crashed too: start empty, leaving the holders. */
		stale = resume_path(".rescue-failed");
		rename(rescuing, stale);
		free(stale);
		log_debug("%s: previous rescue failed", __func__);
		unlink(path);
		free(rescuing);
		free(restoring);
		free(path);
		return (0);
	}
	if (access(restoring, F_OK) == 0) {
		/*
		 * A previous restore never finished, so it probably crashed the
		 * server. Keep its file for debugging and don't try it again,
		 * but don't strand the programs: rescue them from the holders
		 * still running, with nothing else from the state.
		 */
		stale = resume_path(".failed");
		rename(restoring, stale);
		free(stale);
		log_debug("%s: previous restore failed, rescuing", __func__);
		unlink(path);
		resume_unlink_import();
		resume_unlink_pane_files();
		free(restoring);
		restoring = rescuing;
		rescuing = NULL;
		data = resume_rescue_state(&size);
		if (data == NULL || resume_write_file(restoring, data, size,
		    0) != 0) {
			free(data);
			unlink(restoring);
			free(restoring);
			free(path);
			return (0);
		}
		resume_rescuing = 1;
	} else {
		free(rescuing);
		rescuing = NULL;
		if (rename(path, restoring) != 0) {
			free(restoring);
			free(path);
			return (0);
		}
		data = resume_read(restoring, &size);
	}
	if (data == NULL) {
		unlink(restoring);
		free(restoring);
		free(path);
		return (0);
	}
	log_debug("%s: restoring from %s (%zu bytes)", __func__, path, size);

	memset(&ctx, 0, sizeof ctx);
	ctx.active = -1;
	resume_restoring = 1;

	for (line = data; line != NULL && *line != '\0'; line = next) {
		next = strchr(line, '\n');
		if (next != NULL)
			*next++ = '\0';
		n = 0;
		while ((cp = strsep(&line, " ")) != NULL &&
		    n < RESUME_MAX_FIELDS)
			f[n++] = cp;
		if (n == 0)
			continue;

		if (!ok) {
			if (n < 2 || strcmp(f[0], RESUME_MAGIC) != 0 ||
			    atoi(f[1]) != RESUME_VERSION) {
				log_debug("%s: bad header", __func__);
				break;
			}
			ok = 1;
			continue;
		}

		if (strcmp(f[0], "ids") == 0 && n >= 4) {
			ctx.next_session = strtoul(f[1], NULL, 10);
			ctx.next_window = strtoul(f[2], NULL, 10);
			ctx.next_pane = strtoul(f[3], NULL, 10);
		} else if (strcmp(f[0], "o") == 0)
			resume_load_option(&ctx, f, n);
		else if (strcmp(f[0], "e") == 0)
			resume_load_environ(&ctx, f, n);
		else if (strcmp(f[0], "window") == 0)
			resume_load_window(&ctx, f, n);
		else if (strcmp(f[0], "pane") == 0)
			resume_load_pane(&ctx, f, n);
		else if (strcmp(f[0], "argv") == 0)
			resume_load_argv(&ctx, f, n);
		else if (strcmp(f[0], "session") == 0)
			resume_load_session(&ctx, f, n);
		else if (strcmp(f[0], "group") == 0)
			resume_load_group(&ctx, f, n);
		else if (strcmp(f[0], "link") == 0)
			resume_load_link(&ctx, f, n);
		else if (strcmp(f[0], "last") == 0)
			resume_load_last(&ctx, f, n);
		else if (strcmp(f[0], "buffer") == 0)
			resume_load_buffer(f, n);
		else if (strcmp(f[0], "end") == 0)
			break;
	}
	resume_finish_window(&ctx);
	free(ctx.group);
	free(data);

	/* Make sure new objects get IDs after any restored ones. */
	if (ctx.max_session > ctx.next_session)
		ctx.next_session = ctx.max_session;
	if (ctx.max_window > ctx.next_window)
		ctx.next_window = ctx.max_window;
	if (ctx.max_pane > ctx.next_pane)
		ctx.next_pane = ctx.max_pane;
	window_get_next_ids(&nw, &np);
	if (ctx.next_window < nw)
		ctx.next_window = nw;
	if (ctx.next_pane < np)
		ctx.next_pane = np;
	window_set_next_ids(ctx.next_window, ctx.next_pane);
	if (ctx.next_session > next_session_id)
		next_session_id = ctx.next_session;

	resume_tidy();
	resume_restoring = 0;
	if (resume_rescuing)
		log_debug("%s: rescued %u panes", __func__, ctx.adopted);
	resume_rescuing = 0;

	/*
	 * Keep the old file in case nothing could be adopted, which usually
	 * means the machine was rebooted.
	 */
	if (ctx.panes != 0 && ctx.adopted == 0) {
		stale = resume_path(".stale");
		rename(restoring, stale);
		free(stale);
	}
	free(path);
	log_debug("%s: restored %u panes, adopted %u", __func__, ctx.panes,
	    ctx.adopted);

	if (ctx.adopted == 0) {
		free(restoring);
		/* Nothing alive: throw away what was restored. */
		while (!RB_EMPTY(&sessions)) {
			server_destroy_session(RB_MIN(sessions, &sessions));
			session_destroy(RB_MIN(sessions, &sessions), 0,
			    __func__);
		}
		return (0);
	}

	/* Show panes whose programs died while there was no server. */
	n = 0;
	RB_FOREACH(wp, window_pane_tree, &all_window_panes)
		n++;
	ids = xcalloc(n + 1, sizeof *ids);
	n = 0;
	RB_FOREACH(wp, window_pane_tree, &all_window_panes) {
		if (wp->fd == -1 && (wp->flags & PANE_STATUSREADY))
			ids[n++] = wp->id;
	}
	while (n-- > 0) {
		if ((wp = window_pane_find_by_id(ids[n])) != NULL)
			server_destroy_pane(wp, 0);
	}
	free(ids);
	resume_tidy_files();
	recalculate_sizes();
	resume_kick_start();
	resume_save();

	/*
	 * A server adopted from stock tmux (adopt.c) leaves its options,
	 * hooks and environment as commands. Queue them now so they run before
	 * the configuration file, as restored state does.
	 */
	if ((dir = holder_dir()) != NULL) {
		xasprintf(&import, "%s/import.conf", dir);
		if (access(import, R_OK) == 0) {
			load_cfg(import, NULL, NULL, NULL, CMD_PARSE_QUIET,
			    NULL);
			unlink(import);
		}
		free(import);
	}

	/* The new state is written, so the restore is finished. */
	unlink(restoring);
	free(restoring);
	return (ctx.adopted);
}

/* Restart state. */
static char		*resume_restart_binary;
static struct event	 resume_restart_timer;
static u_int		 resume_restart_tries;

/* Quote a string for both POSIX sh and fish. */
char *
resume_quote(const char *s)
{
	struct resume_buf	rb = { 0 };

	resume_buf_str(&rb, "'");
	for (; *s != '\0'; s++) {
		if (*s == '\'')
			resume_buf_str(&rb, "'\\''");
		else
			resume_buf_add(&rb, s, 1);
	}
	resume_buf_str(&rb, "'");
	return (rb.data);
}

/* Replace this process with a client of the new binary, which starts a new
 * server that restores everything. */
static __dead void
resume_restart_exec(void)
{
	struct window_pane	*wp;
	const char		**argv;
	u_int			  i, n = 0;

	/* Save everything now, including quiet screens. */
	resume_force = 1;
	free(resume_last);
	resume_last = NULL;
	resume_save();

	/* Forget holders so they survive; nothing is released. */
	RB_FOREACH(wp, window_pane_tree, &all_window_panes)
		holder_detach(wp);

	argv = xcalloc(cfg_nfiles * 2 + 6, sizeof *argv);
	argv[n++] = "tmux";
	argv[n++] = "-S";
	argv[n++] = socket_path;
	for (i = 0; i < cfg_nfiles; i++) {
		argv[n++] = "-f";
		argv[n++] = cfg_files[i];
	}
	if (cfg_nfiles == 0) {
		argv[n++] = "-f";
		argv[n++] = "/dev/null";
	}
	argv[n++] = "start-server";
	argv[n] = NULL;

	log_debug("%s: exec %s", __func__, resume_restart_binary);
	log_close();
	closefrom(STDERR_FILENO + 1);
	environ_clear(global_environ, "TMUX");
	unsetenv("TMUX");
	execv(resume_restart_binary, (char **)argv);
	_exit(1);
}

/* Wait for clients to go, then exec. */
static void
resume_restart_callback(__unused int fd, __unused short events,
    __unused void *data)
{
	struct timeval	tv = { .tv_usec = 100000 };

	if (!TAILQ_EMPTY(&clients) && ++resume_restart_tries < 30) {
		evtimer_add(&resume_restart_timer, &tv);
		return;
	}
	resume_restart_exec();
}

/*
 * Restart the server with the given binary (or the current one). Attached
 * clients detach and reattach to the new server.
 */
int
resume_restart(const char *binary, char **cause)
{
	struct client	*c;
	struct timeval	 tv = { .tv_usec = 100000 };
	char		 path[PATH_MAX], *cp, *qbin, *qsock, *qsess, *cmd;
	ssize_t		 n;

	if (!holder_enabled()) {
		*cause = xstrdup("server is not resumable");
		return (-1);
	}
	if (resume_restart_binary != NULL) {
		*cause = xstrdup("server is already restarting");
		return (-1);
	}
	if (binary == NULL) {
#ifdef __linux__
		n = readlink("/proc/self/exe", path, sizeof path - 1);
		if (n <= 0) {
			*cause = xstrdup("can't find tmux binary, use -b");
			return (-1);
		}
		path[n] = '\0';
		if ((cp = strstr(path, " (deleted)")) != NULL &&
		    cp[10] == '\0')
			*cp = '\0';
		binary = path;
#else
		*cause = xstrdup("no binary given, use -b");
		return (-1);
#endif
	}
	if (*binary != '/' || access(binary, X_OK) != 0) {
		xasprintf(cause, "not an executable absolute path: %s", binary);
		return (-1);
	}
	resume_restart_binary = xstrdup(binary);

	/*
	 * Stop accepting connections so reattaching clients can only find the
	 * new server.
	 */
	server_close_socket();

	qbin = resume_quote(binary);
	qsock = resume_quote(socket_path);
	TAILQ_FOREACH(c, &clients, entry) {
		if (c->session == NULL || (c->flags & CLIENT_CONTROL) ||
		    (~c->flags & CLIENT_ATTACHED)) {
			c->flags |= CLIENT_EXIT;
			continue;
		}
		qsess = resume_quote(c->session->name);
		xasprintf(&cmd, "exec /bin/sh -c 'i=0; "
		    "while [ $i -lt 100 ]; do "
		    "\"$0\" -S \"$1\" has-session -t \"=$2\" 2>/dev/null && "
		    "exec \"$0\" -S \"$1\" attach -t \"=$2\"; "
		    "sleep 0.1; i=$((i+1)); done; "
		    "echo \"tmux: server did not restart\" >&2; exit 1' "
		    "%s %s %s", qbin, qsock, qsess);
		server_client_exec(c, cmd);
		free(cmd);
		free(qsess);
	}
	free(qbin);
	free(qsock);

	evtimer_set(&resume_restart_timer, resume_restart_callback, NULL);
	evtimer_add(&resume_restart_timer, &tv);
	return (0);
}
