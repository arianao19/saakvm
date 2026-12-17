#!/bin/sh
# Wayland end to end against a real compositor: mutter, headless. Two directions:
#   capture: saakvm server on mutter (InputCapture portal) -> client on Xvfb
#   inject:  saakvm server on Xvfb -> client on mutter (RemoteDesktop portal, libei)
# portal.py stands in for xdg-desktop-portal so that no consent dialog is needed.
# Needs mutter 45+, libei, liboeffis, python3-gi, Xvfb, xev, xdotool, wev, and a machine
# without a writable /dev/uinput or /dev/input (else saakvm uses kernel input instead).
# Run from the source tree:  dbus-run-session sh tests/wayland/run.sh
cd "$(dirname "$0")/../.." || exit 1
T=$(mktemp -d) || exit 1
export XDG_RUNTIME_DIR=$T XDG_SESSION_TYPE=wayland XDG_CURRENT_DESKTOP=GNOME
fail=0 pids=
check() { if eval "$2"; then echo "pass: $1"; else echo "FAIL: $1"; fail=1; fi; }
spawn() { "$@" </dev/null & pids="$pids $!"; }
trap 'kill $pids 2>/dev/null; rm -rf "$T"' EXIT

make -s evdev && mv saakvm "$T/saakvm-wayland" && make -s x11 && mv saakvm "$T/saakvm-x11" || exit 1
"$T/saakvm-x11" keygen "$T/key" >/dev/null || exit 1
spawn mutter --headless --wayland --no-x11 --virtual-monitor 1024x768 --wayland-display wl-saakvm
spawn python3 tests/wayland/portal.py
spawn Xvfb :57 -screen 0 1024x768x24
sleep 4
export WAYLAND_DISPLAY=wl-saakvm SAAKVM_SCREEN=1024x768

echo '--- capture: mutter server, X11 client'
spawn env DISPLAY=:57 sh -c 'exec xev -root -event keyboard -event button > '"$T/xev"
spawn sh -c "exec '$T/saakvm-wayland' run -f /dev/null -m server -l 24857 -k '$T/key' -s 'x 1 0' 2> '$T/server'"
sleep 2
spawn env DISPLAY=:57 "$T/saakvm-x11" run -f /dev/null -m client -c 127.0.0.1:24857 -k "$T/key" -n x
sleep 2
python3 tests/wayland/drive.py
sleep 1
keys=$(awk '/^KeyPress/ { p = 1 } p && match($0, /keysym 0x[0-9a-f]+, [^)]*/) {
    k = substr($0, RSTART, RLENGTH); sub(/.*, /, "", k); printf "%s ", k; p = 0 }' "$T/xev")
check 'the client typed a, Shift, B, d' '[ "$keys" = "a Shift_L B d " ]'
check 'the client got the click' 'grep -q "button 1," "$T/xev"'
check 'the server crossed three times and came home twice' \
    '[ "$(grep -c "pointer on x" "$T/server")" = 3 ] && [ "$(grep -c "pointer on server" "$T/server")" = 2 ]'
kill $pids 2>/dev/null; pids=
spawn mutter --headless --wayland --no-x11 --virtual-monitor 1024x768 --wayland-display wl-saakvm
spawn python3 tests/wayland/portal.py
spawn Xvfb :57 -screen 0 1024x768x24
sleep 4

echo '--- inject: X11 server, mutter client'
spawn sh -c "exec stdbuf -oL wev -f wl_keyboard:key -f wl_pointer:button > '$T/wev'"
spawn env DISPLAY=:57 "$T/saakvm-x11" run -f /dev/null -m server -l 24858 -k "$T/key" -s 'w 1 0'
spawn sh -c "exec '$T/saakvm-wayland' run -f /dev/null -m client -c 127.0.0.1:24858 -k '$T/key' -n w 2> '$T/client'"
sleep 3
export DISPLAY=:57
xdotool mousemove 1000 300 && sleep 0.3 && xdotool mousemove_relative 40 0 && sleep 0.5
xdotool mousemove_relative 400 0 && sleep 0.3 && xdotool type --delay 30 'ab' && xdotool click 1 && sleep 0.3
xdotool mousemove_relative -- -2000 0 && sleep 0.5 && xdotool type 'c' && sleep 0.5
check 'the client injected through libei' 'grep -q "Injecting through libei" "$T/client"'
check 'mutter got a, b and no c' \
    '[ "$(grep -o "key: [0-9]*; state: 1" "$T/wev" | tr "\n" " ")" = "key: 38; state: 1 key: 56; state: 1 " ]'
check 'mutter got the click' 'grep -q "button: 272 (left), state: 1" "$T/wev"'
[ $fail = 0 ] || { echo '--- server'; cat "$T/server"; echo '--- client'; cat "$T/client"; }
exit $fail
