#!/bin/sh
# Runtime compatibility link on overlayfs for /usr/local/bin/techo5-aec.
mkdir -p /usr/local/bin
ln -sfn /usr/bin/techo5-aec /usr/local/bin/techo5-aec
