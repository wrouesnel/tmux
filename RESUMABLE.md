# Crash-resumable tmux (will-forge fork)

This branch (`resumable`) is a small patch series on top of an upstream tmux
release tag (currently 3.8). Panes and their programs survive the tmux server
crashing or being killed, and the next server started on the same socket picks
everything up again. To users, it's one server with the normal `tmux` CLI.

## Detecting the fork

Over any client connection, including control mode:

    display-message -p '#{server_resumable}|#{resumable_version}'

| Result     | Meaning                                                        |
|------------|----------------------------------------------------------------|
| `\|`       | stock tmux (unknown formats expand to nothing)                 |
| `0\|3.8-r2` | this fork, but `resumable` is off or the state dir is unusable |
| `1\|3.8-r2` | this fork, and panes created now survive a server crash        |

`resumable_version` is `<upstream release>-r<N>`. `#{version}` and `tmux -V`
stay as upstream's, so plugin version checks keep working. The per-pane format
`#{pane_resumable}` is 1 for panes started inside a holder.

This output format is a contract with tmux-tabbed-terminal. Don't change it
without telling that project.

## How it works

### Pane holders (`holder.c`)

- For each pane, the server forks a holder, which calls `fdforkpty()` and
  becomes the parent of the pane's program.
- The holder passes the pty master to the server with `SCM_RIGHTS` over a
  socketpair, and keeps its own copy. The server reads and writes the master
  directly, so the data path is unchanged.
- On Linux the holder then re-execs `/proc/self/exe --pane-holder ...`, so it
  doesn't keep a copy of the server's memory alive. Elsewhere it runs its small
  loop in the forked process.
- The holder listens on `<socket>.d/h<holder-pid>`. Connections are checked
  with `getpeereid`, and the directory is mode 0700.
- With systemd (`--enable-systemd`), the holder moves itself into a new
  `tmux-spawn-*.scope` before starting the program, so each pane's holder and
  program share a scope apart from the server. systemd-oomd killing the
  server's cgroup, or the server's unit stopping, then takes only the server.
  Stock tmux moves just the program.
- The holder reaps the program, sends its exit status, and restarts it with
  `SIGCONT` if it is stopped, as the server used to.
- The holder exits only when a server sends `HOLDER_RELEASE`. That happens
  when the pane is destroyed (kill-pane, kill-server, respawn, or the program
  exiting without remain-on-exit). Closing the last master then hangs up the
  program, as before.
- If the server dies, the holder's connection just closes. The holder keeps
  the master open (no SIGHUP), so the program at most blocks writing to a full
  pty until a new server reads it. The holder keeps the exit status until a
  server adopts it.

### State (`resume.c`)

Everything lives in `<socket>.d/`, for example `/tmp/tmux-1000/default.d/`:

- `state` holds sessions, windows, panes, layouts (v2 JSON layout dumps),
  options (global and local), environments, paste buffers, session groups,
  the last-window stack and the next IDs. It's rewritten once a second if it
  changed (written to a temp file, then renamed).
- `p<id>.hist` holds the pane's history, appended as lines scroll off the
  screen. Lines are text with SGR sequences. It's rewritten when the history
  is reflowed or cleared, or once it grows past twice `history-limit`.
- `p<id>.screen` holds the visible screen (both screens if the alternate
  screen is active), cursor, scroll region, modes and cursor style. It's
  rewritten together with the history whenever the pane has changed since the
  last save.
- `p<id>.journal` holds the raw bytes read from the pane since that save,
  appended before they're parsed, so output the server read just before
  dying isn't lost. Each save records the journal's sequence number in the
  screen file and starts a new journal, so a restore never replays output
  twice. The journal is capped at 1 MB between saves; past that, only the
  consistent prefix is kept.
- Saving runs on a one-shot timer armed by activity, so an idle server is
  never woken.

### Recovery

When a server starts and `state` exists:

1. Global options and environment are restored, then each window and pane is
   recreated with its old ID.
2. Each holder is adopted, and the layout is applied.
3. History and screen are replayed through tmux's own input parser into the
   pane, and sessions are recreated and linked.
4. Each pane's journal is replayed after its screen.
5. Live panes are resized by one row and back again, so full-screen programs
   redraw. Panes whose program died while no server was running are shown
   dead, as with `remain-on-exit`.
6. Restore happens before the config file is loaded, so the config still
   wins for anything it sets.

If no holder can be adopted (usually because the machine was rebooted), the
state is moved to `state.stale` and the server starts empty. Holders are never
released during a failed or partial restore, so the programs are kept for
another try.

#### Failed restores

`state` is renamed to `state.restoring` while it is restored, and removed
once the new state is written. If a server starts and finds
`state.restoring`, the last restore never finished and probably crashed the
server, so it isn't tried again: it is kept as `state.failed`. Instead the
programs are rescued from the holders still running. Each holder's command
line names its pane, program and socket, so the server builds a minimal state
from them: one window per program in a session named `rescued`, without
screens, layouts, saved pane files or `import.conf`, since any of those may
be what crashed. If the rescue crashes too (`state.rescuing` is left
behind), the next server starts empty and leaves the holders alone.

A clean exit (`kill-server`, the last session closing, SIGTERM) releases all
holders and removes the state, any files kept from failed restores, and the
`<socket>.d` directory. The socket
itself is left behind, as in upstream tmux.

### Live restart and upgrade (`server-restart`)

`tmux server-restart [-b binary]` restarts the server without closing any
panes:

1. The server stops accepting connections and saves everything, including
   screens that haven't been saved yet.
2. Attached clients detach and run a small `sh` loop that reattaches them to
   the same session once the new server answers.
3. The server forgets its holders without releasing them, closes every
   descriptor, and execs `<binary> -S <socket> -f <config> start-server`.
   That starts a new server, which restores the state.
4. `binary` defaults to the file the server was started from, so after a
   package upgrade it runs the new binary at the same path. On Linux,
   " (deleted)" is stripped from `/proc/self/exe`.

Control-mode clients are disconnected and must reconnect. Upstream hasn't
changed `PROTOCOL_VERSION` (8) since 2013, so a new client can almost always
send `server-restart` to an old fork server. If the protocol ever does
change, run the old binary instead:
`/proc/<server pid>/exe -S <socket> server-restart -b /usr/bin/tmux`.
Killing a fork server with SIGKILL and starting the new binary also works,
because restore is the same path as crash recovery.

### Adopting a stock server (`adopt-server`)

`tmux -S <socket> adopt-server [-nV] [-s command]` turns a running stock tmux
server (3.2 or later) on that socket into a fork server, without restarting
any pane's program. It runs outside any server, including from a pane of the
server being adopted (`adopt.c`):

1. It reads the stock server's sessions, windows, panes, layouts, options,
   hooks, environments and paste buffers. Every command goes through the
   stock server's own binary (`/proc/<pid>/exe`): 3.8 clients can't attach
   to servers older than 3.6, and the binary may have been replaced since.
2. It copies each pane's pty master out of the stock server with
   `pidfd_getfd(2)` (Linux 5.6 or later). That needs ptrace access to the
   server, which Yama's default `ptrace_scope` of 1 refuses to normal users.
   In that case it runs `<command> <tmux> --adopt-grab <pid> <uid> <socket>`
   with `sudo` (or the `-s` command). The helper takes the masters, drops to
   the user and passes them back over a unix socket. It does nothing else.
3. It starts a holder for each pane. An adopted holder isn't the program's
   parent, so it watches the program with a pidfd. Its exit status can't be
   collected and is reported as 0.
4. It creates `<socket>.d/adopting` and detaches every client. Normal
   clients run a loop that waits for that file to go, then reattaches them to
   the same session. Control clients just get `%exit`.
5. A control client attaches and turns every pane off
   (`refresh-client -A %N:off`, in the same command list as the attach;
   turning off a pane with output queued crashes servers before 3.8). With no
   other client attached, servers from 3.4 stop reading the panes, so the
   capture that follows is exact. Output written after that waits in the pty.
   3.2 and 3.3 keep reading, so output written during the capture may be lost
   there. The result line says `exact` or `lossy`.
6. It captures every pane and writes the saved state: the structure as
   `state`, each pane's history, screen, cursor and modes as a journal to
   replay, and options, hooks and environments as `import.conf`. It then
   kills the stock server with SIGKILL, puts `state` in place, and starts a
   fork server with the stock server's environment and config files. That
   server restores everything as after a crash and runs `import.conf` before
   the config files. If it doesn't come up, it is started once more, which
   rescues the programs if the restore crashed (see "Failed restores" above).

Once the holders have started, they have the programs, so adopt-server
never stops them unless the stock server is still running. If the stock
server dies during the switch, adopt-server carries on with whatever it had
captured and reports `lossy`. It also ignores hangups and interrupts from
then on, so closing its terminal can't stop it halfway. Commands to the stock
server are sent in batches, because a client's command line is limited to
16 KB.

Output on stdout is one line: `ok <sessions> <panes> <direct|helper>
<exact|lossy> <version>` (the version, such as `3.8-r3`, from 3.8-r3 on), or
`error <code> <message>`. The codes are `not-linux`, `kernel-too-old`,
`no-server`, `already-resumable`, `version-too-old`, `other-user`,
`not-adoptable` and `helper-unavailable`. `-n` checks and prints the same
line without changing anything. `-V` prints only this binary's version and
exits, without contacting a server; releases before 3.8-r3 reject it.

The exit status is:
- 0: adopted.
- 1: failed with the stock server still running. Anything changed is put
  back, and clients reattach to it.
- 2: failed after the stock server was killed. The panes are held, and
  starting a server on the socket (`start-server`, or any command that starts
  one) restores them.

Not carried over: key bindings made at runtime (the new server loads the
stock server's config files), client state, copy mode, and the stock-only
state listed under limitations below.

## Known limitations

- Only panes started by this fork are resumable. Panes of a stock server
  started before an upgrade are not.
- Things that aren't saved: key bindings (they come from the config file),
  client state (clients reconnect themselves), copy-mode position, pipe-pane,
  in-flight `run-shell`/`if-shell` jobs, popups and menus, sixel/kitty
  images, character-set state and the current SGR attributes of a program
  partway through drawing.
- Paste buffers come back as named buffers.
- If you connect while a crashed server is still writing its core dump, you
  get "server exited unexpectedly". Retry once it's gone.
- State is first written about a second after activity, so a crash within
  that second of creating a session can lose the session's structure.
- Output read in the second before a crash is replayed from the journal, up
  to 1 MB per pane. More than that is cut at the 1 MB point.
- A program that writes heavily while no server is running blocks once the
  pty buffer is full (about 4 KB on Linux). That's the intended
  back-pressure.

## Testing

`regress/resumable-crash.sh` crashes a private server with SIGKILL and
SIGSEGV and checks:

- IDs, history, options, buffers and session groups survive,
- programs stay alive and input still reaches them,
- panes that exit while there is no server are shown dead,
- `kill-server` still hangs up programs and removes the state.

Upstream regress results: `screen-redraw-bidi.sh` fails with this fork.
Stock 3.8 fails it the same way if anything wakes the inner server after
attach (for example a `display -p`). The fork's save timer, which fires once
about a second after activity, is such a wakeup. `alerts.sh` and
`terminal-feature-utf8.sh` fail on stock 3.8 here too. Other failures in a
loaded, parallel run were load-related and passed when rerun.

Always test with your own binary and a private `TMUX_TMPDIR`. Never touch a
real user's server.

## Static builds

`tools/build-static.sh TMUX_SRC OUT_DIR` builds a fully static binary with
musl, libevent, ncurses (built-in fallbacks for common TERMs, and both the
Debian and Fedora terminfo paths) and utf8proc. A static build loses the
systemd integration (moving panes into their own cgroup scope) and utempter,
so its holders share the server's cgroup.

## Keeping up with upstream

Rebase `resumable` onto each new upstream release tag. Most of the work is in
the new files `holder.c` and `resume.c`. The hooks into upstream code are
small:

- `spawn.c`: spawning through holders, and release on respawn.
- `server.c`: `server_pane_exited()` factored out, plus the restore and save
  hooks.
- `window.c`: release on destroy, and the next-ID accessors.
- `server-fn.c`: release and forced remain-on-exit for panes resumed dead.
- `format.c` and `options-table.c`: the new formats and the `resumable`
  option.
- `tmux.c`: the holder entry point.
- `tmux.h`: declarations.
