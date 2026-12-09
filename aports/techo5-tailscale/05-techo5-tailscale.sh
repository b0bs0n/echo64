#!/bin/sh
# Runtime compatibility link on overlayfs for /usr/local/bin/tailscaled.
mkdir -p /usr/local/bin
ln -sfn /usr/bin/tailscaled /usr/local/bin/tailscaled
