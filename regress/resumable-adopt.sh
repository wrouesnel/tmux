#!/bin/sh

# adopt-server: a running stock tmux server becomes resumable without its
# programs restarting.
#
# Needs a stock tmux binary (STOCK_TMUX, default /usr/bin/tmux) and either
# ptrace access to its server or a way to run the root helper
# (ADOPT_HELPER, default "sudo -n"). Skipped if neither is available.

PATH=/bin:/usr/bin
TERM=screen
export TERM

[ -z "$TEST_TMUX" ] && TEST_TMUX=$(readlink -f ../tmux)
[ -z "$STOCK_TMUX" ] && STOCK_TMUX=/usr/bin/tmux
[ -z "$ADOPT_HELPER" ] && ADOPT_HELPER="sudo -n"

# Use a private socket directory so nothing else can be touched.
TMUX_TMPDIR=$(mktemp -d)
export TMUX_TMPDIR
unset TMUX TMUX_PANE
S=$TMUX_TMPDIR/sock
STOCK="$STOCK_TMUX -S $S"
FORK="$TEST_TMUX -S $S"
# Pane holders outlive their server by design, so a test that stops after
# a crash would leave them running: end any under this test's directory.
trap '$FORK kill-server 2>/dev/null; $STOCK kill-server 2>/dev/null; pkill -f -- "--pane-holder .* $TMUX_TMPDIR/" 2>/dev/null;
    rm -rf "$TMUX_TMPDIR"' 0 1 2 15

fail() {
	echo "resumable-adopt: $*" >&2
	exit 1
}
skip() {
	echo "resumable-adopt: skipped: $*" >&2
	exit 0
}

[ -x "$STOCK_TMUX" ] || skip "no stock tmux at $STOCK_TMUX"
$STOCK -f/dev/null new -d -s one -x 100 -y 30 \
    'for i in $(seq 1 300); do echo line $i; done; exec cat' || exit 1
[ -z "$($STOCK display -p '#{server_resumable}')" ] ||
	skip "$STOCK_TMUX is not stock tmux"

# Structure, options, environment, buffers.
$STOCK set -g @user value \; set -g status-left '[#S] "q" $x' \; \
    setenv -g ADOPT_VAR 'a b' \; set-buffer -b buf 'some data' \; \
    set -t one history-limit 5000
$STOCK neww -t one -n ticks \
    'i=0; while :; do i=$((i+1)); echo tick $i; sleep 0.01; done'
$STOCK split -t one:ticks -h 'cat'
$STOCK neww -t one -n alt \
    "printf '\\033[2;3Hmain-text\\033[?1049h\\033[3;5Halt-text'; exec sleep 1000"
$STOCK new -d -s two -x 80 -y 24 'cat'
$STOCK new -d -s grouped -t two
$STOCK set -w -t one:ticks @wopt wv
$STOCK select-window -t one:ticks
sleep 1

# An attached client in a pty. Its input never ends: an EOF would be typed
# into the pane as ^D.
sleep 120 | script -qfc "$STOCK attach -t one" /dev/null >/dev/null 2>&1 &
spid=$!
sleep 1
[ "$($STOCK list-clients | wc -l)" = 1 ] || fail "client did not attach"

out=$($FORK adopt-server -n -s "$ADOPT_HELPER")
case "$out" in
"ok 3 5 "*) ;;
"error helper-unavailable"*) skip "$out" ;;
*) fail "dry run: $out" ;;
esac

before=$($STOCK lsp -a -F '#{session_name} #{window_index} #{pane_id} #{window_id} #{pane_pid}' | sort)
spid_stock=$($STOCK display -p '#{pid}')
hist=$($STOCK capture-pane -p -S - -t one:0 | grep -c '^line')
catpid=$($STOCK display -p -t two '#{pane_pid}')
statusleft=$($STOCK show -gv status-left)

out=$($FORK adopt-server -s "$ADOPT_HELPER" 2>"$TMUX_TMPDIR/adopt.err")
case "$out" in
"ok 3 5 "*) ;;
*) fail "adopt: $out" ;;
esac
! kill -0 "$spid_stock" 2>/dev/null || fail "stock server still running"
[ "$($FORK display -p '#{server_resumable}')" = 1 ] || fail "not resumable"
[ -e "$S.d/adopting" ] && fail "marker left behind"

after=$($FORK lsp -a -F '#{session_name} #{window_index} #{pane_id} #{window_id} #{pane_pid}' | sort)
[ "$before" = "$after" ] || fail "panes differ: $before / $after"
[ "$($FORK lsp -a -F '#{pane_resumable}' | sort -u)" = 1 ] ||
	fail "panes not resumable"
[ "$($FORK capture-pane -p -S - -t one:0 | grep -c '^line')" = "$hist" ] ||
	fail "history differs"
[ "$($FORK show -gv @user)" = value ] || fail "global option lost"
[ "$($FORK show -gv status-left)" = "$statusleft" ] || fail "quoting lost"
[ "$($FORK show -wv -t one:ticks @wopt)" = wv ] || fail "window option lost"
[ "$($FORK show -v -t one history-limit)" = 5000 ] || fail "session option lost"
[ "$($FORK showenv -g ADOPT_VAR)" = 'ADOPT_VAR=a b' ] || fail "environment lost"
[ "$($FORK show-buffer -b buf)" = "some data" ] || fail "buffer lost"
[ "$($FORK display -p -t grouped '#{session_grouped}')" = 1 ] ||
	fail "group lost"
[ "$($FORK display -p -t one '#{window_name}')" = ticks ] ||
	fail "current window lost"
[ "$($FORK display -p -t one:alt '#{alternate_on}')" = 1 ] ||
	fail "alternate screen lost"
$FORK capture-pane -p -t one:alt | sed -n 3p | grep -q '^    alt-text' ||
	fail "alternate screen content lost"
$FORK capture-pane -p -a -t one:alt | sed -n 2p | grep -q '^  main-text' ||
	fail "main screen content lost"

# Output keeps flowing with nothing missing (from 3.4; before that, output
# written while the panes are captured may be lost).
sleep 1
case "$out" in
*" lossy "*) gaps= ;;
*) gaps=$($FORK capture-pane -p -S - -t one:ticks.0 | awk '/^tick/{n=$2;
    if (p && n != p + 1) print p "->" n; p = n }') ;;
esac
[ -z "$gaps" ] || fail "output lost: $gaps"

# Input reaches programs.
$FORK send -t two 'typed' Enter
sleep 0.5
$FORK capture-pane -p -t two | grep -q typed || fail "input lost"

# The client came back to the same session.
sleep 1
[ "$($FORK list-clients -F '#{session_name}')" = one ] ||
	fail "client did not reattach"

# Nothing from the stock server is rejected by this version: a rejected
# import shows as a config error in copy mode over the first pane.
! grep 'not carrying over' "$TMUX_TMPDIR/adopt.err" ||
	fail "adopt-server left out options"
[ "$($FORK lsp -a -F '#{pane_in_mode}' | sort -u)" = 0 ] ||
	fail "config errors shown: $($FORK lsp -a -F '#{pane_in_mode} #{pane_id}' |
	    awk '$1 == 1 { print $2; exit }' |
	    xargs -I% $FORK capture-pane -pM -t % | grep -v '^$')"

# A crash after adoption is survived like any other.
pid=$($FORK display -p '#{pid}')
kill -9 "$pid"
while kill -0 "$pid" 2>/dev/null; do sleep 0.1; done
$FORK start-server || fail "restart failed"
sleep 1
after2=$($FORK lsp -a -F '#{session_name} #{window_index} #{pane_id} #{window_id} #{pane_pid}' | sort)
[ "$before" = "$after2" ] || fail "panes differ after crash"
kill -0 "$catpid" || fail "program died"

# An adopted program exiting closes its pane.
$FORK set -t two remain-on-exit on
kill "$catpid"
sleep 1
[ "$($FORK display -p -t two '#{pane_dead}')" = 1 ] ||
	fail "exited program not shown dead"

# kill-server still hangs up programs.
alive=$($FORK display -p -t one:0 '#{pane_pid}')
$FORK kill-server
sleep 1
kill -0 "$alive" 2>/dev/null && fail "program survived kill-server"
[ -e "$S.d" ] && fail "state directory left behind"
kill "$spid" 2>/dev/null

# Adopting from a pane of the server being adopted.
$STOCK -f/dev/null new -d -s self -x 80 -y 24 'cat' || exit 1
self=$($STOCK display -p -t self '#{pane_pid}')
$STOCK neww -t self "$FORK adopt-server -s '$ADOPT_HELPER' >$TMUX_TMPDIR/out 2>&1; echo \$? >$TMUX_TMPDIR/rc; exec cat"
i=0
while [ ! -s "$TMUX_TMPDIR/rc" ] && [ $i -lt 100 ]; do sleep 0.1; i=$((i+1)); done
[ "$(cat "$TMUX_TMPDIR/rc" 2>/dev/null)" = 0 ] ||
	fail "adopt from a pane failed: $(cat "$TMUX_TMPDIR/out")"
[ "$($FORK display -p '#{server_resumable}')" = 1 ] ||
	fail "not resumable after adopting from a pane"
[ "$($FORK lsp -t self:1 -F '#{pane_dead}')" = 0 ] ||
	fail "adopting pane died"
kill -0 "$self" || fail "program died adopting from a pane"
$FORK kill-server
sleep 1

# A server with more panes than fit in one client command, whose stock
# server dies during the switch: the programs must still be adopted.
$STOCK -f/dev/null new -d -s big -x 200 -y 60 'cat' || exit 1
i=0
while [ $i -lt 9 ]; do
	$STOCK neww -t big 'cat' \; split 'cat' \; split 'cat'
	i=$((i+1))
done
pids=$($STOCK lsp -a -F '#{pane_pid}')
[ "$(echo "$pids" | wc -l)" -gt 25 ] || fail "too few panes"
spid=$($STOCK display -p '#{pid}')
: >"$TMUX_TMPDIR/err"
( i=0; while ! grep -q holding "$TMUX_TMPDIR/err" && [ $i -lt 2000 ]; do
	sleep 0.005; i=$((i+1)); done; kill -KILL "$spid" ) &
out=$($FORK adopt-server -s "$ADOPT_HELPER" 2>"$TMUX_TMPDIR/err")
wait
case "$out" in
"ok "*" lossy "*) ;;
*) fail "adopt after the stock server died: $out" ;;
esac
for p in $pids; do
	kill -0 "$p" 2>/dev/null || fail "program $p died with the stock server"
done
[ "$($FORK lsp -a -F x | wc -l)" = "$(echo "$pids" | wc -l)" ] ||
	fail "panes missing after the stock server died"

exit 0
