#!/bin/sh

# Crash-resumable server: panes, structure and screens survive the server
# being killed, and a new server adopts them.

PATH=/bin:/usr/bin
TERM=screen

[ -z "$TEST_TMUX" ] && TEST_TMUX=$(readlink -f ../tmux)

# Use a private socket directory so nothing else can be touched.
TMUX_TMPDIR=$(mktemp -d)
export TMUX_TMPDIR
unset TMUX TMUX_PANE
TMUX="$TEST_TMUX -Ltest -f/dev/null"
# Pane holders outlive their server by design, so a test that stops after
# a crash would leave them running: end any under this test's directory.
trap '$TMUX kill-server 2>/dev/null; pkill -f -- "--pane-holder .* $TMUX_TMPDIR/" 2>/dev/null;
    rm -rf "$TMUX_TMPDIR"' 0 1 2 15

fail() {
	echo "resumable-crash: $*" >&2
	exit 1
}

crash() {
	pid=$($TMUX display -p '#{pid}') || fail "no server"
	kill -"$1" "$pid" || fail "kill $pid"
	while kill -0 "$pid" 2>/dev/null; do sleep 0.1; done
	[ -n "$2" ] && sleep "$2"
	$TMUX start-server || fail "restart failed"
	sleep 1
}

$TMUX new -d -s one -x 80 -y 24 || exit 1
[ "$($TMUX display -p '#{server_resumable}')" = 1 ] || fail "not resumable"
$TMUX send -t one 'seq 1 500' Enter
$TMUX neww -t one -n two 'cat'
$TMUX split -t one:two -h 'sleep 3; exit 7'
$TMUX set -t one:two remain-on-exit off
$TMUX new -d -s other -t one
$TMUX set -t one @user value
$TMUX set-buffer -b buf 'some data'
sleep 2

before=$($TMUX lsp -a -F '#{session_name} #{pane_id} #{window_id} #{pane_pid}' |
    grep -v ' %2 ' | sort)
hist=$($TMUX capture-pane -p -S - -t one:0 | grep -c .)
catpid=$($TMUX display -p -t one:two.0 '#{pane_pid}')

# The second pane in window two exits while there is no server.
crash 9 3

after=$($TMUX lsp -a -F '#{session_name} #{pane_id} #{window_id} #{pane_pid}' |
    grep -v ' %2 ' | sort)
[ "$before" = "$after" ] || fail "panes differ: $before / $after"
[ "$($TMUX capture-pane -p -S - -t one:0 | grep -c .)" = "$hist" ] ||
	fail "history differs"
kill -0 "$catpid" || fail "program died"
[ "$($TMUX show -v -t one @user)" = value ] || fail "option lost"
[ "$($TMUX show-buffer -b buf)" = "some data" ] || fail "buffer lost"
[ "$($TMUX display -p -t one:two.1 '#{pane_dead}')" = 1 ] ||
	fail "exited pane not shown dead"
[ "$($TMUX display -p -t other '#{session_group}')" = one ] ||
	fail "group lost"

# Input still reaches the program after resuming.
$TMUX send -t one:two.0 'hello' Enter
sleep 0.5
$TMUX capture-pane -p -t one:two.0 | grep -q hello || fail "no output"

crash SEGV
kill -0 "$catpid" || fail "program died after second crash"

# A restore that never finished probably crashed the server: the next one
# rescues the programs from the holders instead of starting empty.
D=$TMUX_TMPDIR/tmux-$(id -u)/test.d
pid=$($TMUX display -p '#{pid}')
n=$($TMUX lsp -a -F '#{pane_id} #{pane_dead}' | sort -u | grep -c ' 0$')
kill -KILL "$pid"
while kill -0 "$pid" 2>/dev/null; do sleep 0.1; done
mv "$D/state" "$D/state.restoring" || fail "no state to fake a failed restore"
$TMUX start-server || fail "restart after a failed restore failed"
sleep 1
[ "$($TMUX ls -F '#{session_name}')" = rescued ] || fail "not rescued"
[ "$($TMUX lsp -a -F '#{pane_id} #{pane_dead}' | sort -u | grep -c ' 0$')" = "$n" ] ||
	fail "panes missing after rescue"
[ -e "$D/state.failed" ] || fail "failed state not kept"
kill -0 "$catpid" || fail "program died in the rescue"

# A clean exit releases holders and the program gets SIGHUP.
$TMUX kill-server
sleep 0.5
kill -0 "$catpid" 2>/dev/null && fail "program survived kill-server"
[ -e "$TMUX_TMPDIR/tmux-$(id -u)/test.d/state" ] && fail "state left behind"
[ -e "$TMUX_TMPDIR/tmux-$(id -u)/test.d" ] && fail "state directory left behind"

exit 0
