#!/bin/sh
# Wind emits main(void). The native entry point passes the original argv on to Wind.
set -eu
exec "${CC:-cc}" -Dmain=wind_main "$@" $(pkg-config --libs gtk+-3.0 gstreamer-1.0 gstreamer-video-1.0) -lm
