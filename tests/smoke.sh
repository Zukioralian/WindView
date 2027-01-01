#!/bin/sh
# Build and run the C smoke test under a virtual X server.
# Needs gtk+-3.0 and gstreamer-1.0 dev packages, the gtksink plugin
# (gstreamer1.0-gtk3), gst-launch-1.0 and Xvfb. The Wind compiler is
# not needed: tests/smoke.c calls the same wind-gtk and media
# functions ui.wnd and player.wnd call.
set -eu
cd "$(dirname "$0")/.."
WIND_GTK_DIR=${WIND_GTK_DIR:-../wind-gtk}
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

gcc -O2 -Wall -Wextra -Werror \
    $(pkg-config --cflags gtk+-3.0 gstreamer-1.0) \
    -I"$WIND_GTK_DIR/native" \
    tests/smoke.c native/windview.c "$WIND_GTK_DIR/native/wind_gtk.c" \
    -o "$WORK/smoke" \
    $(pkg-config --libs gtk+-3.0 gstreamer-1.0)

python3 - "$WORK" <<'PY'
import struct, sys, zlib
work = sys.argv[1]
def chunk(t, d):
    return struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d) & 0xffffffff)
raw = b''.join(b'\x00' + b'\xff\x00\x00' * 64 for _ in range(48))
png = (b'\x89PNG\r\n\x1a\n'
       + chunk(b'IHDR', struct.pack('>IIBBBBB', 64, 48, 8, 2, 0, 0, 0))
       + chunk(b'IDAT', zlib.compress(raw)) + chunk(b'IEND', b''))
open(work + '/pic.png', 'wb').write(png)
# A one-cue .srt is too small for GStreamer's typefind, so write
# enough cues for subparse to be picked up.
with open(work + '/clip.srt', 'w') as f:
    for i in range(60):
        text = 'hello subtitles' if i < 5 else 'line %d' % (i + 1)
        f.write('%d\n00:%02d:%02d,000 --> 00:%02d:%02d,900\n%s\n\n'
                % (i + 1, i // 60, i % 60, i // 60, i % 60, text))
open(work + '/broken.mp4', 'wb').write(b'not a video')
PY

gst-launch-1.0 -q videotestsrc num-buffers=150 pattern=ball \
    ! video/x-raw,width=320,height=240,framerate=30/1 \
    ! vp8enc deadline=1 ! webmmux ! filesink location="$WORK/clip.webm"

cd "$WORK"
if [ -n "${DISPLAY:-}" ]; then
    ./smoke pic.png clip.webm broken.mp4
else
    xvfb-run -a ./smoke pic.png clip.webm broken.mp4
fi
