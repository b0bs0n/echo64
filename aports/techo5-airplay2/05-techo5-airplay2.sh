#!/bin/sh
# Runtime compatibility links on overlayfs for echod's hardcoded /usr/local/bin/techo5-* paths,
# and strip default Avahi static service files so echod owns mDNS advertisement.
rm -f /etc/avahi/services/*.service 2>/dev/null || true
mkdir -p /usr/local/bin
ln -sfn /usr/bin/techo5-shairport-sync /usr/local/bin/techo5-shairport-sync
ln -sfn /usr/bin/techo5-nqptp /usr/local/bin/techo5-nqptp
