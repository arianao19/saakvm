#!/bin/sh
# Server/client end to end on one host: server on :1 (1024x768), client "right"
# on :2 (800x600) at 1,0 and client "up" on :3 (640x480) at 0,-1. Needs Xvfb,
# xterm, xdotool and ./saakvm built with `make x11`.
cd "$(dirname "$0")/../.." || exit 1
rm -f /tmp/out2 /tmp/out3 k ; ./saakvm keygen k >/dev/null
Xvfb :1 -screen 0 1024x768x24 >/dev/null 2>&1 & X1=$!
Xvfb :2 -screen 0 800x600x24 >/dev/null 2>&1 & X2=$!
Xvfb :3 -screen 0 640x480x24 >/dev/null 2>&1 & X3=$!
sleep 2
DISPLAY=:2 xterm -geometry 120x50+0+0 -e sh -c 'cat > /tmp/out2' & T2=$!
DISPLAY=:3 xterm -geometry 100x40+0+0 -e sh -c 'cat > /tmp/out3' & T3=$!
sleep 2
DISPLAY=:1 ./saakvm run -f /dev/null -m server -l 24811 -k k -s 'right 1 0' -s 'up 0 -1' 2>/tmp/srv.err & S=$!
sleep 1
DISPLAY=:2 ./saakvm run -f /dev/null -m client -c 127.0.0.1:24811 -k k -n right 2>/tmp/c2.err & C2=$!
DISPLAY=:3 ./saakvm run -f /dev/null -m client -c 127.0.0.1:24811 -k k -n up 2>/tmp/c3.err & C3=$!
sleep 2
pos() { DISPLAY=$1 xdotool getmouselocation | cut -d' ' -f1,2; }

printf 'from server' | DISPLAY=:1 xclip -i -selection clipboard
# 1. right edge of the server -> left edge of "right", same relative height
DISPLAY=:1 xdotool mousemove 1000 300; sleep 0.3
DISPLAY=:1 xdotool mousemove_relative 40 0; sleep 0.5
echo "right after crossing: $(pos :2)   (expect x:0 y:234)"
DISPLAY=:1 xdotool mousemove_relative 100 50; sleep 0.3
echo "right after +100,+50: $(pos :2)   (expect x:100 y:284)"
DISPLAY=:1 xdotool type --delay 20 'on right'; DISPLAY=:1 xdotool key Return; sleep 0.5

# 1b. clipboard follows the pointer: server text was pushed on entry; text copied here goes back
echo "right clipboard: $(DISPLAY=:2 xclip -o -selection clipboard 2>&1)   (expect from server)"
printf 'from right\nline 2' | DISPLAY=:2 xclip -i -selection clipboard; sleep 0.3

# 2. back across the left edge of "right" -> server's right edge
DISPLAY=:1 xdotool mousemove_relative -- -150 0; sleep 0.5
echo "server after return: $(pos :1)   (expect x:1023 y:~363)"
echo "server clipboard: $(DISPLAY=:1 xclip -o -selection clipboard 2>&1 | od -c | head -1)   (expect from right \n line 2)"

# 3. top edge of the server -> bottom of "up"
DISPLAY=:1 xdotool mousemove 512 2; sleep 0.2
DISPLAY=:1 xdotool mousemove_relative -- 0 -10; sleep 0.5
echo "up after crossing: $(pos :3)   (expect x:320 y:479)"
DISPLAY=:1 xdotool type --delay 20 'on up'; DISPLAY=:1 xdotool key Return; sleep 0.5

# 4. F8 returns to the server; local typing stays local
DISPLAY=:1 xdotool key F8; sleep 0.3
DISPLAY=:1 xdotool type 'local'; sleep 0.3
# 5. kill a client: the server drops it, the edge then blocks
kill $C2; sleep 6
DISPLAY=:1 xdotool mousemove 1000 300; sleep 0.2
DISPLAY=:1 xdotool mousemove_relative 40 0; sleep 0.5
echo "server with right gone: $(pos :1)   (expect x:1023, still local)"
DISPLAY=:1 xdotool key F12; sleep 1
kill -0 $S 2>/dev/null && echo "server still running" || echo "server exited on F12"
kill $C3 $T2 $T3 $X1 $X2 $X3 2>/dev/null; sleep 1
printf 'out2: '; od -c /tmp/out2 | head -2
printf 'out3: '; od -c /tmp/out3 | head -2
echo '--- server'; cat /tmp/srv.err; echo '--- right'; cat /tmp/c2.err; echo '--- up'; cat /tmp/c3.err
