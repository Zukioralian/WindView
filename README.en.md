[Русский](README.md)

# WindView

A photo and video viewer in Wind and GStreamer. The window, HUD and tray are built on [wind-gtk](https://github.com/Wind-Enjoyers/wind-gtk); a small native bridge draws the photo and the video.

## Dependencies

Builds for Linux x86_64 with glibc:

- Wind 4.1.0 (`wind`, `wndpkg`), `bubblewrap`, `binutils`
- `gcc`, `make`
- `gtk+-3.0`, `gstreamer-1.0`
- a wind-gtk checkout next to this repository (`../wind-gtk`, or set `WIND_GTK_DIR`)
- for video: the gtksink plugin (`gstreamer1.0-gtk3` on Debian and Ubuntu) plus the usual GStreamer plugins for formats and subtitles

## Build and run

```sh
make check
make
make smoke
./windview path/to/file
./windview path/to/folder
./windview video.mp4 --sub video.srt
```

`make smoke` builds the C test in `tests/` and runs it under Xvfb: opening a photo and a video, pause, seek, subtitles next to the video, and the error for a broken file. It does not need the Wind compiler.

Video goes through gtksink, which renders into a plain GTK widget. The same build therefore shows video on X11 and in a pure Wayland session.

Pass a folder and WindView collects every photo and video in it, sorts them by name and opens the first file. Left and right arrows move through the list and wrap around. Open a single file and the list is built from the photos and videos next to it in the same folder.

## Controls

- Space / Enter: pause or play the video
- Left / right arrows: switch files, or seek 5 seconds
- Up / down arrows: volume
- `+` / `-` / mouse wheel: zoom the photo, `0` resets zoom and rotation
- `r` / `R`: rotate the photo 90 degrees right and left
- `[` / `]`: video speed 0.5x, 0.75x, 1x, 1.25x, 1.5x, 2x; the current speed shows in the HUD and the window title
- `,` / `.`: one frame back or forward, the video pauses
- `g`: thumbnail grid of the folder, click to open. The grid holds the first 200 files
- `h`: recent files, the list pops up at its tray button
- `i`: file data and EXIF: camera, date, exposure, aperture, ISO, focal length. EXIF orientation is applied on open by itself
- `p`: slideshow, next photo after 3 seconds
- `s`: save the current frame as PNG into the pictures folder, `c`: copy the file path
- `Delete`: move the file to the system trash and go to the next one
- `f`: fullscreen, `o`: open a file, `m`: mute, `Esc`: close the grid or panel, otherwise quit
- a file can be dropped onto the window

## Playback position

Video positions and the last opened folder are saved in `state.json`:

- `$XDG_STATE_HOME/windview/state.json` if `XDG_STATE_HOME` is set
- otherwise `~/.local/state/windview/state.json`

The position is written on close, when you move to another file, and every few seconds while playing. Reopen a video and it continues where you left it. Start WindView with no arguments and it opens the first file from the last folder. The open dialog also starts in the last folder. The same `state.json` holds the recent files, the last 20.

## Subtitles

Subtitles come from `--sub FILE`, or automatically: a file next to the video with the same name and a `.srt` or `.vtt` extension. `playbin` loads it into `subparse` after the demuxer and draws it over the video.

> [!NOTE]
> Experimental project. It may not work reliably.

## Photo formats

Photos go through gdk-pixbuf, so the format set depends on the loaders installed on the system. PNG, JPEG, GIF, BMP, TIFF and WebP are usually there. HEIC, HEIF and AVIF open only when a gdk-pixbuf loader for them is installed, the packages are usually `libheif` and `libavif` with their pixbuf loader. Without a loader WindView shows an error saying so instead of a black screen.
