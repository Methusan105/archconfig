#!/bin/sh
# The X11 Qt platform is required: the clicker reads global hotkeys and the
# trigger key through pynput, which is X only. The keys and clicks it sends
# are injected through /dev/uinput, so they reach Wayland and XWayland windows.
export QT_QPA_PLATFORM=xcb
exec python3 /usr/share/mouse-keyboard-clicker/main.pyw "$@"
