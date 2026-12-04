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
| `0\|3.8-r1` | this fork, but `resumable` is off or the state dir is unusable |
| `1\|3.8-r1` | this fork, and panes created now survive a server crash        |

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

A clean exit (`kill-server`, the last session closing, SIGTERM) releases all
holders and removes the state and the `<socket>.d` directory. The socket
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
