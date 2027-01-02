#ifndef WINDVIEW_H
#define WINDVIEW_H

/* Media bridge between Wind and GStreamer. The window, HUD, tray and
   dialogs live in Wind code on wind-gtk; this bridge only owns what
   wind-gtk cannot do: the photo surface (zoom/pan/rotate), the
   gtksink video widget, playback, files and state.json writing.
   All entry points are simple C types so Wind manual bindings can
   call them. */

/* Media kind */
#define WV_IMAGE 0
#define WV_VIDEO 1

/* Event codes returned by vw_media_pump. Window, key, tray, slider,
   scroll and dialog events come from wind-gtk instead. */
#define MV_NONE      0
#define MV_CLICK     3  /* a0 = button (1 left), on the media surface */
#define MV_DRAG      5  /* a0..a1 = dx,dy in screen px */
#define MV_MEDIA_END 7
#define MV_MEDIA_ERR 8
#define MV_FILE      9  /* dropped file: vw_dropped() */
#define MV_MOTION    10 /* a0 = 1 entered, 0 left */

#ifdef __cplusplus
extern "C" {
#endif

/* lifecycle: call vw_init_media after wg_init, vw_attach_stage once
   the wind-gtk overlay named "wv-stage" exists */
void        vw_init_media(void);
int         vw_attach_stage(void);  /* 1 if the media surface joined the window */
void        vw_media_show(void);    /* show photo or video surface per mode */
int         vw_media_pump(void);
int         vw_shot(const char *path);
const char *vw_last_error(void);    /* last open/playback error, "" if none */
const char *vw_video_sink(void);    /* video sink in use, "gtksink" */
int         vw_event_arg(void);
int         vw_event_arg2(void);
void        vw_shutdown(void);

/* Process arguments captured before the Wind entry point runs. */
int         vw_argc(void);
const char *vw_arg(int i);

/* files and navigation */
int         vw_is_image(const char *path);
int         vw_is_video(const char *path);
int         vw_scan(const char *dir);
const char *vw_list(int i);
int         vw_find(const char *path);
const char *vw_dir(const char *path);
const char *vw_base(const char *path);
const char *vw_canon(const char *path);
int         vw_is_dir(const char *path);
const char *vw_dropped(void);       /* last drag-and-drop file */

/* media */
int         vw_show_image(const char *path);
int         vw_play(const char *path);
void        vw_toggle(void);
void        vw_seek_frac(double f);
void        vw_seek_ms(int ms);
int         vw_position(void);   /* ms */
int         vw_duration(void);   /* ms */
int         vw_playing(void);
int         vw_mode(void);
void        vw_set_volume(int v); /* 0..100 */
int         vw_volume(void);
void        vw_set_rate(double rate);
void        vw_set_resume(int ms); /* 0 or less disables resume */

/* trash, frame grab and frame stepping */
int         vw_trash(const char *path);       /* move to the system trash */
int         vw_save_frame(const char *path);  /* current photo or video frame as PNG */
void        vw_step_frame(int dir);           /* pause and move one frame */
const char *vw_pictures_dir(void);            /* XDG pictures dir or HOME */

/* subtitles */
const char *vw_find_sub(const char *video); /* sibling .srt/.vtt or "" */
void        vw_set_sub(const char *path);   /* "" clears */

/* file info: format, dimensions, size and EXIF fields (JPEG).
   Both return a static buffer, "" when nothing is known. The EXIF
   orientation itself is already applied when a photo opens. */
const char *vw_file_info(const char *path);
const char *vw_exif_info(const char *path);

/* persistence */
const char *vw_state_file(void); /* $XDG_STATE_HOME/windview/state.json */
int         vw_write_atomic(const char *path, const char *text);

/* image view */
void        vw_set_zoom(double z);
void        vw_pan(int dx, int dy);
void        vw_rotate(int steps);
void        vw_reset_view(void);

#ifdef __cplusplus
}
#endif

#endif
