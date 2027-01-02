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
# Minimal JPEG carrying only an EXIF APP1 segment: the parser reads
# the segment, it does not need image data.
import struct as st
def entry(tag, typ, count, value4):
    return st.pack('<HHI', tag, typ, count) + value4
def inline_str(text):
    raw = text.encode() + b'\x00'
    return raw.ljust(4, b'\x00')[:4], len(raw)
# TIFF layout: header 8, IFD0 at 8 (5 entries), strings, ExifIFD, rationals.
make = b'TestCam\x00'
model = b'TestCam X100\x00'
date = b'2026:12:31 23:59:58\x00'
ifd0_off = 8
ifd0_size = 2 + 5 * 12 + 4
str_off = ifd0_off + ifd0_size
make_off = str_off
model_off = make_off + len(make)
date_off = model_off + len(model)
exif_off = date_off + len(date)
exif_size = 2 + 5 * 12 + 4
rat_off = exif_off + exif_size
tiff = b'II' + st.pack('<HI', 42, ifd0_off)
tiff += st.pack('<H', 5)
tiff += entry(0x010F, 2, len(make), st.pack('<I', make_off))
tiff += entry(0x0110, 2, len(model), st.pack('<I', model_off))
tiff += entry(0x0112, 3, 1, st.pack('<H', 6) + b'\x00\x00')
tiff += entry(0x0132, 2, len(date), st.pack('<I', date_off))
tiff += entry(0x8769, 4, 1, st.pack('<I', exif_off))
tiff += st.pack('<I', 0)
tiff += make + model + date
tiff += st.pack('<H', 5)
tiff += entry(0x829A, 5, 1, st.pack('<I', rat_off))
tiff += entry(0x829D, 5, 1, st.pack('<I', rat_off + 8))
tiff += entry(0x8827, 3, 1, st.pack('<H', 200) + b'\x00\x00')
tiff += entry(0x9003, 2, len(date), st.pack('<I', date_off))
tiff += entry(0x920A, 5, 1, st.pack('<I', rat_off + 16))
tiff += st.pack('<I', 0)
tiff += st.pack('<II', 1, 125) + st.pack('<II', 28, 10) + st.pack('<II', 50, 1)
app1 = b'Exif\x00\x00' + tiff
jpeg = b'\xff\xd8\xff\xe1' + st.pack('>H', len(app1) + 2) + app1 + b'\xff\xd9'
open(work + '/exif.jpg', 'wb').write(jpeg)
PY

gst-launch-1.0 -q videotestsrc num-buffers=150 pattern=ball \
    ! video/x-raw,width=320,height=240,framerate=30/1 \
    ! vp8enc deadline=1 ! webmmux ! filesink location="$WORK/clip.webm"

cd "$WORK"
# Keep the trash test inside the work dir.
export XDG_DATA_HOME="$WORK/data"
mkdir -p "$XDG_DATA_HOME"
if [ -n "${DISPLAY:-}" ]; then
    ./smoke pic.png clip.webm broken.mp4
else
    xvfb-run -a ./smoke pic.png clip.webm broken.mp4
fi
