#!/bin/bash

set -e -u

DISCON_CORECTLPAT=${DISCON_CORECTLPAT:-""}

usage() {
    echo "usage: $0"
    echo "Clear all xwords core files, based on env variables determining where they are"
    }

if [ -n "$DISCON_CORECTLPAT" ]; then
    echo "using DISCON_CORECTLPAT"
    sudo rm -rf /var/lib/systemd/coredump/core.*${DISCON_CORECTLPAT}*.*
    sudo journalctl --rotate
    sudo journalctl --vacuum-time=1s
    sudo systemd-tmpfiles --clean /usr/lib/tmpfiles.d/systemd.conf

    # sudo rm -f $(coredumpctl list --json=short | jq -r '.[] | select(.comm | test("python")) | .corefile // empty')
else
    echo "DISCON_CORECTLPAT not set"
fi
