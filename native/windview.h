#ifndef WINDVIEW_H
#define WINDVIEW_H

/* Native bridge between Wind and a GTK3 + GStreamer window.
   All entry points are simple C types so Wind manual bindings can call them. */

/* Media kind */
#define WV_IMAGE 0
#define WV_VIDEO 1

/* Event codes returned by vw_pump */
#define EV_NONE      0
#define EV_QUIT      1
#define EV_KEY       2  /* a0 = GDK keyval */
#define EV_CLICK     3  /* a0 = button (1 left) */
#define EV_WHEEL     4  /* a0 = +1 up, -1 down */
#define EV_DRAG      5  /* a0..a1 = dx,dy in screen px */
#define EV_TRAY      6  /* a0 = TRAY_* */
#define EV_MEDIA_END 7
#define EV_MEDIA_ERR 8
#define EV_FILE      9  /* chosen/dropped file: vw_selected() */
#define EV_MOTION    10 /* a0 = 1 entered, 0 left */

/* Tray actions */
#define TRAY_OPEN   1
#define TRAY_PREV   2
#define TRAY_PLAY   3
#define TRAY_NEXT   4
#define TRAY_FS     5

#ifdef __cplusplus
extern "C" {
#endif

/* window / lifecycle */
int         vw_boot(const char *title);
int         vw_pump(void);
int         vw_shot(const char *path);
const char *vw_last_error(void);  /* last open/playback error, "" if none */
const char *vw_video_sink(void);  /* video sink in use, "gtksink" */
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

/* subtitles */
const char *vw_find_sub(const char *video); /* sibling .srt/.vtt or "" */
void        vw_set_sub(const char *path);   /* "" clears */

/* persistence and window */
const char *vw_state_file(void); /* $XDG_STATE_HOME/windview/state.json */
void        vw_set_title(const char *title);
void        vw_set_open_dir(const char *dir);

/* directory check */
int         vw_is_dir(const char *path);

/* image knob, HUD, tray */
void        vw_set_zoom(double z);
void        vw_pan(int dx, int dy);
void        vw_rotate(int steps);
void        vw_reset_view(void);
void        vw_set_tray(int on);
void        vw_hud(const char *text);
void        vw_time(const char *text);
void        vw_set_slider(int pos);       /* 0..1000 */
void        vw_fs(void);
int         vw_open_dialog(void);         /* 1 if a file was chosen */
const char *vw_selected(void);

#ifdef __cplusplus
}
#endif

#endif
