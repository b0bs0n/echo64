#!/bin/sh
# Runtime compatibility link on overlayfs for echod's hardcoded /usr/local/bin/techo5-librespot
# path, and strip default Avahi static service files so echod owns mDNS advertisement.
rm -f /etc/avahi/services/*.service 2>/dev/null || true
mkdir -p /usr/local/bin
ln -sfn /usr/bin/techo5-librespot /usr/local/bin/techo5-librespot
