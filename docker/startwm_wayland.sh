#!/usr/bin/env bash
set -euo pipefail
if [[ ! -d /tmp/.X11-unix ]]; then
    install -d -m 1777 /tmp/.X11-unix
fi
# A recreated container has a new hostname; Chromium's persistent profile
# can retain singleton symlinks from the previous container or a failed start.
if ! pgrep -u "$(id -u)" -f '^/usr/lib/chromium/chromium( |$)' >/dev/null; then
    rm -f "${HOME}/.config/chromium/SingletonLock" \
        "${HOME}/.config/chromium/SingletonSocket" \
        "${HOME}/.config/chromium/SingletonCookie"
fi
if ! pgrep -u "$(id -u)" -x chrome >/dev/null; then
    rm -f "${HOME}/.config/google-chrome/SingletonLock" \
        "${HOME}/.config/google-chrome/SingletonSocket" \
        "${HOME}/.config/google-chrome/SingletonCookie"
fi
selkies-proot prepare
export CUTEFISH_HOST_WAYLAND=wayland-1 CUTEFISH_WEBTOP=1
export XDG_CURRENT_DESKTOP=Cutefish XDG_SESSION_TYPE=wayland
export WAYLAND_DISPLAY=cutefish-0
# Selkies owns the outer socket and PulseAudio server. Cutefish owns its
# nested session bus, Wayland socket and on-demand Xwayland for legacy apps.
unset DISPLAY XAUTHORITY WAYLAND_SOCKET
exec dbus-run-session -- /usr/bin/cutefish-wayland-session
