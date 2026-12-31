#!/bin/sh
# Screens that change size while connected: server on :1, client "right" on :2, both resized
# with xrandr. Needs Xvfb, xterm, xdotool, xrandr and ./saakvm built with `make x11`.
# SERVER and CLIENT name other binaries, as of an older version.
cd "$(dirname "$0")/../.." || exit 1
server=${SERVER:-./saakvm} client=${CLIENT:-./saakvm} dir=$(mktemp -d) bad=0
"$client" keygen "$dir/k" >/dev/null
Xvfb :1 -screen 0 1600x1200x24 -noreset >/dev/null 2>&1 & X1=$!
Xvfb :2 -screen 0 1600x1200x24 -noreset >/dev/null 2>&1 & X2=$!
sleep 2
# The output keeps its mode, about which xrandr complains; the size of the screen changes all the same.
size() { DISPLAY=$1 xrandr --fb "$2" 2>/dev/null; }
size :1 1024x768; size :2 800x600
DISPLAY=:2 xterm -geometry 120x50+0+0 -e sh -c "stty -icanon; cat > $dir/typed" & T=$!
sleep 2
DISPLAY=:1 "$server" run -f /dev/null -m server -l 24811 -k "$dir/k" -s 'right 1 0' 2>"$dir/srv" & S=$!
sleep 1
DISPLAY=:2 "$client" run -f /dev/null -m client -c 127.0.0.1:24811 -k "$dir/k" -n right 2>"$dir/cl" & C=$!
sleep 2
at() { DISPLAY=$1 xdotool getmouselocation | cut -d' ' -f1,2; }
on() { DISPLAY=:1 xdotool "$@"; sleep 0.3; }
expect() { echo "$1: $2 (expect $3)"; [ "$2" = "$3" ] || bad=1; }
home() { on key F8; }

# The server grows: its old edge is no edge any more, the new one is.
size :1 1400x900; sleep 2.5
on mousemove 1010 450; on mousemove_relative 100 0
expect 'past the old edge' "$(at :1)" 'x:1110 y:450'
on mousemove 1390 450; on mousemove_relative 40 0
expect 'over the new edge' "$(at :2)" 'x:0 y:300'
home
# It shrinks: the edge comes nearer.
size :1 900x700; sleep 2.5
on mousemove 890 350; on mousemove_relative 40 0
expect 'over the nearer edge' "$(at :2)" 'x:0 y:300'

# The client grows with the pointer there and a key held. An old peer reconnects instead.
on mousemove_relative 200 50; on keydown a
size :2 1500x1000; sleep 6
on keyup a
n=$(wc -c < "$dir/typed"); sleep 1; echo "keys typed: $n"; [ "$n" -gt 0 ] || bad=1
expect 'key after its release' "$(($(wc -c < "$dir/typed") - n)) more" '0 more'
home
on mousemove 890 350; on mousemove_relative 40 0
expect 'entry at the same height' "$(at :2)" 'x:0 y:500'
on mousemove_relative 400 0; on mousemove_relative 400 0; on mousemove_relative 400 0
on mousemove_relative 200 0
expect 'where the old size ended' "$(at :2)" 'x:1400 y:500'

on key F12
kill $C $S $T 2>/dev/null; sleep 1; kill $X1 $X2
echo '--- server'; cat "$dir/srv"; echo '--- client'; cat "$dir/cl"
rm -r "$dir"
exit $bad
