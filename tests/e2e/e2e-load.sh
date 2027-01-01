#!/bin/sh
# 200 clients in a row to the right of the server (c1 at 1,0 ... c200 at 200,0),
# all injecting into one Xvfb. Checks every client connects, the pointer walks
# c1 -> c5 and back, and the server stays idle. Needs ./saakvm from `make x11`.
cd "$(dirname "$0")/../.." 2>/dev/null || exit 1
N=${N:-200}
rm -f k; ./saakvm keygen k >/dev/null
Xvfb :1 -screen 0 1024x768x24 >/dev/null 2>&1 & X1=$!
Xvfb :2 -screen 0 800x600x24 -maxclients 512 >/dev/null 2>&1 & X2=$!
sleep 2
set --
i=1; while [ $i -le $N ]; do set -- "$@" -s "c$i $i 0"; i=$((i + 1)); done
DISPLAY=:1 ./saakvm run -f /dev/null -m server -l 24812 -k k "$@" 2>/tmp/srv.err & S=$!
sleep 1
start=$(date +%s)
i=1; while [ $i -le $N ]; do
    DISPLAY=:2 ./saakvm run -f /dev/null -m client -c 127.0.0.1:24812 -k k -n "c$i" 2>/dev/null &
    i=$((i + 1))
done
until [ "$(grep -c ' connected ' /tmp/srv.err)" -ge $N ] || [ $(($(date +%s) - start)) -gt 60 ]; do sleep 1; done
echo "connected: $(grep -c ' connected ' /tmp/srv.err)/$N in $(($(date +%s) - start)) s"
sleep 3
echo "server idle with $N clients (pid cpu% rss KB): $(ps -o pid=,pcpu=,rss= -p $S)"
DISPLAY=:1 xdotool mousemove 1000 300; sleep 0.3
DISPLAY=:1 xdotool mousemove_relative 40 0; sleep 0.3
k=1; while [ $k -lt 5 ]; do DISPLAY=:1 xdotool mousemove_relative 900 0; sleep 0.3; k=$((k + 1)); done
DISPLAY=:1 xdotool mousemove_relative -- -10 0; sleep 0.3
# The X11 backend parks the server pointer at the centre, so Xvfb clamps each 900 px move to
# about 511: four moves cross twice, and the last -10 steps back from c3 to c2.
echo "walk right: $(grep 'pointer on' /tmp/srv.err | tr '\n' ' ')  (expect c1 c2 c3 c2)"
# c3, left last, put the pointer that all clients share at y 300: one more move shows c2's place.
DISPLAY=:1 xdotool mousemove_relative 0 1; sleep 0.3
echo "client pointer: $(DISPLAY=:2 xdotool getmouselocation | cut -d' ' -f1,2)   (expect x:799 y:235 on c2)"
k=0; while [ $k -lt 5 ]; do DISPLAY=:1 xdotool mousemove_relative -- -900 0; sleep 0.3; k=$((k + 1)); done
echo "after walking back: $(grep 'pointer on' /tmp/srv.err | tail -1)"
ps -o pcpu=,rss= -p $S | awk '{print "server after walk: cpu% " $1 ", rss KB " $2}'
grep -c 'left' /tmp/srv.err | sed 's/^/clients dropped: /'
DISPLAY=:1 xdotool key F12; sleep 1
pkill -f 'saakvm run -f /dev/null -m client' ; kill $X1 $X2 2>/dev/null
