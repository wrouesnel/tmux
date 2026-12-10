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
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

#include "tmux.h"

/*
 * Pane holders.
 *
 * Each pane's program is started by a small holder process rather than by
 * the server itself. The holder creates the pty, is the parent of the pane's
 * program and keeps its own copy of the pty master. It passes the master to
 * the server, which reads and writes it directly as before.
 *
 * If the server dies without releasing the holder, the holder keeps the
 * master open, so the program sees no hangup. It waits on a unix socket in
 * the server's state directory for a new server to adopt it. It also reaps
 * the program and keeps its exit status until a server collects it.
 *
 * The holder exits only when a server sends it HOLDER_RELEASE.
 */

#define HOLDER_MAGIC 0x746d7868	/* "tmxh" */
#define HOLDER_PROTOCOL 1

#define HOLDER_FD_MASTER 3
#define HOLDER_FD_LISTEN 4
#define HOLDER_FD_CONN 5
#define HOLDER_FD_PIDFD 6	/* adopted program only */

#define HOLDER_TIMEOUT 5000	/* milliseconds */
#define HOLDER_RELEASE_TIMEOUT 500 /* milliseconds */

enum holder_msg_type {
	HOLDER_HELLO,		/* holder -> server, carries master fd */
	HOLDER_EXITED,		/* holder -> server */
	HOLDER_RELEASE,		/* server -> holder */
};

struct holder_msg {
	uint32_t	magic;
	uint32_t	protocol;
	uint32_t	type;
	int32_t		pid;	/* program pid */
	int32_t		exited;
	int32_t		status;
	char		tty[TTY_NAME_MAX];
};

struct holder {
	struct window_pane	*wp;
	pid_t			 pid;	/* holder pid */
	char			*path;
	int			 fd;
	struct event		 ev;

	struct holder_msg	 in;
	size_t			 inlen;
};

static char	*holder_dir_path;
static int	 holder_dir_ok = -1;

static void	 holder_callback(int, short, void *);

/* Whether a message has the right magic and protocol. */
static int
holder_msg_valid(struct holder_msg *msg)
{
	return (msg->magic == HOLDER_MAGIC && msg->protocol == HOLDER_PROTOCOL);
}

/* Initialize a message. */
static void
holder_msg_init(struct holder_msg *msg, enum holder_msg_type type)
{
	memset(msg, 0, sizeof *msg);
	msg->magic = HOLDER_MAGIC;
	msg->protocol = HOLDER_PROTOCOL;
	msg->type = type;
}

/* Send a message, optionally with a file descriptor. */
static int
holder_send(int fd, struct holder_msg *msg, int passfd)
{
	struct msghdr	 mh;
	struct iovec	 iov;
	struct cmsghdr	*cmsg;
	union {
		struct cmsghdr	hdr;
		char		buf[CMSG_SPACE(sizeof(int))];
	} cmsgbuf;
	ssize_t		 n;

	memset(&mh, 0, sizeof mh);
	iov.iov_base = msg;
	iov.iov_len = sizeof *msg;
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	if (passfd != -1) {
		memset(&cmsgbuf, 0, sizeof cmsgbuf);
		mh.msg_control = cmsgbuf.buf;
		mh.msg_controllen = sizeof cmsgbuf.buf;
		cmsg = CMSG_FIRSTHDR(&mh);
		cmsg->cmsg_len = CMSG_LEN(sizeof(int));
		cmsg->cmsg_level = SOL_SOCKET;
		cmsg->cmsg_type = SCM_RIGHTS;
		memcpy(CMSG_DATA(cmsg), &passfd, sizeof passfd);
	}
	do
		n = sendmsg(fd, &mh, 0);
	while (n == -1 && errno == EINTR);
	if (n != (ssize_t)sizeof *msg)
		return (-1);
	return (0);
}

/*
 * Receive a whole message with an optional file descriptor, waiting up to
 * timeout milliseconds for it.
 */
static int
holder_recv(int fd, struct holder_msg *msg, int *passfd, int timeout)
{
	struct pollfd	 pfd;
	struct msghdr	 mh;
	struct iovec	 iov;
	struct cmsghdr	*cmsg;
	union {
		struct cmsghdr	hdr;
		char		buf[CMSG_SPACE(sizeof(int))];
	} cmsgbuf;
	ssize_t		 n;
	size_t		 have = 0;
	int		 r;

	if (passfd != NULL)
		*passfd = -1;
	while (have < sizeof *msg) {
		pfd.fd = fd;
		pfd.events = POLLIN;
		r = poll(&pfd, 1, timeout);
		if (r == -1 && errno == EINTR)
			continue;
		if (r <= 0)
			goto fail;

		memset(&mh, 0, sizeof mh);
		iov.iov_base = (char *)msg + have;
		iov.iov_len = sizeof *msg - have;
		mh.msg_iov = &iov;
		mh.msg_iovlen = 1;
		mh.msg_control = cmsgbuf.buf;
		mh.msg_controllen = sizeof cmsgbuf.buf;
		n = recvmsg(fd, &mh, 0);
		if (n == -1 && errno == EINTR)
			continue;
		if (n <= 0)
			goto fail;
		for (cmsg = CMSG_FIRSTHDR(&mh); cmsg != NULL;
		    cmsg = CMSG_NXTHDR(&mh, cmsg)) {
			if (cmsg->cmsg_level == SOL_SOCKET &&
			    cmsg->cmsg_type == SCM_RIGHTS &&
			    passfd != NULL && *passfd == -1)
				memcpy(passfd, CMSG_DATA(cmsg), sizeof *passfd);
		}
		have += n;
	}
	if (!holder_msg_valid(msg))
		goto fail;
	return (0);

fail:
	if (passfd != NULL && *passfd != -1) {
		close(*passfd);
		*passfd = -1;
	}
	return (-1);
}

/* Fill in a unix socket address. */
static int
holder_sockaddr(const char *path, struct sockaddr_un *sa)
{
	memset(sa, 0, sizeof *sa);
	sa->sun_family = AF_UNIX;
	if (strlcpy(sa->sun_path, path, sizeof sa->sun_path) >=
	    sizeof sa->sun_path) {
		errno = ENAMETOOLONG;
		return (-1);
	}
	return (0);
}

/*
 * Remove the holder directory on a clean exit. It is only removed if empty,
 * so holders that are still running keep their sockets.
 */
void
holder_remove_dir(void)
{
	if (holder_dir_ok == 1 && rmdir(holder_dir_path) != 0)
		log_debug("%s: rmdir %s: %s", __func__, holder_dir_path,
		    strerror(errno));
	holder_dir_ok = -1;
}

/* Get the state directory, creating it if needed. */
const char *
holder_dir(void)
{
	struct stat	sb;

	if (holder_dir_ok != -1)
		return (holder_dir_ok ? holder_dir_path : NULL);
	holder_dir_ok = 0;

	if (socket_path == NULL || *socket_path == '\0')
		return (NULL);
	free(holder_dir_path);
	xasprintf(&holder_dir_path, "%s.d", socket_path);

	if (mkdir(holder_dir_path, S_IRWXU) != 0 && errno != EEXIST) {
		log_debug("%s: mkdir %s: %s", __func__, holder_dir_path,
		    strerror(errno));
		return (NULL);
	}
	if (lstat(holder_dir_path, &sb) != 0)
		return (NULL);
	if (!S_ISDIR(sb.st_mode) || sb.st_uid != getuid() ||
	    (sb.st_mode & (S_IRWXG|S_IRWXO)) != 0) {
		log_debug("%s: %s has bad owner or mode", __func__,
		    holder_dir_path);
		return (NULL);
	}
	holder_dir_ok = 1;
	return (holder_dir_path);
}

/* Whether new panes should be started with holders. */
int
holder_enabled(void)
{
	if (!options_get_number(global_options, "resumable"))
		return (0);
	return (holder_dir() != NULL);
}

/* Holder socket path. */
static char *
holder_path(pid_t pid)
{
	char	*path;

	xasprintf(&path, "%s/h%ld", holder_dir(), (long)pid);
	return (path);
}

/* Attach a holder connection to a pane. */
static struct holder *
holder_attach(struct window_pane *wp, pid_t pid, const char *path, int fd)
{
	struct holder	*h;

	h = xcalloc(1, sizeof *h);
	h->wp = wp;
	h->pid = pid;
	h->path = xstrdup(path);
	h->fd = fd;
	setblocking(fd, 0);
	event_set(&h->ev, fd, EV_READ|EV_PERSIST, holder_callback, h);
	event_add(&h->ev, NULL);

	wp->holder = h;
	return (h);
}

/* Free a holder connection without releasing it. */
static void
holder_free(struct holder *h)
{
	if (h->wp != NULL)
		h->wp->holder = NULL;
	event_del(&h->ev);
	if (h->fd != -1)
		close(h->fd);
	free(h->path);
	free(h);
}

/* Handle a message from a holder. */
static void
holder_dispatch(struct holder *h, struct holder_msg *msg)
{
	struct window_pane	*wp = h->wp;

	switch (msg->type) {
	case HOLDER_EXITED:
		log_debug("%%%u holder %ld: program exited (status %d)",
		    wp->id, (long)h->pid, msg->status);
		server_pane_exited(wp, msg->status);
		break;
	default:
		log_debug("%%%u holder %ld: unexpected message %u", wp->id,
		    (long)h->pid, msg->type);
		break;
	}
}

/* Holder connection is readable. */
static void
holder_callback(int fd, __unused short events, void *data)
{
	struct holder		*h = data;
	struct window_pane	*wp = h->wp;
	struct holder_msg	 msg;
	ssize_t			 n;

	for (;;) {
		n = read(fd, (char *)&h->in + h->inlen,
		    sizeof h->in - h->inlen);
		if (n == -1 && (errno == EINTR || errno == EAGAIN))
			return;
		if (n <= 0) {
			/*
			 * The holder has gone without being released, so it
			 * was killed. The pane still works through our copy
			 * of the master, but can no longer survive a crash and
			 * there is nobody to collect the exit status.
			 */
			log_debug("%%%u holder %ld lost", wp->id, (long)h->pid);
			wp->flags |= PANE_HOLDERLOST;
			holder_free(h);
			return;
		}
		h->inlen += n;
		if (h->inlen < sizeof h->in)
			continue;
		memcpy(&msg, &h->in, sizeof msg);
		h->inlen = 0;
		if (!holder_msg_valid(&msg)) {
			wp->flags |= PANE_HOLDERLOST;
			holder_free(h);
			return;
		}
		holder_dispatch(h, &msg);
		if (wp->holder != h)
			return;
	}
}

/*
 * Tell the holder the pane is finished with. It closes its master and exits,
 * which hangs up the program if it is still running and the server's copy is
 * also closed.
 */
void
holder_release(struct window_pane *wp)
{
	struct holder		*h = wp->holder;
	struct holder_msg	 msg;
	struct pollfd		 pfd;
	char			 buf[sizeof msg];

	if (h == NULL)
		return;
	log_debug("%%%u releasing holder %ld", wp->id, (long)h->pid);

	setblocking(h->fd, 1);
	holder_msg_init(&msg, HOLDER_RELEASE);
	if (holder_send(h->fd, &msg, -1) == 0) {
		/*
		 * Wait for the holder to close its master and exit, so the
		 * program is hung up now, as it would be without a holder.
		 */
		pfd.fd = h->fd;
		pfd.events = POLLIN;
		while (poll(&pfd, 1, HOLDER_RELEASE_TIMEOUT) > 0) {
			if (read(h->fd, buf, sizeof buf) <= 0)
				break;
		}
	}
	holder_free(h);
}

/*
 * Forget about the holder without releasing it, so it survives this process.
 * Used before exec for a live upgrade.
 */
void
holder_detach(struct window_pane *wp)
{
	if (wp->holder != NULL)
		holder_free(wp->holder);
}

/* Holder socket path for a pane, or NULL. */
const char *
holder_get_path(struct window_pane *wp)
{
	if (wp->holder == NULL)
		return (NULL);
	return (wp->holder->path);
}

/* Holder pid for a pane, or -1. */
pid_t
holder_get_pid(struct window_pane *wp)
{
	if (wp->holder == NULL)
		return (-1);
	return (wp->holder->pid);
}

/*
 * Start a pane's program inside a holder. Returns -1 on failure, 0 in the
 * program's process (which must then go on to exec the program) and the
 * program's pid in the server. In the server, *fd and tty are filled in.
 */
pid_t
holder_spawn(struct window_pane *wp, int *fd, char *tty, struct winsize *ws,
    char **cause)
{
	struct holder_msg	 msg;
	struct sockaddr_un	 sa;
	int			 pair[2], lfd, mfd, passfd;
	pid_t			 hpid, pid;
	char			*path, pidstr[32], idstr[32];
	char			 tmp[TTY_NAME_MAX];
	mode_t			 mask;

	if (socketpair(AF_UNIX, SOCK_STREAM, PF_UNSPEC, pair) != 0) {
		xasprintf(cause, "socketpair failed: %s", strerror(errno));
		return (-1);
	}

	switch (hpid = fork()) {
	case -1:
		xasprintf(cause, "fork failed: %s", strerror(errno));
		close(pair[0]);
		close(pair[1]);
		return (-1);
	case 0:
		break;
	default:
		/* Server. Wait for the holder to say hello. */
		close(pair[1]);
		if (holder_recv(pair[0], &msg, &passfd, HOLDER_TIMEOUT) != 0 ||
		    msg.type != HOLDER_HELLO || passfd == -1 || msg.pid <= 0) {
			xasprintf(cause, "pane holder failed to start");
			close(pair[0]);
			kill(hpid, SIGKILL);
			return (-1);
		}
		path = holder_path(hpid);
		holder_attach(wp, hpid, path, pair[0]);
		free(path);

		*fd = passfd;
		if (tty != NULL)
			strlcpy(tty, msg.tty, TTY_NAME_MAX);
		log_debug("%%%u holder %ld started program %ld on %s", wp->id,
		    (long)hpid, (long)msg.pid, msg.tty);
		return (msg.pid);
	}

	/* Holder. Leave the server's session and process group. */
	close(pair[0]);
	setsid();

#if defined(HAVE_SYSTEMD) && defined(ENABLE_CGROUPS)
	/*
	 * Move into a new cgroup before starting the program, so the holder and
	 * its program share a scope and anything that kills the server's cgroup
	 * (systemd-oomd, stopping its unit) leaves the pane alone.
	 */
	{
		char	*cgcause = NULL;

		if (systemd_move_to_new_cgroup(&cgcause) < 0)
			free(cgcause);
	}
#endif

	pid = fdforkpty(ptm_fd, &mfd, tmp, NULL, ws);
	if (pid == 0) {
		/* Program. */
		close(pair[1]);
		if (tty != NULL)
			strlcpy(tty, tmp, TTY_NAME_MAX);
		return (0);
	}
	if (pid == -1)
		_exit(1);

	/* Create the listening socket for future servers. */
	path = holder_path(getpid());
	unlink(path);
	lfd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (lfd == -1 || holder_sockaddr(path, &sa) != 0)
		_exit(1);
	mask = umask(S_IXUSR|S_IRWXG|S_IRWXO);
	if (bind(lfd, (struct sockaddr *)&sa, sizeof sa) != 0) {
		umask(mask);
		_exit(1);
	}
	umask(mask);
	if (listen(lfd, 4) != 0)
		_exit(1);

	holder_msg_init(&msg, HOLDER_HELLO);
	msg.pid = pid;
	strlcpy(msg.tty, tmp, sizeof msg.tty);
	if (holder_send(pair[1], &msg, mfd) != 0) {
		unlink(path);
		_exit(1);
	}

	/*
	 * Close the log first: its file may be one of the descriptors about to
	 * be replaced. Then move the descriptors we need into place and close
	 * the rest.
	 */
	log_close();
	if ((mfd = fcntl(mfd, F_DUPFD, 64)) == -1 ||
	    (lfd = fcntl(lfd, F_DUPFD, 64)) == -1 ||
	    (pair[1] = fcntl(pair[1], F_DUPFD, 64)) == -1)
		_exit(1);
	if (dup2(mfd, HOLDER_FD_MASTER) == -1 ||
	    dup2(lfd, HOLDER_FD_LISTEN) == -1 ||
	    dup2(pair[1], HOLDER_FD_CONN) == -1)
		_exit(1);
	closefrom(HOLDER_FD_CONN + 1);

	xsnprintf(pidstr, sizeof pidstr, "%ld", (long)pid);
	xsnprintf(idstr, sizeof idstr, "%%%u", wp->id);
	chdir("/");

#ifdef __linux__
	/*
	 * Exec a fresh copy of ourselves so the holder does not keep the
	 * server's memory alive after the server is gone. /proc/self/exe is the
	 * running binary even if it has since been replaced on disk, so the
	 * protocol always matches.
	 */
	execl("/proc/self/exe", "tmux: pane holder", HOLDER_ARGV1, idstr,
	    pidstr, path, tmp, (char *)NULL);
#endif
	holder_main(pid, path, tmp, -1);
	/* NOTREACHED */
}

/*
 * Start a holder for a program that is already running on another server's
 * pty (see adopt.c). mfd is a copy of the pty master and pidfd refers to the
 * program. Called outside any server. Returns the holder's pid and sets
 * *path to its socket, or returns -1.
 */
pid_t
holder_spawn_adopted(u_int id, pid_t pid, int mfd, int pidfd,
    const char *tty, char **path, char **cause)
{
	struct sockaddr_un	 sa;
	int			 lfd, ok[2], tmpfd[3];
	pid_t			 hpid;
	char			*hpath, pidstr[32], idstr[32], c;
	mode_t			 mask;
	ssize_t			 n;

	if (pipe(ok) != 0) {
		xasprintf(cause, "pipe failed: %s", strerror(errno));
		return (-1);
	}
	fcntl(ok[1], F_SETFD, FD_CLOEXEC);

	switch (hpid = fork()) {
	case -1:
		xasprintf(cause, "fork failed: %s", strerror(errno));
		close(ok[0]);
		close(ok[1]);
		return (-1);
	case 0:
		break;
	default:
		/* EOF means the holder exec'd; a byte means it failed. */
		close(ok[1]);
		do
			n = read(ok[0], &c, 1);
		while (n == -1 && errno == EINTR);
		close(ok[0]);
		if (n != 0) {
			xasprintf(cause, "pane holder for %%%u failed to start",
			    id);
			waitpid(hpid, NULL, 0);
			return (-1);
		}
		*path = holder_path(hpid);
		return (hpid);
	}

	/* Holder. */
	close(ok[0]);
	setsid();
#if defined(HAVE_SYSTEMD) && defined(ENABLE_CGROUPS)
	{
		char	*cgcause = NULL;

		if (systemd_move_to_new_cgroup(&cgcause) < 0)
			free(cgcause);
	}
#endif

	hpath = holder_path(getpid());
	unlink(hpath);
	lfd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (lfd == -1 || holder_sockaddr(hpath, &sa) != 0)
		goto fail;
	mask = umask(S_IXUSR|S_IRWXG|S_IRWXO);
	if (bind(lfd, (struct sockaddr *)&sa, sizeof sa) != 0) {
		umask(mask);
		goto fail;
	}
	umask(mask);
	if (listen(lfd, 4) != 0)
		goto fail;

	if ((tmpfd[0] = fcntl(mfd, F_DUPFD, 64)) == -1 ||
	    (tmpfd[1] = fcntl(lfd, F_DUPFD, 64)) == -1 ||
	    (tmpfd[2] = fcntl(pidfd, F_DUPFD, 64)) == -1 ||
	    (ok[1] = fcntl(ok[1], F_DUPFD_CLOEXEC, 64)) == -1)
		goto fail;
	if (dup2(tmpfd[0], HOLDER_FD_MASTER) == -1 ||
	    dup2(tmpfd[1], HOLDER_FD_LISTEN) == -1 ||
	    dup2(tmpfd[2], HOLDER_FD_PIDFD) == -1)
		goto fail;
	close(HOLDER_FD_CONN);
	for (n = HOLDER_FD_PIDFD + 1; n < 64; n++)
		close(n);
	close(tmpfd[0]);
	close(tmpfd[1]);
	close(tmpfd[2]);
	{
		int	fd;

		/* Close everything else except the status pipe. */
		for (fd = 64; fd < 1024; fd++) {
			if (fd != ok[1])
				close(fd);
		}
	}
	if ((n = open("/dev/null", O_RDWR)) != -1) {
		dup2(n, STDIN_FILENO);
		dup2(n, STDOUT_FILENO);
		dup2(n, STDERR_FILENO);
		if (n > STDERR_FILENO && n != HOLDER_FD_MASTER &&
		    n != HOLDER_FD_LISTEN && n != HOLDER_FD_PIDFD)
			close(n);
	}

	xsnprintf(pidstr, sizeof pidstr, "%ld", (long)pid);
	xsnprintf(idstr, sizeof idstr, "%%%u", id);
	chdir("/");
#ifdef __linux__
	execl("/proc/self/exe", "tmux: pane holder", HOLDER_ARGV1, idstr,
	    pidstr, hpath, tty, "adopted", (char *)NULL);
	goto fail;
#else
	close(ok[1]);
	holder_main(pid, hpath, tty, HOLDER_FD_PIDFD);
#endif

fail:
	write(ok[1], "x", 1);
	_exit(1);
}

/* Holder state. */
static volatile sig_atomic_t	 holder_sigchld;
static int			 holder_sigpipe[2] = { -1, -1 };

static void
holder_signal(int sig)
{
	int	saved = errno;

	if (sig == SIGCHLD) {
		holder_sigchld = 1;
		if (holder_sigpipe[1] != -1)
			write(holder_sigpipe[1], "", 1);
	}
	errno = saved;
}

/* Entry point from main() when executed as a holder. */
__dead void
holder_exec_main(int argc, char **argv)
{
	pid_t	pid;
	int	pidfd = -1;

	if (argc == 7 && strcmp(argv[6], "adopted") == 0)
		pidfd = HOLDER_FD_PIDFD;
	else if (argc != 6)
		_exit(1);
	pid = (pid_t)strtol(argv[3], NULL, 10);
	if (pid <= 0)
		_exit(1);
	holder_main(pid, argv[4], argv[5], pidfd);
}

/*
 * Holder main loop. pidfd is -1 if the program is our child. Otherwise the
 * program was adopted from another server (see adopt.c): it is not our
 * child, there is no server connection yet, and pidfd tells us when it
 * exits. Its exit status can't be collected, so it is reported as 0.
 */
__dead void
holder_main(pid_t pid, const char *path, const char *tty, int pidfd)
{
	struct sigaction	 sa;
	struct pollfd		 pfd[4];
	struct holder_msg	 msg;
	sigset_t		 set;
	int			 lfd = HOLDER_FD_LISTEN, cfd = HOLDER_FD_CONN;
	int			 mfd = HOLDER_FD_MASTER, nfd, status = 0;
	int			 exited = 0, sent = 0, il, ic, ip;
	uid_t			 uid;
	gid_t			 gid;
	pid_t			 r;
	char			 c;

	if (pipe(holder_sigpipe) != 0)
		_exit(1);
	setblocking(holder_sigpipe[0], 0);
	setblocking(holder_sigpipe[1], 0);
	fcntl(holder_sigpipe[0], F_SETFD, FD_CLOEXEC);
	fcntl(holder_sigpipe[1], F_SETFD, FD_CLOEXEC);

	memset(&sa, 0, sizeof sa);
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = SA_RESTART;
	sa.sa_handler = SIG_IGN;
	sigaction(SIGHUP, &sa, NULL);
	sigaction(SIGPIPE, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGQUIT, &sa, NULL);
	sigaction(SIGTSTP, &sa, NULL);
	sigaction(SIGTTIN, &sa, NULL);
	sigaction(SIGTTOU, &sa, NULL);
	sigaction(SIGUSR1, &sa, NULL);
	sigaction(SIGUSR2, &sa, NULL);
	sigaction(SIGWINCH, &sa, NULL);
	sa.sa_handler = SIG_DFL;
	sigaction(SIGTERM, &sa, NULL);
	sa.sa_handler = holder_signal;
	sa.sa_flags = SA_RESTART;
	sigaction(SIGCHLD, &sa, NULL);

	sigemptyset(&set);
	sigprocmask(SIG_SETMASK, &set, NULL);
	holder_sigchld = 1;	/* check once in case it already exited */
	if (pidfd != -1)
		cfd = -1;

	for (;;) {
		if (pidfd != -1 && holder_sigchld) {
			holder_sigchld = 0;
			while (read(holder_sigpipe[0], &c, 1) == 1)
				/* nothing */;
			while (waitpid(WAIT_ANY, NULL, WNOHANG) > 0)
				/* nothing */;
		} else if (holder_sigchld) {
			holder_sigchld = 0;
			while (read(holder_sigpipe[0], &c, 1) == 1)
				/* nothing */;
			while (!exited &&
			    (r = waitpid(pid, &status, WNOHANG|WUNTRACED)) > 0) {
				if (WIFSTOPPED(status)) {
					if (WSTOPSIG(status) == SIGTTIN ||
					    WSTOPSIG(status) == SIGTTOU)
						continue;
					if (killpg(pid, SIGCONT) != 0)
						kill(pid, SIGCONT);
				} else if (WIFEXITED(status) ||
				    WIFSIGNALED(status))
					exited = 1;
			}
			if (!exited && r == -1 && errno == ECHILD) {
				exited = 1;
				status = 0;
			}
			/* Reap anything else (should not be anything). */
			while (waitpid(WAIT_ANY, NULL, WNOHANG) > 0)
				/* nothing */;
		}
		if (exited && !sent && cfd != -1) {
			holder_msg_init(&msg, HOLDER_EXITED);
			msg.pid = pid;
			msg.exited = 1;
			msg.status = status;
			if (holder_send(cfd, &msg, -1) == 0)
				sent = 1;
		}

		nfd = 0;
		ic = ip = -1;
		pfd[nfd].fd = holder_sigpipe[0];
		pfd[nfd++].events = POLLIN;
		il = nfd;
		pfd[nfd].fd = lfd;
		pfd[nfd++].events = POLLIN;
		if (cfd != -1) {
			ic = nfd;
			pfd[nfd].fd = cfd;
			pfd[nfd++].events = POLLIN;
		}
		if (pidfd != -1 && !exited) {
			ip = nfd;
			pfd[nfd].fd = pidfd;
			pfd[nfd++].events = POLLIN;
		}
		if (poll(pfd, nfd, -1) == -1) {
			if (errno == EINTR)
				continue;
			_exit(1);
		}

		if (ip != -1 && (pfd[ip].revents & (POLLIN|POLLHUP|POLLERR))) {
			/* The adopted program has exited. */
			exited = 1;
			status = 0;
			close(pidfd);
			pidfd = -2;	/* no longer -1: still adopted */
			continue;
		}

		if (pfd[il].revents & POLLIN) {
			r = accept(lfd, NULL, NULL);
			if (r != -1) {
				if (getpeereid(r, &uid, &gid) != 0 ||
				    uid != getuid()) {
					close(r);
					continue;
				}
				/* A new server replaces any old one. */
				if (cfd != -1)
					close(cfd);
				cfd = r;
				holder_msg_init(&msg, HOLDER_HELLO);
				msg.pid = pid;
				msg.exited = exited;
				msg.status = status;
				strlcpy(msg.tty, tty, sizeof msg.tty);
				if (holder_send(cfd, &msg, mfd) != 0) {
					close(cfd);
					cfd = -1;
				}
				sent = exited;
				continue;
			}
		}

		if (ic != -1 && (pfd[ic].revents & (POLLIN|POLLHUP|POLLERR))) {
			if (holder_recv(cfd, &msg, NULL, 0) != 0) {
				/*
				 * Server gone without releasing us: it
				 * crashed. Keep the master open and wait for
				 * a new server.
				 */
				close(cfd);
				cfd = -1;
				sent = 0;
				continue;
			}
			if (msg.type == HOLDER_RELEASE) {
				close(mfd);
				unlink(path);
				_exit(0);
			}
		}
	}
}

/*
 * Adopt a surviving holder. Fills in the pane's pid, fd and tty. Returns 0 on
 * success, or -1 if the holder is gone.
 */
int
holder_adopt(struct window_pane *wp, const char *path, char **cause)
{
	struct sockaddr_un	 sa;
	struct holder_msg	 msg;
	int			 fd, passfd;
	const char		*s;
	pid_t			 hpid;

	if (holder_sockaddr(path, &sa) != 0) {
		xasprintf(cause, "%s: %s", path, strerror(errno));
		return (-1);
	}
	if ((fd = socket(AF_UNIX, SOCK_STREAM, 0)) == -1) {
		xasprintf(cause, "socket: %s", strerror(errno));
		return (-1);
	}
	if (connect(fd, (struct sockaddr *)&sa, sizeof sa) != 0) {
		xasprintf(cause, "%s: %s", path, strerror(errno));
		close(fd);
		if (errno == ECONNREFUSED)
			unlink(path);
		return (-1);
	}
	if (holder_recv(fd, &msg, &passfd, HOLDER_TIMEOUT) != 0 ||
	    msg.type != HOLDER_HELLO || passfd == -1) {
		xasprintf(cause, "%s: bad hello", path);
		close(fd);
		return (-1);
	}

	s = strrchr(path, '/');
	hpid = (s != NULL && s[1] == 'h') ? (pid_t)strtol(s + 2, NULL, 10) : -1;
	holder_attach(wp, hpid, path, fd);

	wp->fd = passfd;
	wp->pid = msg.pid;
	strlcpy(wp->tty, msg.tty, sizeof wp->tty);
	if (msg.exited) {
		wp->status = msg.status;
		wp->flags |= (PANE_STATUSREADY|PANE_EXITED);
	}
	log_debug("%%%u adopted holder %s (program %ld%s)", wp->id, path,
	    (long)msg.pid, msg.exited ? ", exited" : "");
	return (0);
}
