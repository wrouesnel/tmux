# tmux, crash-resumable

This is a fork of [tmux](https://github.com/tmux/tmux) whose panes survive the
tmux server crashing or being killed. Start the server again (any `tmux`
command does it) and everything comes back: sessions, windows, layouts, pane
IDs, scrollback and the programs still running in the panes.

It's upstream tmux plus a small patch series on the `resumable` branch,
rebased onto each upstream release. The command line, config file, key
bindings and `tmux -V` are unchanged.

- **Panes survive the server.** Each pane's program runs under a small holder
  process that owns its terminal. If the server dies, the holders keep the
  programs running, and the next server adopts them.
- **State is saved as you go.** The server keeps its sessions, windows,
  layouts, options, paste buffers and each pane's history and screen under
  `$TMUX_TMPDIR/tmux-UID/<socket>.d/`, about once a second while something
  changes and never while idle. Output read just before a crash is journaled,
  so it isn't lost.
- **Full-screen programs redraw.** After recovery, vim, htop and the like are
  nudged to redraw. A program that exited while no server was running shows
  as a dead pane, as with `remain-on-exit`.
- **Live restart and upgrade.** `tmux server-restart` restarts the server,
  optionally on a new binary (`-b`), without closing any pane. Attached
  clients reattach by themselves.
- **A clean exit is still clean.** `kill-server`, or the last session ending,
  hangs up the programs as stock tmux does and removes the saved state.

[RESUMABLE.md](RESUMABLE.md) has the design, the limits and how the fork is
maintained.

Programs only survive while the machine is up: after a reboot the server
starts empty.

## Install

Releases are tagged `<tmux version>-r<revision>`, for example `3.8-r1`. The
packages are named `tmux` and replace the distribution's tmux. They carry
epoch 1, so the distribution's own updates never replace them and packages
that depend on tmux, such as byobu, stay installed.

### Ubuntu 24.04 (noble) and 26.04 (resolute)

From [ppa:w-rouesnel/tmux-resumable](https://launchpad.net/~w-rouesnel/+archive/ubuntu/tmux-resumable),
for amd64 and arm64:

```sh
sudo add-apt-repository ppa:w-rouesnel/tmux-resumable
sudo apt install tmux
```

To go back to Ubuntu's tmux, remove the PPA and downgrade to the newest
version Ubuntu has. (`ppa-purge` doesn't work here: it can't find PPAs added
by current versions of `add-apt-repository`.)

```sh
sudo add-apt-repository --remove ppa:w-rouesnel/tmux-resumable
sudo apt update
sudo apt install --allow-downgrades "tmux=$(apt-cache madison tmux | awk 'NR==1{print $3}')"
```

### Fedora 43 to 45, and RHEL 8 to 10 (and Rocky, AlmaLinux)

From COPR, [wrouesnel/tmux-resumable](https://copr.fedorainfracloud.org/coprs/wrouesnel/tmux-resumable/),
for x86_64 and aarch64:

```sh
sudo dnf install dnf-plugins-core
sudo dnf copr enable wrouesnel/tmux-resumable
sudo dnf install tmux      # or: sudo dnf upgrade tmux
```

To go back to the distribution's tmux:

```sh
sudo dnf copr remove wrouesnel/tmux-resumable
sudo dnf distro-sync tmux
```

### Any Linux: static binary

Each [release](https://github.com/wrouesnel/tmux/releases) has fully static
binaries, built with musl. They need nothing from the system but terminfo, and
have built-in entries for common terminals:

    https://github.com/wrouesnel/tmux/releases/download/<release>/tmux-<release>-linux-<amd64|arm64>.gz

`SHA256SUMS` lists their checksums and `SHA256SUMS.asc` signs it with the
key `2A12 8435 A6FE 8BD7 51AA 5787 2095 9AB8 0709 6ADB`, which also signs the
PPA. To check and install a download:

```sh
R=3.8-r3 A=amd64
B=https://github.com/wrouesnel/tmux/releases/download/$R
curl -fLO $B/tmux-$R-linux-$A.gz -fLO $B/SHA256SUMS -fLO $B/SHA256SUMS.asc
gpg --keyserver hkps://keyserver.ubuntu.com --recv-keys 2A128435A6FE8BD751AA578720959AB807096ADB
gpg --verify SHA256SUMS.asc SHA256SUMS
sha256sum --check --ignore-missing SHA256SUMS
gunzip tmux-$R-linux-$A.gz
sudo install -m 755 tmux-$R-linux-$A /usr/local/bin/tmux
```

`/usr/local/bin` comes before `/usr/bin` in the usual `PATH`, so this shadows
the distribution's tmux without touching it. To undo it, remove
`/usr/local/bin/tmux`. Running `hash -r` or opening a new shell then picks up
`/usr/bin/tmux` again.

The static binary has no systemd or utempter support. Pane programs share
the server's cgroup rather than getting a scope each, so systemd-oomd or
stopping the server's unit takes them down with the server. The packages
don't have this limitation.

The packages also install `/usr/lib/tmpfiles.d/tmux.conf` (`x /tmp/tmux-*`),
as Ubuntu's tmux does, so `systemd-tmpfiles-clean` never ages out the server
socket or its saved state. The static binary doesn't. Where `/tmp` is
cleaned by age and no tmux package provides that file, add it yourself:

```sh
echo 'x /tmp/tmux-*' | sudo tee /etc/tmpfiles.d/tmux.conf
```

A server that has lost its socket gets it back with `pkill -USR1 -x tmux`.

## Switching an existing tmux

A tmux server keeps running the binary it was started from. After installing,
sessions already running stay on the old server, which isn't resumable.

To make that server resumable without restarting anything in it, adopt it:

```sh
tmux adopt-server -n    # check first: prints "ok ..." or "error ..."
tmux adopt-server       # add -L name or -S path for another socket
```

Every session, window, pane, layout, option, buffer, screen and scrollback
moves to a fork server, and the programs in the panes keep running. Attached
terminals blank for about a second and come back on the same session. This
works from a pane of that server too. It needs Linux 5.6 or later and a stock
server from tmux 3.2 on. From 3.4, no output is lost. With 3.2 and 3.3,
output written during the second or so it takes may be. Taking the panes'
terminals from the old server needs root on most distributions, so it runs
a small helper with `sudo` and may ask for your password. Key bindings made
at runtime don't carry over; the new server loads the same config files as
the old one. [RESUMABLE.md](RESUMABLE.md) has the details.

Use 3.8-r3 or later for this (`tmux adopt-server -V` prints the version;
earlier releases reject it). 3.8-r2 couldn't adopt a server with more than
about 25 panes, and if the old server died partway through, it lost every
program. Now the programs are always kept: if something goes wrong
mid-switch, they come back, at worst without their screens, or in a session
named `rescued` without their layout.

Clients and servers of different versions don't always work together.
Clients from 3.6 onwards work with this fork's server, and its clients work
with 3.6 servers. A 3.8 client can't attach to a 3.5 or older server (other
commands work), and a client older than 3.6 can't talk to a 3.8 server at
all. So after installing over tmux 3.4 (Ubuntu 24.04), adopt the running
server, or end it before attaching with the new `tmux`.

Going back is the same in reverse. A fork server keeps working after a
downgrade. Its panes outlive a crash only while the fork's binary is still
the one that runs `start-server` on that socket.

From the fork, `tmux server-restart -b <path>` restarts the server on another
binary without closing any pane, for example after an upgrade.

## Detecting the fork

```sh
tmux display-message -p '#{server_resumable}|#{resumable_version}'
```

This prints `|` from stock tmux, and `1|3.8-r3` from a fork server whose new
panes survive a crash (`0|...` if resuming is off). Set the `resumable`
server option off to start new panes without a holder.

## Building

Build as upstream tmux (see [README](README)). Packaging and release tools:

| Path | Purpose |
|---|---|
| `tools/build-static.sh` | Builds a static musl binary from source tarballs. |
| `tools/build-release.sh` | Builds the static release assets for amd64 and arm64 in Alpine containers, and `SHA256SUMS`. |
| `tools/build-deb-source.sh` | Builds the signed Ubuntu source package for one suite, from `packaging/debian`. |
| `tools/deb-container.sh` | Runs a command in an Ubuntu container with the packaging tools. |
| `tools/build-srpm.sh` | Builds the source RPM for COPR from `packaging/rpm`. |

## License

ISC, as upstream tmux: see [COPYING](COPYING).
