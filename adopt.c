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
#ifdef __linux__
#include <sys/syscall.h>
#endif

#include <dirent.h>
#include <errno.h>
#include <grp.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "tmux.h"

/*
 * Adopt a running stock tmux server.
 *
 * "tmux -S socket adopt-server" turns the stock server on that socket into a
 * resumable one without restarting any pane's program. It runs outside any
 * server, as a client of the stock server:
 *
 * 1. Read the stock server's sessions, windows and panes.
 * 2. Take a copy of each pane's pty master from the stock server with
 *    pidfd_getfd(2). That needs ptrace access to the server; if the kernel
 *    refuses (Yama ptrace_scope 1 is the usual reason), a small helper is
 *    run as root with sudo (or -s) to take them and pass them back.
 * 3. Start a holder for each pane, holding its master and watching its
 *    program with a pidfd.
 * 4. Save options, hooks, environments and paste buffers, then detach
 *    every client. Normal clients run a loop that reattaches them when the
 *    new server is ready.
 * 5. Make the server stop reading the panes (a control client turns every
 *    pane off; tmux 3.4 and later then stops reading them), capture every
 *    pane's history and screen, and kill the server. Output written after
 *    that waits in the pty for the new server, so nothing is lost. Before
 *    3.4 there is no way to stop the reading, so output written while the
 *    panes are captured may be lost ("lossy").
 * 6. Write the fork's saved state from what was captured and start a fork
 *    server on the socket. It restores everything and adopts the holders,
 *    as after a crash.
 *
 * With -n, nothing is changed: it only prints whether the server can be
 * adopted.
 *
 * Commands go to the stock server through its own binary, /proc/PID/exe:
 * clients from 3.8 can't attach to servers before 3.6, and the binary may
 * have been replaced by an upgrade.
 *
 * Output: one line on stdout, "ok SESSIONS PANES direct|helper exact|lossy"
 * or "error CODE MESSAGE". While clients are moved, SOCKET.d/adopting
 * exists. Progress goes to stderr. Exit status 0 is success, 1
 * a failure with the stock server untouched and running, 2 a failure after
 * the stock server was stopped (the panes are held; starting a server on the
 * socket restores them).
 */

#define ADOPT_MAGIC 0x746d7867	/* "tmxg" */

struct adopt_pane {
	u_int		 id;
	u_int		 wid;
	int		 active;
	pid_t		 pid;
	u_int		 ptn;
	int		 dead;
	int		 dead_status;
	char		*cwd;
	char		*title;

	int		 mfd;
	int		 pidfd;
	pid_t		 hpid;
	char		*hpath;

	char		*journal;	/* bytes to replay */
	size_t		 journallen;
};

struct adopt_window {
	u_int		 id;
	char		*name;
	u_int		 sx;
	u_int		 sy;
	int		 zoomed;
	char		*layout;
	int		 active;	/* pane id, or -1 */
};

struct adopt_link {
	u_int		 sid;
	int		 idx;
	u_int		 wid;
};

struct adopt_session {
	u_int		 id;
	char		*name;
	char		*cwd;
	long long	 created;
	char		*group;
	char		*stack;
};

static struct adopt_session	*adopt_sessions;
static u_int			 adopt_nsessions;
static struct adopt_window	*adopt_windows;
static u_int			 adopt_nwindows;
static struct adopt_link	*adopt_links;
static u_int			 adopt_nlinks;
static struct adopt_pane	*adopt_panes;
static u_int			 adopt_npanes;

static char	 adopt_bin[PATH_MAX];
static char	 adopt_client[64];	/* stock server's binary, or empty */
static char	 adopt_sep[32];
static char	 adopt_mark[32];
static pid_t	 adopt_server;
static int	 adopt_dry_run;
static int	 adopt_exact = 1;	/* server can stop reading panes */
static char	*adopt_marker;
static struct resume_buf adopt_bufs;	/* paste buffers as state lines */

static void	 adopt_add(char ***, u_int *, const char *, ...);
static void	 adopt_free_args(char **, u_int);
static char	*adopt_section(char *, size_t, const char *, size_t *);

/* Print the result line and return the exit status. */
static int printflike(3, 4)
adopt_result(int status, const char *code, const char *fmt, ...)
{
	va_list	 ap;
	char	*msg;

	va_start(ap, fmt);
	xvasprintf(&msg, fmt, ap);
	va_end(ap);
	if (status == 0)
		printf("ok %s\n", msg);
	else {
		printf("error %s %s\n", code, msg);
		fprintf(stderr, "adopt-server: %s\n", msg);
	}
	fflush(stdout);
	free(msg);
	return (status);
}

static void printflike(1, 2)
adopt_log(const char *fmt, ...)
{
	va_list	ap;

	va_start(ap, fmt);
	fprintf(stderr, "adopt-server: ");
	vfprintf(stderr, fmt, ap);
	fprintf(stderr, "\n");
	va_end(ap);
}

/* Run one tmux client against the socket, collecting stdout. */
static int
adopt_tmux_one(char **args, u_int nargs, char **out, size_t *outlen,
    char **env)
{
	const char	**argv;
	int		  pfd[2], status, devnull;
	pid_t		  pid;
	u_int		  i, n = 0;
	char		  buf[65536];
	ssize_t		  r;
	struct resume_buf rb = { 0 };

	argv = xcalloc(nargs + 6, sizeof *argv);
	argv[n++] = "tmux";
	argv[n++] = "-S";
	argv[n++] = socket_path;
	for (i = 0; i < nargs; i++)
		argv[n++] = args[i];
	argv[n] = NULL;

	if (pipe(pfd) != 0)
		fatal("pipe");
	switch (pid = fork()) {
	case -1:
		fatal("fork");
	case 0:
		close(pfd[0]);
		dup2(pfd[1], STDOUT_FILENO);
		if (pfd[1] != STDOUT_FILENO)
			close(pfd[1]);
		if ((devnull = open("/dev/null", O_RDWR)) != -1) {
			dup2(devnull, STDIN_FILENO);
			dup2(devnull, STDERR_FILENO);
		}
		if (env != NULL)
			execve(adopt_bin, (char **)argv, env);
		else if (*adopt_client != '\0')
			execv(adopt_client, (char **)argv);
		else
			execv(adopt_bin, (char **)argv);
		_exit(127);
	}
	free(argv);
	close(pfd[1]);
	for (;;) {
		r = read(pfd[0], buf, sizeof buf);
		if (r == -1 && errno == EINTR)
			continue;
		if (r <= 0)
			break;
		if (out != NULL)
			resume_buf_add(&rb, buf, r);
	}
	close(pfd[0]);
	while (waitpid(pid, &status, 0) == -1 && errno == EINTR)
		/* nothing */;
	if (out != NULL) {
		if (rb.data == NULL)
			rb.data = xstrdup("");
		*out = rb.data;
		if (outlen != NULL)
			*outlen = rb.size;
	}
	if (!WIFEXITED(status))
		return (-1);
	return (WEXITSTATUS(status));
}

/*
 * Run tmux commands against the socket, collecting stdout. A client sends
 * its whole command line in one message of at most MAX_IMSGSIZE bytes, so
 * long command lists are split at their ";" separators and run in batches.
 * The output is joined in order. Returns the first nonzero status.
 */
#define ADOPT_BATCH_SIZE 12288
static int
adopt_tmux(char **args, u_int nargs, char **out, size_t *outlen, char **env)
{
	struct resume_buf	 rb = { 0 };
	char			*o;
	size_t			 olen, size, cmdsize;
	u_int			 start, end, next, i;
	int			 r, status = 0;

	size = 0;
	for (i = 0; i < nargs; i++)
		size += strlen(args[i]) + 1;
	if (size <= ADOPT_BATCH_SIZE)
		return (adopt_tmux_one(args, nargs, out, outlen, env));

	for (start = 0; start < nargs; start = next) {
		size = 0;
		end = start;
		while (end < nargs) {
			/* The next whole command, without its ";". */
			cmdsize = 0;
			for (i = end; i < nargs && strcmp(args[i], ";") != 0;
			    i++)
				cmdsize += strlen(args[i]) + 1;
			if (end != start && size + cmdsize > ADOPT_BATCH_SIZE)
				break;
			size += cmdsize + 2;
			end = i;
			if (end < nargs)
				end++;	/* past the ";" */
		}
		next = end;
		if (end > start && strcmp(args[end - 1], ";") == 0)
			end--;
		r = adopt_tmux_one(args + start, end - start,
		    out != NULL ? &o : NULL, &olen, env);
		if (out != NULL) {
			resume_buf_add(&rb, o, olen);
			free(o);
		}
		if (r != 0 && status == 0)
			status = r;
	}
	if (out != NULL) {
		if (rb.data == NULL)
			rb.data = xstrdup("");
		*out = rb.data;
		if (outlen != NULL)
			*outlen = rb.size;
	}
	return (status);
}

/* Run one command given as a NULL-terminated list. */
static int
adopt_tmux1(char **out, const char *first, ...)
{
	va_list		 ap;
	char		*args[32];
	const char	*s;
	u_int		 n = 0;

	args[n++] = (char *)first;
	va_start(ap, first);
	while ((s = va_arg(ap, const char *)) != NULL && n < nitems(args))
		args[n++] = (char *)s;
	va_end(ap);
	return (adopt_tmux(args, n, out, NULL, NULL));
}

/* Split a buffer into lines in place. */
static char **
adopt_lines(char *data, u_int *n)
{
	char	**lines = NULL, *next;

	*n = 0;
	while (data != NULL && *data != '\0') {
		if ((next = strchr(data, '\n')) != NULL)
			*next++ = '\0';
		lines = xreallocarray(lines, *n + 1, sizeof *lines);
		lines[(*n)++] = data;
		data = next;
	}
	return (lines);
}

/* Split a line into fields on the separator, in place. */
static u_int
adopt_fields(char *line, char **f, u_int max)
{
	size_t	 seplen = strlen(adopt_sep);
	char	*cp;
	u_int	 n = 0;

	while (n < max) {
		f[n++] = line;
		if ((cp = strstr(line, adopt_sep)) == NULL)
			break;
		*cp = '\0';
		line = cp + seplen;
	}
	return (n);
}

/* Join format fields with the separator. */
static char *
adopt_format(const char **names)
{
	struct resume_buf	rb = { 0 };
	u_int			i;

	for (i = 0; names[i] != NULL; i++) {
		if (i != 0)
			resume_buf_str(&rb, adopt_sep);
		resume_buf_printf(&rb, "#{%s}", names[i]);
	}
	return (rb.data);
}

static struct adopt_pane *
adopt_find_pane(u_int id)
{
	u_int	i;

	for (i = 0; i < adopt_npanes; i++) {
		if (adopt_panes[i].id == id)
			return (&adopt_panes[i]);
	}
	return (NULL);
}

/* Parent pid of a process, or -1. */
static pid_t
adopt_ppid(pid_t pid)
{
	char	 path[64], buf[1024], *cp;
	int	 fd;
	ssize_t	 n;
	long	 ppid;

	xsnprintf(path, sizeof path, "/proc/%ld/stat", (long)pid);
	if ((fd = open(path, O_RDONLY)) == -1)
		return (-1);
	n = read(fd, buf, sizeof buf - 1);
	close(fd);
	if (n <= 0)
		return (-1);
	buf[n] = '\0';
	if ((cp = strrchr(buf, ')')) == NULL)
		return (-1);
	if (sscanf(cp + 1, " %*c %ld", &ppid) != 1)
		return (-1);
	return ((pid_t)ppid);
}

#ifdef __linux__
static int
adopt_pidfd_open(pid_t pid)
{
#ifdef SYS_pidfd_open
	return (syscall(SYS_pidfd_open, pid, 0));
#else
	errno = ENOSYS;
	return (-1);
#endif
}

static int
adopt_pidfd_getfd(int pidfd, int fd)
{
#ifdef SYS_pidfd_getfd
	return (syscall(SYS_pidfd_getfd, pidfd, fd, 0));
#else
	errno = ENOSYS;
	return (-1);
#endif
}

/*
 * Copy every pty master the server holds. Calls cb with each one and its
 * pty number. Returns 0, or -1 with errno set.
 */
static int
adopt_grab(pid_t server, void (*cb)(void *, int, u_int), void *arg)
{
	DIR		*d;
	struct dirent	*de;
	char		 path[64], link[PATH_MAX];
	int		 pidfd, fd, saved;
	u_int		 ptn;
	ssize_t		 n;
	long		 nfd;

	if ((pidfd = adopt_pidfd_open(server)) == -1)
		return (-1);
	xsnprintf(path, sizeof path, "/proc/%ld/fd", (long)server);
	if ((d = opendir(path)) == NULL) {
		saved = errno;
		close(pidfd);
		errno = saved;
		return (-1);
	}
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.')
			continue;
		nfd = strtol(de->d_name, NULL, 10);
		xsnprintf(path, sizeof path, "/proc/%ld/fd/%ld", (long)server,
		    nfd);
		if ((n = readlink(path, link, sizeof link - 1)) <= 0)
			continue;
		link[n] = '\0';
		if (strcmp(link, "/dev/ptmx") != 0 &&
		    strcmp(link, "/dev/pts/ptmx") != 0)
			continue;
		if ((fd = adopt_pidfd_getfd(pidfd, nfd)) == -1) {
			saved = errno;
			closedir(d);
			close(pidfd);
			errno = saved;
			return (-1);
		}
		if (ioctl(fd, TIOCGPTN, &ptn) != 0) {
			close(fd);
			continue;
		}
		cb(arg, fd, ptn);
	}
	closedir(d);
	close(pidfd);
	return (0);
}
#endif

/* Store a master against the pane using its pty. */
static void
adopt_grab_store(__unused void *arg, int fd, u_int ptn)
{
	u_int	i;

	for (i = 0; i < adopt_npanes; i++) {
		if (!adopt_panes[i].dead && adopt_panes[i].ptn == ptn &&
		    adopt_panes[i].mfd == -1) {
			fcntl(fd, F_SETFD, FD_CLOEXEC);
			adopt_panes[i].mfd = fd;
			return;
		}
	}
	close(fd);
}

/* Message from the root helper. */
struct adopt_grab_msg {
	uint32_t	magic;
	int32_t		ptn;	/* -1 at the end */
	int32_t		error;
};

/* Send one master to the importer. */
static void
adopt_grab_send(void *arg, int fd, u_int ptn)
{
	struct adopt_grab_msg	 msg = { ADOPT_MAGIC, (int32_t)ptn, 0 };
	struct msghdr		 mh;
	struct iovec		 iov;
	struct cmsghdr		*cmsg;
	union {
		struct cmsghdr	hdr;
		char		buf[CMSG_SPACE(sizeof(int))];
	} cm;
	int			 sfd = *(int *)arg;

	memset(&mh, 0, sizeof mh);
	iov.iov_base = &msg;
	iov.iov_len = sizeof msg;
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	memset(&cm, 0, sizeof cm);
	mh.msg_control = cm.buf;
	mh.msg_controllen = sizeof cm.buf;
	cmsg = CMSG_FIRSTHDR(&mh);
	cmsg->cmsg_level = SOL_SOCKET;
	cmsg->cmsg_type = SCM_RIGHTS;
	cmsg->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(cmsg), &fd, sizeof fd);
	while (sendmsg(sfd, &mh, 0) == -1 && errno == EINTR)
		/* nothing */;
	close(fd);
}

/* Masters collected by the root helper. */
struct adopt_grablist {
	int	*fds;
	u_int	*ptns;
	u_int	 n;
};

static void
adopt_grab_collect(void *arg, int fd, u_int ptn)
{
	struct adopt_grablist	*gl = arg;

	gl->fds = xreallocarray(gl->fds, gl->n + 1, sizeof *gl->fds);
	gl->ptns = xreallocarray(gl->ptns, gl->n + 1, sizeof *gl->ptns);
	gl->fds[gl->n] = fd;
	gl->ptns[gl->n++] = ptn;
}

/*
 * Root helper: tmux --adopt-grab SERVER-PID UID SOCKET. Takes the server's
 * pty masters, drops to the user and sends them to the importer listening
 * on SOCKET. Does nothing else.
 */
__dead void
adopt_grab_main(int argc, char **argv)
{
#ifdef __linux__
	struct adopt_grab_msg	 end = { ADOPT_MAGIC, -1, 0 };
	struct adopt_grablist	 gl = { NULL, NULL, 0 };
	struct sockaddr_un	 sa;
	struct stat		 sb, ssb;
	char			 path[64];
	pid_t			 server;
	uid_t			 uid;
	int			 sfd;
	u_int			 i;

	if (argc != 5)
		errx(1, "usage: %s SERVER-PID UID SOCKET", ADOPT_GRAB_ARGV1);
	server = (pid_t)strtol(argv[2], NULL, 10);
	uid = (uid_t)strtoul(argv[3], NULL, 10);
	if (server <= 1)
		errx(1, "bad pid");

	/* Only for the user's own server and socket. */
	xsnprintf(path, sizeof path, "/proc/%ld", (long)server);
	if (stat(path, &sb) != 0 || sb.st_uid != uid)
		errx(1, "process %ld does not belong to uid %lu", (long)server,
		    (u_long)uid);
	if (lstat(argv[4], &ssb) != 0 || !S_ISSOCK(ssb.st_mode) ||
	    ssb.st_uid != uid)
		errx(1, "%s is not a socket owned by uid %lu", argv[4],
		    (u_long)uid);

	if (adopt_grab(server, adopt_grab_collect, &gl) != 0)
		err(1, "can't take the ptys of process %ld", (long)server);

	/* Drop to the user before talking to the importer. */
	if (getuid() == 0 && setgroups(0, NULL) != 0)
		err(1, "setgroups");
	if (setresgid(sb.st_gid, sb.st_gid, sb.st_gid) != 0 ||
	    setresuid(uid, uid, uid) != 0)
		err(1, "can't drop privileges");

	if ((sfd = socket(AF_UNIX, SOCK_STREAM, 0)) == -1)
		err(1, "socket");
	memset(&sa, 0, sizeof sa);
	sa.sun_family = AF_UNIX;
	if (strlcpy(sa.sun_path, argv[4], sizeof sa.sun_path) >=
	    sizeof sa.sun_path)
		errx(1, "socket path too long");
	if (connect(sfd, (struct sockaddr *)&sa, sizeof sa) != 0)
		err(1, "connect %s", argv[4]);
	for (i = 0; i < gl.n; i++)
		adopt_grab_send(&sfd, gl.fds[i], gl.ptns[i]);
	if (write(sfd, &end, sizeof end) != sizeof end)
		err(1, "write");
	close(sfd);
	exit(0);
#else
	(void)argc;
	(void)argv;
	errx(1, "not supported on this platform");
#endif
}

#ifdef __linux__
/* Receive masters from the root helper on a listening socket. */
static int
adopt_receive(int cfd)
{
	struct adopt_grab_msg	 msg;
	struct msghdr		 mh;
	struct iovec		 iov;
	struct cmsghdr		*cmsg;
	union {
		struct cmsghdr	hdr;
		char		buf[CMSG_SPACE(sizeof(int))];
	} cm;
	ssize_t			 n;
	int			 fd;

	for (;;) {
		memset(&mh, 0, sizeof mh);
		iov.iov_base = &msg;
		iov.iov_len = sizeof msg;
		mh.msg_iov = &iov;
		mh.msg_iovlen = 1;
		mh.msg_control = cm.buf;
		mh.msg_controllen = sizeof cm.buf;
		n = recvmsg(cfd, &mh, MSG_CMSG_CLOEXEC|MSG_WAITALL);
		if (n == -1 && errno == EINTR)
			continue;
		if (n != sizeof msg || msg.magic != ADOPT_MAGIC)
			return (-1);
		if (msg.ptn == -1)
			return (0);
		fd = -1;
		for (cmsg = CMSG_FIRSTHDR(&mh); cmsg != NULL;
		    cmsg = CMSG_NXTHDR(&mh, cmsg)) {
			if (cmsg->cmsg_level == SOL_SOCKET &&
			    cmsg->cmsg_type == SCM_RIGHTS)
				memcpy(&fd, CMSG_DATA(cmsg), sizeof fd);
		}
		if (fd != -1)
			adopt_grab_store(NULL, fd, msg.ptn);
	}
}

/* Run the privileged helper to take the masters. */
static int
adopt_helper(const char *command, char **cause)
{
	struct sockaddr_un	 sa;
	struct pollfd		 pfd;
	const char		*tmpdir;
	char			*dir, *path, *copy, *word, *next;
	char			 pidstr[32], uidstr[32];
	const char		**argv = NULL;
	u_int			 n = 0;
	int			 lfd, cfd = -1, status, ok = -1;
	pid_t			 pid;

	if ((tmpdir = getenv("TMPDIR")) == NULL || *tmpdir == '\0')
		tmpdir = _PATH_TMP;
	xasprintf(&dir, "%s/tmux-adopt-XXXXXX", tmpdir);
	if (mkdtemp(dir) == NULL) {
		xasprintf(cause, "mkdtemp: %s", strerror(errno));
		free(dir);
		return (-1);
	}
	xasprintf(&path, "%s/s", dir);
	memset(&sa, 0, sizeof sa);
	sa.sun_family = AF_UNIX;
	strlcpy(sa.sun_path, path, sizeof sa.sun_path);
	if ((lfd = socket(AF_UNIX, SOCK_STREAM, 0)) == -1 ||
	    bind(lfd, (struct sockaddr *)&sa, sizeof sa) != 0 ||
	    listen(lfd, 1) != 0) {
		xasprintf(cause, "%s: %s", path, strerror(errno));
		goto out;
	}

	xsnprintf(pidstr, sizeof pidstr, "%ld", (long)adopt_server);
	xsnprintf(uidstr, sizeof uidstr, "%lu", (u_long)getuid());
	copy = xstrdup(command);
	for (word = copy; word != NULL; word = next) {
		next = strchr(word, ' ');
		if (next != NULL)
			*next++ = '\0';
		if (*word == '\0')
			continue;
		argv = xreallocarray(argv, n + 1, sizeof *argv);
		argv[n++] = word;
	}
	argv = xreallocarray(argv, n + 6, sizeof *argv);
	argv[n++] = adopt_bin;
	argv[n++] = ADOPT_GRAB_ARGV1;
	argv[n++] = pidstr;
	argv[n++] = uidstr;
	argv[n++] = path;
	argv[n] = NULL;

	adopt_log("running %s to take the pane ptys from the server", argv[0]);
	switch (pid = fork()) {
	case -1:
		fatal("fork");
	case 0:
		/* Keep stdout for the result line. */
		dup2(STDERR_FILENO, STDOUT_FILENO);
		execvp(argv[0], (char **)argv);
		fprintf(stderr, "adopt-server: %s: %s\n", argv[0],
		    strerror(errno));
		_exit(127);
	}

	/* Wait for the helper to connect, or to give up. */
	pfd.fd = lfd;
	pfd.events = POLLIN;
	for (;;) {
		if (poll(&pfd, 1, 200) > 0) {
			cfd = accept4(lfd, NULL, NULL, SOCK_CLOEXEC);
			if (cfd != -1)
				break;
		}
		if (waitpid(pid, &status, WNOHANG) == pid) {
			pid = -1;
			break;
		}
	}
	if (cfd != -1) {
		ok = adopt_receive(cfd);
		close(cfd);
	}
	if (pid != -1)
		waitpid(pid, &status, 0);
	if (ok != 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		xasprintf(cause, "%s %s failed", argv[0], ADOPT_GRAB_ARGV1);
		ok = -1;
	}
	free(argv);
	free(copy);

out:
	if (lfd != -1)
		close(lfd);
	unlink(path);
	rmdir(dir);
	free(path);
	free(dir);
	return (ok);
}

/* Whether a command can be found in PATH. */
static int
adopt_in_path(const char *command)
{
	char	*copy, *word, *path, *dir, *next, *try;
	int	 found = 0;

	copy = xstrdup(command);
	word = copy + strspn(copy, " ");
	word[strcspn(word, " ")] = '\0';
	if (strchr(word, '/') != NULL) {
		found = (access(word, X_OK) == 0);
		free(copy);
		return (found);
	}
	if ((path = getenv("PATH")) == NULL)
		path = (char *)"/usr/bin:/bin";
	path = xstrdup(path);
	for (dir = path; dir != NULL && !found; dir = next) {
		if ((next = strchr(dir, ':')) != NULL)
			*next++ = '\0';
		xasprintf(&try, "%s/%s", *dir == '\0' ? "." : dir, word);
		found = (access(try, X_OK) == 0);
		free(try);
	}
	free(path);
	free(copy);
	return (found);
}
#endif

/* Read the stock server's sessions, windows and panes. */
static int
adopt_read_structure(char **cause)
{
	static const char *sfmt[] = { "session_id", "session_name",
	    "session_path", "session_created", "session_grouped",
	    "session_group", "session_stack", NULL };
	static const char *wfmt[] = { "session_id", "window_index",
	    "window_id", "window_name", "window_width", "window_height",
	    "window_zoomed_flag", "window_layout", NULL };
	static const char *pfmt[] = { "window_id", "pane_id", "pane_active",
	    "pane_pid", "pane_tty", "pane_dead", "pane_dead_status",
	    "pane_start_path", "pane_current_path", "pane_title", NULL };
	char			*fmt, *out, **lines, *f[16];
	u_int			 n, i, j, nf;
	struct adopt_session	*as;
	struct adopt_window	*aw;
	struct adopt_pane	*ap;
	struct adopt_link	*al;

	fmt = adopt_format(sfmt);
	if (adopt_tmux1(&out, "list-sessions", "-F", fmt, NULL) != 0) {
		free(fmt);
		free(out);
		xasprintf(cause, "list-sessions failed");
		return (-1);
	}
	free(fmt);
	lines = adopt_lines(out, &n);
	for (i = 0; i < n; i++) {
		if (adopt_fields(lines[i], f, nitems(f)) < 7 || *f[0] != '$')
			continue;
		adopt_sessions = xreallocarray(adopt_sessions,
		    adopt_nsessions + 1, sizeof *adopt_sessions);
		as = &adopt_sessions[adopt_nsessions++];
		as->id = strtoul(f[0] + 1, NULL, 10);
		as->name = xstrdup(f[1]);
		as->cwd = xstrdup(f[2]);
		as->created = strtoll(f[3], NULL, 10);
		as->group = (strcmp(f[4], "1") == 0) ? xstrdup(f[5]) : NULL;
		as->stack = xstrdup(f[6]);
	}
	free(lines);
	free(out);

	fmt = adopt_format(wfmt);
	if (adopt_tmux1(&out, "list-windows", "-a", "-F", fmt, NULL) != 0) {
		free(fmt);
		free(out);
		xasprintf(cause, "list-windows failed");
		return (-1);
	}
	free(fmt);
	lines = adopt_lines(out, &n);
	for (i = 0; i < n; i++) {
		if (adopt_fields(lines[i], f, nitems(f)) < 8 || *f[0] != '$' ||
		    *f[2] != '@')
			continue;
		adopt_links = xreallocarray(adopt_links, adopt_nlinks + 1,
		    sizeof *adopt_links);
		al = &adopt_links[adopt_nlinks++];
		al->sid = strtoul(f[0] + 1, NULL, 10);
		al->idx = atoi(f[1]);
		al->wid = strtoul(f[2] + 1, NULL, 10);
		for (j = 0; j < adopt_nwindows; j++) {
			if (adopt_windows[j].id == al->wid)
				break;
		}
		if (j != adopt_nwindows)
			continue;
		adopt_windows = xreallocarray(adopt_windows, adopt_nwindows + 1,
		    sizeof *adopt_windows);
		aw = &adopt_windows[adopt_nwindows++];
		aw->id = al->wid;
		aw->name = xstrdup(f[3]);
		aw->sx = strtoul(f[4], NULL, 10);
		aw->sy = strtoul(f[5], NULL, 10);
		aw->zoomed = atoi(f[6]);
		aw->layout = xstrdup(f[7]);
		aw->active = -1;
	}
	free(lines);
	free(out);

	fmt = adopt_format(pfmt);
	if (adopt_tmux1(&out, "list-panes", "-a", "-F", fmt, NULL) != 0) {
		free(fmt);
		free(out);
		xasprintf(cause, "list-panes failed");
		return (-1);
	}
	free(fmt);
	lines = adopt_lines(out, &n);
	for (i = 0; i < n; i++) {
		nf = adopt_fields(lines[i], f, nitems(f));
		if (nf < 10 || *f[0] != '@' || *f[1] != '%')
			continue;
		if (adopt_find_pane(strtoul(f[1] + 1, NULL, 10)) != NULL)
			continue;	/* linked window, already seen */
		adopt_panes = xreallocarray(adopt_panes, adopt_npanes + 1,
		    sizeof *adopt_panes);
		ap = &adopt_panes[adopt_npanes++];
		memset(ap, 0, sizeof *ap);
		ap->wid = strtoul(f[0] + 1, NULL, 10);
		ap->id = strtoul(f[1] + 1, NULL, 10);
		ap->active = atoi(f[2]);
		ap->pid = (pid_t)strtol(f[3], NULL, 10);
		ap->ptn = UINT_MAX;
		if (strncmp(f[4], "/dev/pts/", 9) == 0)
			ap->ptn = strtoul(f[4] + 9, NULL, 10);
		ap->dead = atoi(f[5]);
		ap->dead_status = atoi(f[6]);
		ap->cwd = xstrdup(*f[7] != '\0' ? f[7] : f[8]);
		ap->title = xstrdup(f[9]);
		ap->mfd = ap->pidfd = -1;
		ap->hpid = -1;
		if (ap->active) {
			for (j = 0; j < adopt_nwindows; j++) {
				if (adopt_windows[j].id == ap->wid)
					adopt_windows[j].active = ap->id;
			}
		}
	}
	free(lines);
	free(out);

	if (adopt_nsessions == 0) {
		xasprintf(cause, "the server has no sessions");
		return (-1);
	}
	return (0);
}

/* Quote a value for the tmux command parser. */
static void
adopt_quote(struct resume_buf *rb, const char *s)
{
	resume_buf_str(rb, " \"");
	for (; *s != '\0'; s++) {
		switch (*s) {
		case '"':
		case '\\':
		case '$':
			resume_buf_add(rb, "\\", 1);
			resume_buf_add(rb, s, 1);
			break;
		case '\n':
			resume_buf_str(rb, "\\n");
			break;
		default:
			resume_buf_add(rb, s, 1);
			break;
		}
	}
	resume_buf_str(rb, "\"");
}

/*
 * Check an option value against this tmux's option table, because a stock
 * server may hold values this version rejects. "none" is how older versions
 * show an unset colour; the same unset is "" in options that are now
 * strings, such as cursor-colour. Other values this version rejects are left
 * out, with one warning for each option and value. Returns 0 to leave the
 * option out.
 */
static int
adopt_option_value(const char *name, char **value)
{
	static char	**warned;
	static u_int	  nwarned;
	char		 *cause = NULL, *cause2 = NULL, *key;
	u_int		  i;

	if (options_check_value(name, *value, &cause) != -1)
		return (1);
	if (strcmp(*value, "none") == 0 &&
	    options_check_value(name, "", &cause2) == 0) {
		free(cause);
		free(*value);
		*value = xstrdup("");
		return (1);
	}
	free(cause2);

	xasprintf(&key, "%s=%s", name, *value);
	for (i = 0; i < nwarned; i++) {
		if (strcmp(warned[i], key) == 0)
			break;
	}
	if (i == nwarned) {
		adopt_log("not carrying over option %s: %s", name, cause);
		warned = xreallocarray(warned, nwarned + 1, sizeof *warned);
		warned[nwarned++] = key;
	} else
		free(key);
	free(cause);
	return (0);
}

/*
 * Turn a scope's options into set-option commands. show-options lists the
 * names; each value is then read raw with show-options -v and quoted here,
 * because how show-options quotes values differs between versions.
 */
static void
adopt_options(struct resume_buf *rb, const char *flags, const char *target)
{
	char		*out, **lines, *cp, setflags[16], mark[64], tag[32];
	char		**args = NULL, **names = NULL, *values, *value;
	const char	*f;
	u_int		 n, i, j = 0, nargs = 0, nnames = 0;
	size_t		 vlen, len;

	/* The same flags without -H for set-option. */
	setflags[j++] = '-';
	for (f = flags + 1; *f != '\0' && j < sizeof setflags - 2; f++) {
		if (*f != 'H')
			setflags[j++] = *f;
	}
	setflags[j++] = 'v';
	setflags[j] = '\0';

	if (target != NULL) {
		if (adopt_tmux1(&out, "show-options", flags, "-t", target,
		    NULL) != 0) {
			free(out);
			return;
		}
	} else if (adopt_tmux1(&out, "show-options", flags, NULL) != 0) {
		free(out);
		return;
	}
	lines = adopt_lines(out, &n);
	for (i = 0; i < n; i++) {
		if ((cp = strchr(lines[i], ' ')) == NULL)
			continue;	/* empty array */
		*cp = '\0';
		names = xreallocarray(names, nnames + 1, sizeof *names);
		names[nnames] = lines[i];
		xsnprintf(mark, sizeof mark, "%s O%u", adopt_mark, nnames);
		adopt_add(&args, &nargs, "display-message", "-p", mark, NULL);
		if (target != NULL)
			adopt_add(&args, &nargs, "show-options", setflags, "-t",
			    target, lines[i], NULL);
		else
			adopt_add(&args, &nargs, "show-options", setflags,
			    lines[i], NULL);
		nnames++;
	}
	if (nnames == 0 ||
	    adopt_tmux(args, nargs, &values, &vlen, NULL) != 0) {
		if (nnames != 0)
			free(values);
		goto out;
	}

	setflags[strlen(setflags) - 1] = '\0';	/* drop the v */
	for (i = 0; i < nnames; i++) {
		xsnprintf(tag, sizeof tag, "O%u", i);
		if ((cp = adopt_section(values, vlen, tag, &len)) == NULL)
			continue;
		if (len != 0 && cp[len - 1] == '\n')
			len--;
		value = xstrndup(cp, len);
		if (!adopt_option_value(names[i], &value)) {
			free(value);
			continue;
		}
		resume_buf_printf(rb, "set-option -q%s", setflags + 1);
		if (target != NULL)
			resume_buf_printf(rb, " -t '%s'", target);
		resume_buf_printf(rb, " %s", names[i]);
		adopt_quote(rb, value);
		resume_buf_str(rb, "\n");
		free(value);
	}
	free(values);

out:
	adopt_free_args(args, nargs);
	free(names);
	free(lines);
	free(out);
}

/* Turn show-environment output into set-environment commands. */
static void
adopt_environ(struct resume_buf *rb, const char *flags, const char *target,
    const char *hflag)
{
	char	*out, **lines, *cp;
	u_int	 n, i;
	int	 r;

	if (target != NULL)
		r = adopt_tmux1(&out, "show-environment", flags, "-t", target,
		    NULL);
	else
		r = adopt_tmux1(&out, "show-environment", flags, NULL);
	if (r != 0) {
		free(out);
		return;
	}
	lines = adopt_lines(out, &n);
	for (i = 0; i < n; i++) {
		if (*lines[i] != '-' && strchr(lines[i], '=') == NULL)
			continue;
		resume_buf_printf(rb, "set-environment%s", hflag);
		if (target != NULL)
			resume_buf_printf(rb, " -t '%s'", target);
		else
			resume_buf_str(rb, " -g");
		if (*lines[i] == '-') {
			resume_buf_str(rb, " -r");
			adopt_quote(rb, lines[i] + 1);
		} else {
			cp = strchr(lines[i], '=');
			*cp++ = '\0';
			adopt_quote(rb, lines[i]);
			adopt_quote(rb, cp);
		}
		resume_buf_str(rb, "\n");
	}
	free(lines);
	free(out);
}

/* Commands restoring options, hooks and environments. */
static char *
adopt_import_conf(size_t *size)
{
	struct resume_buf	 rb = { 0 };
	char			 target[32];
	u_int			 i;

	resume_buf_str(&rb, "# Adopted from a stock tmux server.\n");
	adopt_options(&rb, "-s", NULL);
	adopt_options(&rb, "-gH", NULL);
	adopt_options(&rb, "-gwH", NULL);
	adopt_environ(&rb, "-g", NULL, "");
	adopt_environ(&rb, "-gh", NULL, " -h");
	for (i = 0; i < adopt_nsessions; i++) {
		xsnprintf(target, sizeof target, "$%u", adopt_sessions[i].id);
		adopt_options(&rb, "-H", target);
		adopt_environ(&rb, "", target, "");
		adopt_environ(&rb, "-h", target, " -h");
	}
	for (i = 0; i < adopt_nwindows; i++) {
		xsnprintf(target, sizeof target, "@%u", adopt_windows[i].id);
		adopt_options(&rb, "-wH", target);
	}
	for (i = 0; i < adopt_npanes; i++) {
		xsnprintf(target, sizeof target, "%%%u", adopt_panes[i].id);
		adopt_options(&rb, "-pH", target);
	}
	*size = rb.size;
	return (rb.data);
}

/* Paste buffers as state lines, oldest first. */
static void
adopt_buffers(struct resume_buf *rb)
{
	char	*out, **lines, *data;
	size_t	 size;
	u_int	 n, i;
	char	*args[4];

	if (adopt_tmux1(&out, "list-buffers", "-F", "#{buffer_name}",
	    NULL) != 0) {
		free(out);
		return;
	}
	lines = adopt_lines(out, &n);
	for (i = n; i > 0; i--) {
		args[0] = (char *)"save-buffer";
		args[1] = (char *)"-b";
		args[2] = lines[i - 1];
		args[3] = (char *)"-";
		if (adopt_tmux(args, 4, &data, &size, NULL) == 0 && size != 0) {
			resume_buf_str(rb, "buffer");
			resume_buf_field(rb, lines[i - 1]);
			resume_buf_field_data(rb, data, size);
			resume_buf_str(rb, "\n");
		}
		free(data);
	}
	free(lines);
	free(out);
}

/* Add a command to an argument list, separated from the last with ;. */
static void
adopt_add(char ***args, u_int *n, const char *first, ...)
{
	va_list		 ap;
	const char	*s;

	if (*n != 0) {
		*args = xreallocarray(*args, *n + 1, sizeof **args);
		(*args)[(*n)++] = xstrdup(";");
	}
	va_start(ap, first);
	for (s = first; s != NULL; s = va_arg(ap, const char *)) {
		*args = xreallocarray(*args, *n + 1, sizeof **args);
		(*args)[(*n)++] = xstrdup(s);
	}
	va_end(ap);
}

static void
adopt_free_args(char **args, u_int n)
{
	u_int	i;

	for (i = 0; i < n; i++)
		free(args[i]);
	free(args);
}

/*
 * Split captured output into sections. Each section starts with a marker
 * line "<mark> TAG". Returns the section for tag, or NULL.
 */
static char *
adopt_section(char *data, size_t size, const char *tag, size_t *len)
{
	char	*want, *cp, *end, *next;
	size_t	 wlen;

	xasprintf(&want, "%s %s\n", adopt_mark, tag);
	wlen = strlen(want);
	cp = data;
	end = data + size;
	while (cp < end) {
		if ((size_t)(end - cp) >= wlen && memcmp(cp, want, wlen) == 0) {
			cp += wlen;
			next = cp;
			/* Up to the next marker. */
			for (;;) {
				if ((size_t)(end - next) >= strlen(adopt_mark) &&
				    memcmp(next, adopt_mark,
				    strlen(adopt_mark)) == 0)
					break;
				next = memchr(next, '\n', end - next);
				if (next == NULL) {
					next = end;
					break;
				}
				next++;
			}
			*len = next - cp;
			free(want);
			return (cp);
		}
		if ((cp = memchr(cp, '\n', end - cp)) == NULL)
			break;
		cp++;
	}
	free(want);
	return (NULL);
}

/* Add captured lines to a journal as output, one line per row. */
static void
adopt_replay_lines(struct resume_buf *rb, const char *data, size_t len,
    int *any)
{
	const char	*cp, *end = data + len, *nl;

	for (cp = data; cp < end; cp = nl + 1) {
		if ((nl = memchr(cp, '\n', end - cp)) == NULL)
			nl = end;
		if (*any)
			resume_buf_str(rb, "\r\n");
		resume_buf_add(rb, cp, nl - cp);
		resume_buf_str(rb, "\033[0m");
		*any = 1;
		if (nl == end)
			break;
	}
}

/* Write a file in the state directory, replacing it atomically. */
static int
adopt_write(const char *dir, const char *name, const char *data,
    size_t size)
{
	char	*path, *tmp;
	int	 fd, ok = -1;
	ssize_t	 n;

	xasprintf(&path, "%s/%s", dir, name);
	xasprintf(&tmp, "%s/%s.tmp", dir, name);
	if ((fd = open(tmp, O_WRONLY|O_CREAT|O_TRUNC, 0600)) != -1) {
		while (size > 0) {
			n = write(fd, data, size);
			if (n == -1 && errno == EINTR)
				continue;
			if (n <= 0)
				break;
			data += n;
			size -= n;
		}
		if (size == 0 && close(fd) == 0 && rename(tmp, path) == 0)
			ok = 0;
		else
			unlink(tmp);
	}
	free(tmp);
	free(path);
	return (ok);
}

/* Parse a number from a format, using def if it was empty. */
static int
adopt_flag(const char *s, int def)
{
	if (s == NULL || *s == '\0')
		return (def);
	return (atoi(s));
}

/* Build the journal that recreates a pane's history and screen. */
static void
adopt_build_journal(struct adopt_pane *ap, char *cap, size_t caplen)
{
	struct resume_buf	 rb = { 0 };
	char			 tag[32], *sect, *f[32];
	char			*line;
	const char		*tail, *vis, *alt, *cp, *nl, *end;
	size_t			 len, tlen, vlen, alen;
	u_int			 nf, row;
	int			 any = 0, alton, cx, cy, sx, sy, upper, lower;
	int			 height;

	xsnprintf(tag, sizeof tag, "S%u", ap->id);
	if ((sect = adopt_section(cap, caplen, tag, &len)) == NULL)
		return;
	line = xstrndup(sect, len);
	line[strcspn(line, "\n")] = '\0';
	nf = adopt_fields(line, f, nitems(f));
	while (nf < 19)
		f[nf++] = (char *)"";

	xsnprintf(tag, sizeof tag, "T%u", ap->id);
	tail = adopt_section(cap, caplen, tag, &tlen);
	xsnprintf(tag, sizeof tag, "V%u", ap->id);
	vis = adopt_section(cap, caplen, tag, &vlen);
	xsnprintf(tag, sizeof tag, "A%u", ap->id);
	alt = adopt_section(cap, caplen, tag, &alen);
	if (tail == NULL)
		tlen = 0;
	if (vis == NULL)
		vlen = 0;
	if (alt == NULL)
		alen = 0;

	alton = adopt_flag(f[0], 0);
	cx = adopt_flag(f[1], 0);
	cy = adopt_flag(f[2], 0);
	sx = adopt_flag(f[3], 0);
	sy = adopt_flag(f[4], 0);
	upper = adopt_flag(f[5], -1);
	lower = adopt_flag(f[6], -1);
	height = adopt_flag(f[18], 0);

	resume_buf_str(&rb, "J 0\n");

	/* History, then the main screen. */
	if (tlen != 0)
		adopt_replay_lines(&rb, tail, tlen, &any);
	if (alton) {
		adopt_replay_lines(&rb, alt == NULL ? "" : alt, alen, &any);
		resume_buf_printf(&rb, "\033[%d;%dH\033[?1049h", sy + 1,
		    sx + 1);
		/* The alternate screen, row by row. */
		end = vis + vlen;
		row = 0;
		for (cp = vis; cp != NULL && cp < end; cp = nl + 1) {
			if ((nl = memchr(cp, '\n', end - cp)) == NULL)
				nl = end;
			resume_buf_printf(&rb, "\033[%u;1H", ++row);
			resume_buf_add(&rb, cp, nl - cp);
			resume_buf_str(&rb, "\033[0m");
			if (nl == end)
				break;
		}
	} else if (vlen != 0)
		adopt_replay_lines(&rb, vis, vlen, &any);

	/* Modes. */
	resume_buf_str(&rb, "\033[0m");
	if (adopt_flag(f[8], 0))
		resume_buf_str(&rb, "\033[4h");
	if (adopt_flag(f[9], 0))
		resume_buf_str(&rb, "\033[?1h");
	if (adopt_flag(f[10], 0))
		resume_buf_str(&rb, "\033=");
	if (!adopt_flag(f[11], 1))
		resume_buf_str(&rb, "\033[?7l");
	if (adopt_flag(f[13], 0))
		resume_buf_str(&rb, "\033[?1000h");
	if (adopt_flag(f[14], 0))
		resume_buf_str(&rb, "\033[?1002h");
	if (adopt_flag(f[15], 0))
		resume_buf_str(&rb, "\033[?1003h");
	if (adopt_flag(f[16], 0))
		resume_buf_str(&rb, "\033[?1006h");
	if (adopt_flag(f[17], 0))
		resume_buf_str(&rb, "\033[?2004h");
	if (upper >= 0 && lower > upper && height > 0 &&
	    (upper != 0 || lower != height - 1))
		resume_buf_printf(&rb, "\033[%d;%dr", upper + 1, lower + 1);
	if (!adopt_flag(f[7], 1))
		resume_buf_str(&rb, "\033[?25l");
	resume_buf_printf(&rb, "\033[%d;%dH", cy + 1, cx + 1);

	free(line);
	ap->journal = rb.data;
	ap->journallen = rb.size;
}

/* Build the state file. */
static char *
adopt_build_state(size_t *size)
{
	struct resume_buf	 rb = { 0 };
	struct adopt_window	*aw;
	struct adopt_session	*as;
	struct adopt_pane	*ap;
	char			*stack, *cp, *first;
	u_int			 i, j;

	resume_buf_str(&rb, "tmux-resume 1\nids 0 0 0\n");
	for (i = 0; i < adopt_nwindows; i++) {
		aw = &adopt_windows[i];
		resume_buf_printf(&rb, "window %u", aw->id);
		resume_buf_field(&rb, aw->name);
		resume_buf_printf(&rb, " %u %u 0 0", aw->sx, aw->sy);
		resume_buf_number(&rb, aw->zoomed);
		resume_buf_number(&rb, aw->active);
		resume_buf_field(&rb, aw->layout);
		resume_buf_str(&rb, "\n");
		for (j = 0; j < adopt_npanes; j++) {
			ap = &adopt_panes[j];
			if (ap->wid != aw->id)
				continue;
			resume_buf_printf(&rb, "pane %u", ap->id);
			if (ap->dead) {
				/* Shown dead, as it was. */
				resume_buf_field(&rb, NULL);
				resume_buf_number(&rb, -1);
				resume_buf_number(&rb, 0);
				resume_buf_number(&rb,
				    (ap->dead_status & 0xff) << 8);
			} else {
				resume_buf_field(&rb, ap->hpath);
				resume_buf_number(&rb, ap->pid);
				resume_buf_number(&rb, 0);
				resume_buf_number(&rb, 0);
			}
			resume_buf_field(&rb, NULL);
			resume_buf_field(&rb, ap->cwd);
			resume_buf_field(&rb, ap->title);
			resume_buf_str(&rb, "\n");
		}
	}
	for (i = 0; i < adopt_nsessions; i++) {
		as = &adopt_sessions[i];
		stack = xstrdup(as->stack);
		cp = stack;
		first = strsep(&cp, ",");
		resume_buf_printf(&rb, "session %u", as->id);
		resume_buf_field(&rb, as->name);
		resume_buf_field(&rb, as->cwd);
		resume_buf_number(&rb, as->created);
		resume_buf_number(&rb, (first != NULL && *first != '\0') ?
		    atoi(first) : -1);
		resume_buf_str(&rb, "\n");
		if (as->group != NULL) {
			resume_buf_str(&rb, "group");
			resume_buf_field(&rb, as->group);
			resume_buf_str(&rb, "\n");
		}
		for (j = 0; j < adopt_nlinks; j++) {
			if (adopt_links[j].sid == as->id)
				resume_buf_printf(&rb, "link %d %u\n",
				    adopt_links[j].idx, adopt_links[j].wid);
		}
		resume_buf_str(&rb, "last");
		while ((first = strsep(&cp, ",")) != NULL) {
			if (*first != '\0')
				resume_buf_printf(&rb, " %d", atoi(first));
		}
		resume_buf_str(&rb, "\n");
		free(stack);
	}
	if (adopt_bufs.data != NULL)
		resume_buf_add(&rb, adopt_bufs.data, adopt_bufs.size);
	resume_buf_str(&rb, "end\n");
	*size = rb.size;
	return (rb.data);
}

/* Stop the holders started so far: nothing has been handed over yet. */
static void
adopt_stop_holders(void)
{
	struct adopt_pane	*ap;
	u_int			 i;

	for (i = 0; i < adopt_npanes; i++) {
		ap = &adopt_panes[i];
		if (ap->hpid != -1) {
			kill(ap->hpid, SIGTERM);
			waitpid(ap->hpid, NULL, 0);
			if (ap->hpath != NULL)
				unlink(ap->hpath);
			ap->hpid = -1;
		}
	}
}

/* Read a process's environment as a NULL-terminated array. */
static char **
adopt_read_environ(pid_t pid)
{
	char	 path[64], buf[65536], **env = NULL, *cp, *end;
	struct resume_buf rb = { 0 };
	int	 fd;
	ssize_t	 n;
	u_int	 count = 0;

	xsnprintf(path, sizeof path, "/proc/%ld/environ", (long)pid);
	if ((fd = open(path, O_RDONLY)) == -1)
		return (NULL);
	while ((n = read(fd, buf, sizeof buf)) > 0)
		resume_buf_add(&rb, buf, n);
	close(fd);
	if (rb.data == NULL)
		return (NULL);
	end = rb.data + rb.size;
	for (cp = rb.data; cp < end; cp += strlen(cp) + 1) {
		if (*cp == '\0' || strncmp(cp, "TMUX=", 5) == 0)
			continue;
		env = xreallocarray(env, count + 2, sizeof *env);
		env[count++] = cp;
	}
	if (env != NULL)
		env[count] = NULL;
	return (env);
}

/* Detach every client of the stock server. */
static void
adopt_detach_clients(void)
{
	static const char	*cfmt[] = { "client_name", "client_control_mode",
				    "session_id", NULL };
	char			*fmt, *out, **lines, *f[4], *cmd;
	char			*qbin, *qsock, *qmark, *qsess, *qold;
	char			 old[PATH_MAX];
	u_int			 n, i, tries;
	char			**args = NULL;
	u_int			 nargs = 0;

	fmt = adopt_format(cfmt);
	adopt_tmux1(&out, "list-clients", "-F", fmt, NULL);
	lines = adopt_lines(out, &n);
	qbin = resume_quote(adopt_bin);
	qsock = resume_quote(socket_path);
	qmark = resume_quote(adopt_marker);
	/*
	 * If adoption is abandoned, the stock server is still there and needs
	 * its own client: attach clients from 3.8 can't attach to 3.5 and
	 * earlier. Its binary may have been replaced, so use a copy of the
	 * path that only exists while it runs.
	 */
	xsnprintf(old, sizeof old, "/proc/%ld/exe", (long)adopt_server);
	qold = resume_quote(old);
	for (i = 0; i < n; i++) {
		if (adopt_fields(lines[i], f, nitems(f)) < 3)
			continue;
		if (strcmp(f[1], "1") == 0 || *f[2] != '$') {
			adopt_add(&args, &nargs, "detach-client", "-t", f[0],
			    NULL);
			continue;
		}
		/*
		 * Wait for the marker to go, then attach to the same session
		 * on whichever server is there.
		 */
		qsess = resume_quote(f[2]);
		xasprintf(&cmd, "exec /bin/sh -c 'i=0; "
		    "while [ -e \"$2\" ] && [ $i -lt 600 ]; do "
		    "sleep 0.1; i=$((i+1)); done; "
		    "[ ! -e \"${2%%/*}/state\" ] && [ -x \"$4\" ] && "
		    "exec \"$4\" -S \"$1\" attach -t \"$3\"; "
		    "exec \"$0\" -S \"$1\" attach -t \"$3\"' %s %s %s %s %s",
		    qbin, qsock, qmark, qsess, qold);
		adopt_add(&args, &nargs, "detach-client", "-t", f[0], "-E", cmd,
		    NULL);
		free(cmd);
		free(qsess);
	}
	free(qbin);
	free(qsock);
	free(qmark);
	free(qold);
	free(lines);
	free(out);
	free(fmt);
	if (nargs != 0)
		adopt_tmux(args, nargs, NULL, NULL, NULL);
	adopt_free_args(args, nargs);

	/* Wait for them to go. */
	for (tries = 0; tries < 50; tries++) {
		adopt_tmux1(&out, "list-clients", "-F", "x", NULL);
		n = strlen(out);
		free(out);
		if (n == 0)
			break;
		usleep(100000);
	}
}

/* The control client holding the panes still. */
static pid_t	adopt_cc_pid = -1;
static int	adopt_cc_in = -1;
static int	adopt_cc_out = -1;

/* Read control client output until n command replies have arrived. */
static int
adopt_cc_wait(u_int n)
{
	char		 buf[8192], line[256];
	size_t		 used = 0;
	ssize_t		 r;
	u_int		 i, seen = 0, failed = 0;
	struct pollfd	 pfd;

	pfd.fd = adopt_cc_out;
	pfd.events = POLLIN;
	while (seen < n) {
		if (poll(&pfd, 1, 5000) <= 0)
			return (-1);
		r = read(adopt_cc_out, buf, sizeof buf);
		if (r == -1 && errno == EINTR)
			continue;
		if (r <= 0)
			return (-1);
		for (i = 0; i < (u_int)r; i++) {
			if (buf[i] != '\n') {
				if (used < sizeof line - 1)
					line[used++] = buf[i];
				continue;
			}
			line[used] = '\0';
			used = 0;
			if (strncmp(line, "%end ", 5) == 0)
				seen++;
			else if (strncmp(line, "%error ", 7) == 0) {
				seen++;
				failed++;
			}
		}
	}
	return (failed ? -1 : 0);
}

/*
 * Stop the server reading any pane. A control client that turns a pane off
 * (refresh-client -A %N:off, tmux 3.2 and later) makes the server stop
 * reading it once no other client is attached. Output stays in the pty for
 * the new server.
 *
 * The panes are turned off in the same command list as the attach, so no
 * output is ever queued for this client: before 3.8, turning off a pane
 * with output queued crashes the server. The client's output is also
 * drained all the time, so it never falls behind.
 */
static int
adopt_freeze(void)
{
	const char	**argv;
	char		**offs;
	int		  in[2], out[2], devnull;
	char		  target[32], buf[4096];
	u_int		  i, n = 0;
	pid_t		  drain;

	if (pipe(in) != 0 || pipe(out) != 0)
		return (-1);
	xsnprintf(target, sizeof target, "$%u", adopt_sessions[0].id);
	argv = xcalloc(adopt_npanes * 2 + 12, sizeof *argv);
	offs = xcalloc(adopt_npanes, sizeof *offs);
	argv[n++] = "tmux";
	argv[n++] = "-S";
	argv[n++] = socket_path;
	argv[n++] = "-C";
	argv[n++] = "attach-session";
	argv[n++] = "-t";
	argv[n++] = target;
	argv[n++] = ";";
	argv[n++] = "refresh-client";
	for (i = 0; i < adopt_npanes; i++) {
		xasprintf(&offs[i], "%%%u:off", adopt_panes[i].id);
		argv[n++] = "-A";
		argv[n++] = offs[i];
	}
	argv[n] = NULL;

	switch (adopt_cc_pid = fork()) {
	case -1:
		return (-1);
	case 0:
		dup2(in[0], STDIN_FILENO);
		dup2(out[1], STDOUT_FILENO);
		if ((devnull = open("/dev/null", O_RDWR)) != -1)
			dup2(devnull, STDERR_FILENO);
		closefrom(STDERR_FILENO + 1);
		execv(*adopt_client != '\0' ? adopt_client : adopt_bin,
		    (char **)argv);
		_exit(127);
	}
	for (i = 0; i < adopt_npanes; i++)
		free(offs[i]);
	free(offs);
	free(argv);
	close(in[0]);
	close(out[1]);
	adopt_cc_in = in[1];
	adopt_cc_out = out[0];
	fcntl(adopt_cc_in, F_SETFD, FD_CLOEXEC);
	fcntl(adopt_cc_out, F_SETFD, FD_CLOEXEC);

	/*
	 * The attach and refresh-client replies, then one more command so a
	 * server loop has run since the panes were turned off.
	 */
	if (adopt_cc_wait(2) != 0)
		return (-1);
	if (write(adopt_cc_in, "display-message -p x\n", 21) != 21 ||
	    adopt_cc_wait(1) != 0)
		return (-1);

	/* Drain the rest until the client goes. */
	switch (drain = fork()) {
	case -1:
		return (-1);
	case 0:
		for (;;) {
			ssize_t	r = read(adopt_cc_out, buf, sizeof buf);

			if (r > 0 || (r == -1 && errno == EINTR))
				continue;
			_exit(0);
		}
	}
	close(adopt_cc_out);
	adopt_cc_out = -1;
	return (0);
}

/* Let the control client go. */
static void
adopt_thaw(void)
{
	if (adopt_cc_in != -1)
		close(adopt_cc_in);
	if (adopt_cc_out != -1)
		close(adopt_cc_out);
	adopt_cc_in = adopt_cc_out = -1;
	if (adopt_cc_pid != -1) {
		kill(adopt_cc_pid, SIGTERM);
		waitpid(adopt_cc_pid, NULL, 0);
		adopt_cc_pid = -1;
	}
}

static int
adopt_capture(char **out, size_t *outlen)
{
	static const char *sfmt[] = { "alternate_on", "cursor_x", "cursor_y",
	    "alternate_saved_x", "alternate_saved_y", "scroll_region_upper",
	    "scroll_region_lower", "cursor_flag", "insert_flag",
	    "keypad_cursor_flag", "keypad_flag", "wrap_flag", "origin_flag",
	    "mouse_standard_flag", "mouse_button_flag", "mouse_all_flag",
	    "mouse_sgr_flag", "bracket_paste_flag", "pane_height", NULL };
	char		**args = NULL, target[32], mark[64], *fmt, *cmd, *cmd2;
	u_int		  nargs = 0, i;
	int		  r;

	fmt = adopt_format(sfmt);
	for (i = 0; i < adopt_npanes; i++) {
		if (adopt_panes[i].dead)
			continue;
		xsnprintf(target, sizeof target, "%%%u", adopt_panes[i].id);

		xsnprintf(mark, sizeof mark, "%s S%u", adopt_mark,
		    adopt_panes[i].id);
		adopt_add(&args, &nargs, "display-message", "-p", mark, NULL);
		adopt_add(&args, &nargs, "display-message", "-p", "-t", target,
		    fmt, NULL);

		xsnprintf(mark, sizeof mark, "%s T%u", adopt_mark,
		    adopt_panes[i].id);
		adopt_add(&args, &nargs, "display-message", "-p", mark, NULL);
		xasprintf(&cmd, "capture-pane -p -e -J -S - -E -1 -t %s",
		    target);
		adopt_add(&args, &nargs, "if-shell", "-F", "-t", target,
		    "#{history_size}", cmd, NULL);
		free(cmd);

		xsnprintf(mark, sizeof mark, "%s V%u", adopt_mark,
		    adopt_panes[i].id);
		adopt_add(&args, &nargs, "display-message", "-p", mark, NULL);
		xasprintf(&cmd, "capture-pane -p -e -t %s", target);
		xasprintf(&cmd2, "capture-pane -p -e -J -t %s", target);
		adopt_add(&args, &nargs, "if-shell", "-F", "-t", target,
		    "#{alternate_on}", cmd, cmd2, NULL);
		free(cmd);
		free(cmd2);

		xsnprintf(mark, sizeof mark, "%s A%u", adopt_mark,
		    adopt_panes[i].id);
		adopt_add(&args, &nargs, "display-message", "-p", mark, NULL);
		xasprintf(&cmd, "capture-pane -p -e -J -a -q -t %s", target);
		adopt_add(&args, &nargs, "if-shell", "-F", "-t", target,
		    "#{alternate_on}", cmd, NULL);
		free(cmd);
	}
	free(fmt);
	r = adopt_tmux(args, nargs, out, outlen, NULL);
	adopt_free_args(args, nargs);
	return (r);
}

/* Whether the stock server is still running (not gone or a zombie). */
static int
adopt_server_alive(void)
{
	return (kill(adopt_server, 0) == 0 && adopt_ppid(adopt_server) != -1);
}

/* Do nothing with a signal, so a hangup can't stop a half-done switch. */
static void
adopt_signal(__unused int sig)
{
}

/* Remove files written for the new server, if it is not going to start. */
static void
adopt_unwrite(const char *dir)
{
	char	 name[64], *path;
	u_int	 i;

	for (i = 0; i < adopt_npanes; i++) {
		xsnprintf(name, sizeof name, "p%u.journal", adopt_panes[i].id);
		xasprintf(&path, "%s/%s", dir, name);
		unlink(path);
		free(path);
	}
	xasprintf(&path, "%s/import.conf", dir);
	unlink(path);
	free(path);
	xasprintf(&path, "%s/state.next", dir);
	unlink(path);
	free(path);
}

/* Undo the start of an adoption: the stock server keeps running. */
static int
adopt_abort(const char *dir, const char *import, size_t importlen,
    const char *code, const char *msg)
{
	char	*path;

	adopt_stop_holders();
	if (import != NULL && dir != NULL &&
	    adopt_write(dir, "import.abort", import, importlen) == 0) {
		/* Put back the options changed for detaching. */
		xasprintf(&path, "%s/import.abort", dir);
		adopt_tmux1(NULL, "source-file", "-q", path, NULL);
		unlink(path);
		free(path);
	}
	if (adopt_marker != NULL)
		unlink(adopt_marker);
	if (dir != NULL)
		rmdir(dir);
	return (adopt_result(1, code, "%s", msg));
}

int
adopt_main(int argc, char **argv)
{
	const char	*helper = "sudo", *dir;
	char		*out = NULL, *f[8], *cause = NULL, *import = NULL;
	char		*state, *cap, name[64], **env, target[32];
	char		*fmt;
	size_t		 importlen = 0, statelen, caplen;
	struct adopt_pane *ap;
	u_int		 i, live = 0, major, minor;
	int		 direct = 0, pidfd, fd, opt, lost = 0, attempt;
	ssize_t		 n;
	static const char *vfmt[] = { "pid", "version", "server_resumable",
	    "config_files", NULL };

	(void)fd;
	for (opt = 1; opt < argc; opt++) {
		if (strcmp(argv[opt], "-V") == 0) {
			/* This binary's version, without asking any server. */
			printf("%s\n", RESUMABLE_VERSION);
			return (0);
		} else if (strcmp(argv[opt], "-n") == 0)
			adopt_dry_run = 1;
		else if (strcmp(argv[opt], "-s") == 0 && opt + 1 < argc)
			helper = argv[++opt];
		else {
			fprintf(stderr, "usage: adopt-server [-nV] [-s command]\n");
			return (1);
		}
	}

#ifndef __linux__
	return (adopt_result(1, "not-linux", "adopt-server needs Linux"));
#else
	unsetenv("TMUX");
	setvbuf(stdout, NULL, _IOLBF, 0);
	if ((n = readlink("/proc/self/exe", adopt_bin,
	    sizeof adopt_bin - 1)) <= 0)
		return (adopt_result(1, "not-linux", "can't find own binary"));
	adopt_bin[n] = '\0';
	srandom(getpid() ^ time(NULL));
	xsnprintf(adopt_sep, sizeof adopt_sep, "^%08lx^", random());
	xsnprintf(adopt_mark, sizeof adopt_mark, "==adopt-%08lx%08lx==",
	    random(), random());

	/* The kernel must have pidfd_getfd (5.6). */
	if ((pidfd = adopt_pidfd_open(getpid())) == -1) {
		return (adopt_result(1, "kernel-too-old",
		    "the kernel has no pidfd_open (Linux 5.3 or later needed)"));
	}
	if ((fd = adopt_pidfd_getfd(pidfd, STDERR_FILENO)) == -1 &&
	    errno == ENOSYS) {
		close(pidfd);
		return (adopt_result(1, "kernel-too-old",
		    "the kernel has no pidfd_getfd (Linux 5.6 or later needed)"));
	}
	if (fd != -1)
		close(fd);
	close(pidfd);

	/* The server. */
	fmt = adopt_format(vfmt);
	if (adopt_tmux1(&out, "display-message", "-p", fmt, NULL) != 0 ||
	    adopt_fields(out, f, nitems(f)) < 4) {
		free(fmt);
		return (adopt_result(1, "no-server", "no server running on %s",
		    socket_path));
	}
	free(fmt);
	f[3][strcspn(f[3], "\n")] = '\0';
	adopt_server = (pid_t)strtol(f[0], NULL, 10);
	if (strcmp(f[2], "1") == 0)
		return (adopt_result(1, "already-resumable",
		    "the server on %s is already resumable", socket_path));
	if (sscanf(f[1] + strcspn(f[1], "0123456789"), "%u.%u", &major,
	    &minor) == 2) {
		if (major < 3 || (major == 3 && minor < 2))
			return (adopt_result(1, "version-too-old",
			    "tmux %s is too old to adopt (3.2 or later needed)",
			    f[1]));
		/*
		 * Before 3.4 a control client can't make the server stop
		 * reading a pane, so output written while the panes are
		 * captured may be lost.
		 */
		if (major == 3 && minor < 4)
			adopt_exact = 0;
	}
	{
		struct stat	sb;
		char		path[64];

		xsnprintf(path, sizeof path, "/proc/%ld", (long)adopt_server);
		if (adopt_server <= 1 || stat(path, &sb) != 0 ||
		    sb.st_uid != getuid())
			return (adopt_result(1, "other-user",
			    "the server belongs to another user"));
	}
	/* Config files the server loaded, to give the new server. */
	{
		char	*cp = f[3], *file;

		cfg_nfiles = 0;
		while ((file = strsep(&cp, ",")) != NULL) {
			if (*file == '\0' || access(file, R_OK) != 0)
				continue;
			cfg_files = xreallocarray(cfg_files, cfg_nfiles + 1,
			    sizeof *cfg_files);
			cfg_files[cfg_nfiles++] = xstrdup(file);
		}
	}
	free(out);
	out = NULL;
	/* Talk to the stock server with its own binary from now on. */
	xsnprintf(adopt_client, sizeof adopt_client, "/proc/%ld/exe",
	    (long)adopt_server);
	if (access(adopt_client, X_OK) != 0)
		*adopt_client = '\0';

	/* Saved state from an earlier fork server would get in the way. */
	{
		char	*path;
		int	 exists;

		xasprintf(&path, "%s.d/state", socket_path);
		exists = (access(path, F_OK) == 0);
		free(path);
		if (exists)
			return (adopt_result(1, "not-adoptable",
			    "saved state already exists in %s.d; remove it "
			    "first", socket_path));
	}

	if (adopt_read_structure(&cause) != 0)
		return (adopt_result(1, "not-adoptable", "%s", cause));
	for (i = 0; i < adopt_npanes; i++) {
		ap = &adopt_panes[i];
		if (ap->dead)
			continue;
		live++;
		if (ap->ptn == UINT_MAX || adopt_ppid(ap->pid) != adopt_server)
			return (adopt_result(1, "not-adoptable",
			    "pane %%%u's program %ld is not a child of the "
			    "server", ap->id, (long)ap->pid));
	}

	/* Can we take the masters ourselves? */
	if ((pidfd = adopt_pidfd_open(adopt_server)) != -1) {
		fd = adopt_pidfd_getfd(pidfd, STDIN_FILENO);
		if (fd != -1) {
			direct = 1;
			close(fd);
		}
		close(pidfd);
	}
	if (!direct && !adopt_in_path(helper))
		return (adopt_result(1, "helper-unavailable",
		    "ptrace access to the server is blocked and %s is not "
		    "available", helper));

	if (adopt_dry_run) {
		return (adopt_result(0, NULL, "%u %u %s %s %s",
		    adopt_nsessions, live, direct ? "direct" : "helper",
		    adopt_exact ? "exact" : "lossy", RESUMABLE_VERSION));
	}

	/* 1. Take the masters. */
	if (direct) {
		if (adopt_grab(adopt_server, adopt_grab_store, NULL) != 0)
			return (adopt_result(1, "not-adoptable",
			    "can't take the ptys: %s", strerror(errno)));
	} else if (adopt_helper(helper, &cause) != 0)
		return (adopt_result(1, "helper-unavailable", "%s", cause));
	for (i = 0; i < adopt_npanes; i++) {
		ap = &adopt_panes[i];
		if (ap->dead)
			continue;
		if (ap->mfd == -1)
			return (adopt_result(1, "not-adoptable",
			    "no pty master found for pane %%%u", ap->id));
		if ((ap->pidfd = adopt_pidfd_open(ap->pid)) == -1)
			return (adopt_result(1, "not-adoptable",
			    "pane %%%u's program has gone", ap->id));
	}

	/* 2. Start the holders. */
	if ((dir = holder_dir()) == NULL)
		return (adopt_result(1, "not-adoptable",
		    "can't create %s.d", socket_path));
	for (i = 0; i < adopt_npanes; i++) {
		ap = &adopt_panes[i];
		if (ap->dead)
			continue;
		xsnprintf(name, sizeof name, "/dev/pts/%u", ap->ptn);
		ap->hpid = holder_spawn_adopted(ap->id, ap->pid, ap->mfd,
		    ap->pidfd, name, &ap->hpath, &cause);
		if (ap->hpid == -1)
			return (adopt_abort(dir, NULL, 0, "not-adoptable",
			    cause));
	}
	adopt_log("holding %u panes", live);

	/*
	 * From now on the holders have the programs: finish or undo the switch
	 * whatever happens to the terminal this runs in.
	 */
	{
		struct sigaction	sa;

		memset(&sa, 0, sizeof sa);
		sigemptyset(&sa.sa_mask);
		sa.sa_handler = adopt_signal;
		sigaction(SIGHUP, &sa, NULL);
		sigaction(SIGINT, &sa, NULL);
		sigaction(SIGTERM, &sa, NULL);
		sigaction(SIGQUIT, &sa, NULL);
		sigaction(SIGPIPE, &sa, NULL);
	}

	/* 3. Options, hooks and environments, before changing any. */
	import = adopt_import_conf(&importlen);
	adopt_buffers(&adopt_bufs);
	env = adopt_read_environ(adopt_server);
	if (env == NULL) {
		if (adopt_server_alive())
			return (adopt_abort(dir, NULL, 0, "not-adoptable",
			    "can't read the server's environment"));
		env = environ;
	}

	/* 4. Detach clients. Keep sessions and the server alive meanwhile. */
	xasprintf(&adopt_marker, "%s/adopting", dir);
	if (adopt_write(dir, "adopting", "", 0) != 0)
		return (adopt_abort(dir, import, importlen, "not-adoptable",
		    "can't write the adopting marker"));
	adopt_tmux1(NULL, "set-option", "-sq", "exit-unattached", "off", ";",
	    "set-option", "-gq", "destroy-unattached", "off", NULL);
	for (i = 0; i < adopt_nsessions; i++) {
		xsnprintf(target, sizeof target, "$%u", adopt_sessions[i].id);
		adopt_tmux1(NULL, "set-option", "-uq", "-t", target,
		    "destroy-unattached", NULL);
	}
	adopt_log("moving clients");
	adopt_detach_clients();

	/*
	 * 5. Stop the server reading panes and capture them. If the stock
	 * server dies on the way, the holders must not be stopped: they have
	 * the only copies of the ptys left. Carry on with whatever was
	 * captured instead.
	 */
	if (adopt_exact && adopt_freeze() != 0) {
		adopt_thaw();
		if (adopt_server_alive())
			return (adopt_abort(dir, import, importlen,
			    "not-adoptable",
			    "can't stop the server reading the panes"));
		lost = 1;
	}
	cap = NULL;
	caplen = 0;
	if (!lost && (adopt_capture(&cap, &caplen) != 0 || caplen == 0)) {
		if (adopt_server_alive()) {
			free(cap);
			adopt_thaw();
			return (adopt_abort(dir, import, importlen,
			    "not-adoptable", "capturing the panes failed"));
		}
		lost = 1;	/* keep what was captured */
	}
	if (lost)
		adopt_log("the stock server stopped during the switch");

	/*
	 * 6. Write the state for the new server before stopping the stock one,
	 * so there is never a moment when the programs are held with nothing to
	 * restore them from. It is put in place once the stock server is gone.
	 */
	for (i = 0; i < adopt_npanes; i++) {
		ap = &adopt_panes[i];
		if (ap->dead || cap == NULL)
			continue;
		adopt_build_journal(ap, cap, caplen);
		if (ap->journal != NULL) {
			xsnprintf(name, sizeof name, "p%u.journal", ap->id);
			adopt_write(dir, name, ap->journal, ap->journallen);
		}
	}
	free(cap);
	adopt_write(dir, "import.conf", import, importlen);
	state = adopt_build_state(&statelen);
	if (adopt_write(dir, "state.next", state, statelen) != 0) {
		free(state);
		if (!lost && adopt_server_alive()) {
			adopt_thaw();
			adopt_unwrite(dir);
			return (adopt_abort(dir, import, importlen,
			    "not-adoptable", "can't write the state"));
		}
		unlink(adopt_marker);
		return (adopt_result(2, "failed", "can't write %s/state", dir));
	}
	free(state);

	/* 7. Stop the stock server and put the state in place. */
	if (!lost)
		kill(adopt_server, SIGKILL);
	{
		char	*next, *final;

		xasprintf(&next, "%s/state.next", dir);
		xasprintf(&final, "%s/state", dir);
		if (rename(next, final) != 0) {
			free(next);
			free(final);
			unlink(adopt_marker);
			return (adopt_result(2, "failed",
			    "can't write %s/state", dir));
		}
		free(next);
		free(final);
	}
	adopt_thaw();
	*adopt_client = '\0';
	for (i = 0; i < 100 && kill(adopt_server, 0) == 0; i++) {
		if (adopt_ppid(adopt_server) == -1)
			break;	/* gone or zombie */
		usleep(10000);
	}
	adopt_log("stopped stock server %ld", (long)adopt_server);

	/*
	 * 8. Start the new server. If it dies restoring, starting it again
	 * rescues the programs from the holders (resume_restore), so try twice.
	 */
	for (attempt = 0; attempt < 2; attempt++) {
		{
			char	**args = NULL;
			u_int	  nargs = 0;

			for (i = 0; i < cfg_nfiles; i++) {
				args = xreallocarray(args, nargs + 2, sizeof *args);
				args[nargs++] = (char *)"-f";
				args[nargs++] = cfg_files[i];
			}
			if (cfg_nfiles == 0) {
				args = xreallocarray(args, nargs + 2, sizeof *args);
				args[nargs++] = (char *)"-f";
				args[nargs++] = (char *)"/dev/null";
			}
			args = xreallocarray(args, nargs + 1, sizeof *args);
			args[nargs++] = (char *)"start-server";
			/* -f must come before -S: build the full argv here. */
			{
				const char	**argv2;
				u_int		  j, m = 0;
				pid_t		  pid;
				int		  status;

				argv2 = xcalloc(nargs + 4, sizeof *argv2);
				argv2[m++] = "tmux";
				argv2[m++] = "-S";
				argv2[m++] = socket_path;
				for (j = 0; j < nargs; j++)
					argv2[m++] = args[j];
				argv2[m] = NULL;
				if ((pid = fork()) == 0) {
					int	dn = open("/dev/null", O_RDWR);

					if (dn != -1) {
						dup2(dn, STDIN_FILENO);
						dup2(dn, STDOUT_FILENO);
					}
					if (chdir("/") != 0)
						_exit(127);
					execve(adopt_bin, (char **)argv2, env);
					_exit(127);
				}
				if (pid != -1)
					waitpid(pid, &status, 0);
				free(argv2);
			}
			free(args);
		}

		out = NULL;
		if (adopt_tmux1(&out, "display-message", "-p",
		    "#{server_resumable}", NULL) == 0 &&
		    strncmp(out, "1", 1) == 0)
			break;
		free(out);
		out = NULL;
		adopt_log("the new server did not start%s",
		    attempt == 0 ? "; trying again" : "");
	}
	if (out == NULL) {
		unlink(adopt_marker);
		return (adopt_result(2, "failed", "the new server did not "
		    "start; run 'tmux -S %s start-server' to restore the panes",
		    socket_path));
	}
	if (attempt != 0) {
		lost = 1;
		adopt_log("the panes were rescued without their layout or "
		    "screens, into session 'rescued'");
	}
	free(out);
	unlink(adopt_marker);
	adopt_log("done: %u sessions, %u panes now resumable", adopt_nsessions,
	    live);
	return (adopt_result(0, NULL, "%u %u %s %s %s", adopt_nsessions, live,
	    direct ? "direct" : "helper",
	    (adopt_exact && !lost) ? "exact" : "lossy", RESUMABLE_VERSION));
#endif
}
