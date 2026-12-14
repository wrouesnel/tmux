#!/bin/sh

# server-restart replaces the server process and keeps all panes.

PATH=/bin:/usr/bin
TERM=screen

[ -z "$TEST_TMUX" ] && TEST_TMUX=$(readlink -f ../tmux)

TMUX_TMPDIR=$(mktemp -d)
export TMUX_TMPDIR
unset TMUX TMUX_PANE
TMUX="$TEST_TMUX -Ltest -f/dev/null"
# Pane holders outlive their server by design, so a test that stops after
# a crash would leave them running: end any under this test's directory.
trap '$TMUX kill-server 2>/dev/null; pkill -f -- "--pane-holder .* $TMUX_TMPDIR/" 2>/dev/null;
    rm -rf "$TMUX_TMPDIR"' 0 1 2 15

fail() {
	echo "resumable-restart: $*" >&2
	exit 1
}

$TMUX new -d -s one -x 80 -y 24 'cat' || exit 1
$TMUX send -t one 'restart-me' Enter
$TMUX split -t one
sleep 1
old=$($TMUX display -p '#{pid}')
catpid=$($TMUX display -p -t one.0 '#{pane_pid}')
panes=$($TMUX lsp -a -F '#{pane_id} #{pane_pid}')

$TMUX server-restart || fail "server-restart failed"
i=0
while [ $i -lt 50 ]; do
	new=$($TMUX display -p '#{pid}' 2>/dev/null)
	[ -n "$new" ] && [ "$new" != "$old" ] && break
	sleep 0.1
	i=$((i + 1))
done
[ -n "$new" ] && [ "$new" != "$old" ] || fail "server did not restart"
sleep 0.5

[ "$($TMUX lsp -a -F '#{pane_id} #{pane_pid}')" = "$panes" ] ||
	fail "panes differ"
kill -0 "$catpid" || fail "program died"
$TMUX capture-pane -p -t one.0 | grep -q restart-me || fail "screen lost"

exit 0
