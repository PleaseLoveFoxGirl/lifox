#!/bin/bash
# LightDM adds Xorg VT options even when the selected server is Xvfb.
set -euo pipefail
args=()
while (($#)); do
    case "$1" in
        -seat)
            if (($# < 2)); then
                printf '%s\n' '-seat requires a value' >&2
                exit 64
            fi
            shift 2
            ;;
        -novtswitch)
            shift
            ;;
        *)
            if [[ $1 =~ ^vt[0-9]+$ ]]; then
                shift
            else
                args+=("$1")
                shift
            fi
            ;;
    esac
done
exec "${LIFOX_XVFB:-/usr/bin/Xvfb}" "${args[@]}"
