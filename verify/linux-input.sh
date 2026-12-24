#!/bin/sh
# Linux desktop input check: the Wayland app under headless sway (pixman), driven by wtype virtual keyboards.
# Run inside the aer-linux container from the build folder, with sway wtype grim installed; screenshots go to /out.
# Each wtype call adds and removes a keyboard, so this also checks the app picks up a keyboard that comes back.
# Not covered: pointer clicks (headless sway has no pointer device to keep between wlrctl calls).
set -u
B=$PWD
export XDG_RUNTIME_DIR=/tmp/xdg; mkdir -p -m 700 $XDG_RUNTIME_DIR
printf 'output HEADLESS-1 resolution 1200x800\ndefault_border none\nseat seat0 hide_cursor 0\n' > /tmp/sway.conf
WLR_BACKENDS=headless WLR_LIBINPUT_NO_DEVICES=1 WLR_RENDERER=pixman sway -c /tmp/sway.conf >/tmp/sway.log 2>&1 &
sleep 3; export WAYLAND_DISPLAY=$(ls $XDG_RUNTIME_DIR | grep '^wayland-[0-9]*$' | head -1); echo "display: $WAYLAND_DISPLAY"
export AER_AI_STATE=/tmp/st AA_FAKE_AGENT=$B/aer-ai-fake-agent AER_AI_OFFLINE=1 HOME=/tmp/home; mkdir -p /tmp/st /tmp/home /tmp/p
(cd /tmp/p && git init -q && echo hi > README && git add . && git -c user.name=t -c user.email=t@e commit -qm i)
$B/aer-ai host serve >/tmp/host.log 2>&1 & sleep 1
$B/aer-ai call session.open '{"cwd":"/tmp/p","agent":"fixture","fixture_scenario":"ask","prompt":"Pick one","title":"Linux question","mode":"ask"}' | cut -c1-40
$B/aer-ai-app >/tmp/app.log 2>&1 & sleep 3
grim /out/l1.png
st() { $B/aer-ai call session.list '{}' | grep -o '"title":"Linux question"[^}]*"state":"[^"]*"' | grep -o '"state":"[^"]*"'; }
echo "before: $(st)"
wtype -s 800 2; sleep 2                       # the second choice, by keyboard
echo "after key 2: $(st)"
grim /out/l2.png
wtype -s 800 'Also add a NOTICE file' -k Return; sleep 2   # typed into the composer and sent
echo "after typing: $(st)"
$B/aer-ai call session.list '{}' | grep -c 'Linux question'
grim /out/l3.png
grim /out/l4.png

