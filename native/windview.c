/* WindView native bridge: GTK3 window + GStreamer playbin + image rendering. */
#include "windview.h"

#include <gtk/gtk.h>
#include <glib/gstdio.h>
#include <gst/gst.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <locale.h>


/* ---------- globals ---------- */
static GtkWidget *g_window, *g_image_da, *g_video_box, *g_video_widget;
static char *g_last_error = NULL;
static char g_sink_name[64] = "";
static GstElement *g_pipeline;
static GdkPixbuf *g_pixbuf;
static int g_mode = WV_IMAGE;
static double g_zoom = 1.0, g_pan_x = 0.0, g_pan_y = 0.0;
static int g_rot = 0;
static double g_volume = 0.0; /* 0..100 */
static char *g_selected = NULL;

/* playback */
static double g_rate = 1.0;
static gboolean g_rate_applied = TRUE;
static gint64 g_resume_ms = -1;
static gboolean g_resume_done = TRUE;

/* subtitles */
static char *g_sub_path = NULL;


/* argv captured before Wind starts */
static int g_argc = 0;
static char **g_argv = NULL;

/* directory listing */
static char **g_files = NULL;
static int g_nfiles = 0;
static char *g_scan_dir = NULL;

/* ---------- event ring ---------- */
typedef struct { int code, a0, a1; } WvEv;
#define EV_CAP 64
static WvEv g_evq[EV_CAP];
static int g_evh = 0, g_evt = 0;
static int g_ev_a0 = 0, g_ev_a1 = 0;

static void push_ev(int code, int a0, int a1) {
    if ((g_evt + 1) % EV_CAP == g_evh) return;
    g_evq[g_evt].code = code;
    g_evq[g_evt].a0 = a0;
    g_evq[g_evt].a1 = a1;
    g_evt = (g_evt + 1) % EV_CAP;
}

/* ---------- forward declarations ---------- */
static int ensure_pipeline(void);
static void set_error(const char *msg);
static void apply_suburi(void);
static int rate_seek(void);
static char *abs_path(const char *p);

/* ---------- playback helpers ---------- */
static int rate_seek(void) {
    if (!g_pipeline) return 0;
    GstState st;
    if (gst_element_get_state(g_pipeline, &st, NULL, 0) != GST_STATE_CHANGE_SUCCESS) return 0;
    if (st < GST_STATE_PAUSED) return 0;
    gboolean ok = gst_element_seek(g_pipeline, g_rate, GST_FORMAT_TIME,
        (GstSeekFlags)(GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_ACCURATE),
        GST_SEEK_TYPE_NONE, 0, GST_SEEK_TYPE_NONE, 0);
    if (ok) g_rate_applied = TRUE;
    return ok ? 1 : 0;
}

static void apply_pending(gint64 unused) {
    (void)unused;
    if (!g_pipeline) return;
    if (!g_resume_done && g_resume_ms >= 0) {
        g_resume_done = TRUE;
        gint64 target = g_resume_ms * GST_MSECOND;
        gint64 dur = 0;
        if (gst_element_query_duration(g_pipeline, GST_FORMAT_TIME, &dur) && dur > 0 &&
            target > dur - 500 * GST_MSECOND)
            target = 0;
        gst_element_seek_simple(g_pipeline, GST_FORMAT_TIME,
            (GstSeekFlags)(GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_ACCURATE), target);
    }
    if (g_rate != 1.0 && !g_rate_applied)
        rate_seek();
}

static void apply_suburi(void) {
    if (!g_pipeline) return;
    if (g_sub_path && *g_sub_path) {
        gchar *abs = abs_path(g_sub_path);
        gchar *uri = abs ? g_filename_to_uri(abs, NULL, NULL) : NULL;
        g_free(abs);
        if (uri) {
            /* playbin inserts a subparse element after the demuxer and
               renders the parsed cues through its subtitle overlay. */
            g_object_set(g_pipeline, "suburi", uri, NULL);
            g_free(uri);
        }
    } else {
        g_object_set(g_pipeline, "suburi", NULL, NULL);
    }
}

/* ---------- callbacks (plain C) ---------- */


static gboolean bus_msg(GstBus *bus, GstMessage *m, gpointer data) {
    (void)bus; (void)data;
    GstMessageType type = GST_MESSAGE_TYPE(m);
    if (type == GST_MESSAGE_EOS) {
        push_ev(MV_MEDIA_END, 0, 0);
    } else if (type == GST_MESSAGE_ASYNC_DONE) {
        apply_pending(0);
    } else if (type == GST_MESSAGE_STATE_CHANGED) {
        if (GST_MESSAGE_SRC(m) == GST_OBJECT(g_pipeline)) {
            GstState old, now, pending;
            gst_message_parse_state_changed(m, &old, &now, &pending);
            if (now >= GST_STATE_PAUSED && pending == GST_STATE_VOID_PENDING)
                apply_pending(0);
        }
    } else if (type == GST_MESSAGE_ERROR) {
        GError *err = NULL;
        gst_message_parse_error(m, &err, NULL);
        if (err) {
            fprintf(stderr, "WindView: %s\n", err->message);
            set_error(err->message);
            g_error_free(err);
        }
        push_ev(MV_MEDIA_ERR, 0, 0);
    }
    return TRUE;
}

static gboolean draw_image(GtkWidget *w, cairo_t *cr, gpointer data) {
    (void)data;
    gdouble W = gtk_widget_get_allocated_width(w);
    gdouble H = gtk_widget_get_allocated_height(w);
    cairo_set_source_rgb(cr, 0.05, 0.05, 0.05);
    cairo_paint(cr);
    if (!g_pixbuf) return FALSE;
    gdouble iw = gdk_pixbuf_get_width(g_pixbuf);
    gdouble ih = gdk_pixbuf_get_height(g_pixbuf);
    if (iw <= 0 || ih <= 0) return FALSE;
    gdouble rw = (g_rot % 2 == 1) ? ih : iw;
    gdouble rh = (g_rot % 2 == 1) ? iw : ih;
    gdouble fit = MIN(W / rw, H / rh);
    gdouble scale = fit * g_zoom;
    gdouble cx = W / 2.0 + g_pan_x;
    gdouble cy = H / 2.0 + g_pan_y;
    cairo_save(cr);
    cairo_translate(cr, cx, cy);
    cairo_rotate(cr, g_rot * (G_PI / 2.0));
    cairo_scale(cr, scale, scale);
    cairo_translate(cr, -iw / 2.0, -ih / 2.0);
    gdk_cairo_set_source_pixbuf(cr, g_pixbuf, 0, 0);
    cairo_paint(cr);
    cairo_restore(cr);
    return FALSE;
}

static gboolean on_enter(GtkWidget *w, GdkEventCrossing *ev, gpointer data) {
    (void)w; (void)data; (void)ev;
    push_ev(MV_MOTION, 1, 0);
    return FALSE;
}
static gboolean on_leave(GtkWidget *w, GdkEventCrossing *ev, gpointer data) {
    (void)w; (void)data; (void)ev;
    push_ev(MV_MOTION, 0, 0);
    return FALSE;
}

static void on_drag_data(GtkWidget *w, GdkDragContext *ctx, gint x, gint y,
                         GtkSelectionData *data, guint info, guint time_, gpointer ud) {
    (void)w; (void)x; (void)y; (void)info; (void)ud;
    gboolean got = FALSE;
    gchar **uris = gtk_selection_data_get_uris(data);
    if (uris && uris[0]) {
        gchar *path = g_filename_from_uri(uris[0], NULL, NULL);
        if (path) {
            g_free(g_selected);
            g_selected = g_strdup(path);
            g_free(path);
            push_ev(MV_FILE, 0, 0);
            got = TRUE;
        }
    }
    if (uris) g_strfreev(uris);
    gtk_drag_finish(ctx, got, FALSE, time_);
}

/* drag delta tracking */
static gint g_last_x = 0, g_last_y = 0, g_dragging = 0;
static gboolean on_press(GtkWidget *w, GdkEventButton *ev, gpointer data) {
    (void)w; (void)data;
    if (ev->button == 1) {
        g_dragging = 1;
        g_last_x = ev->x;
        g_last_y = ev->y;
    }
    push_ev(MV_CLICK, ev->button, 0);
    return FALSE;
}
static gboolean on_motion(GtkWidget *w, GdkEventMotion *ev, gpointer data) {
    (void)w; (void)data;
    if (g_dragging) {
        push_ev(MV_DRAG, (int)ev->x - g_last_x, (int)ev->y - g_last_y);
        g_last_x = ev->x;
        g_last_y = ev->y;
    }
    return FALSE;
}
static gboolean on_release(GtkWidget *w, GdkEventButton *ev, gpointer data) {
    (void)w; (void)data;
    if (ev->button == 1) g_dragging = 0;
    return FALSE;
}

/* ---------- files ---------- */
static int is_image_ext(const char *p) {
    const char *e = strrchr(p, '.');
    if (!e) return 0;
    e++;
    return !strcasecmp(e, "png") || !strcasecmp(e, "jpg") || !strcasecmp(e, "jpeg") ||
           !strcasecmp(e, "gif") || !strcasecmp(e, "bmp") || !strcasecmp(e, "webp") ||
           !strcasecmp(e, "tif") || !strcasecmp(e, "tiff") || !strcasecmp(e, "svg") ||
           !strcasecmp(e, "avif") || !strcasecmp(e, "heic") || !strcasecmp(e, "heif") ||
           !strcasecmp(e, "jxl") || !strcasecmp(e, "ico") || !strcasecmp(e, "tga") ||
           !strcasecmp(e, "xpm") || !strcasecmp(e, "ppm") || !strcasecmp(e, "pgm") ||
           !strcasecmp(e, "pbm") || !strcasecmp(e, "pnm");
}
static int is_video_ext(const char *p) {
    const char *e = strrchr(p, '.');
    if (!e) return 0;
    e++;
    return !strcasecmp(e, "mp4") || !strcasecmp(e, "mkv") || !strcasecmp(e, "webm") ||
           !strcasecmp(e, "avi") || !strcasecmp(e, "mov") || !strcasecmp(e, "m4v") ||
           !strcasecmp(e, "ogv") || !strcasecmp(e, "ts") || !strcasecmp(e, "flv") ||
           !strcasecmp(e, "wmv") || !strcasecmp(e, "mpg") || !strcasecmp(e, "mpeg") ||
           !strcasecmp(e, "3gp") || !strcasecmp(e, "3g2") || !strcasecmp(e, "mts") ||
           !strcasecmp(e, "m2ts") || !strcasecmp(e, "vob") || !strcasecmp(e, "f4v") ||
           !strcasecmp(e, "asf") || !strcasecmp(e, "divx");
}

static int file_cmp(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static char *abs_path(const char *p) {
    if (!p || !*p) return NULL;
    if (p[0] == '/') return g_strdup(p);
    char *cwd = g_get_current_dir();
    char *full = g_build_filename(cwd, p, NULL);
    g_free(cwd);
    return full;
}

static void scan_files(const char *dir) {
    gchar **old = g_files;
    g_files = NULL;
    g_nfiles = 0;
    GDir *d = g_dir_open(dir, 0, NULL);
    if (!d) return;
    GPtrArray *arr = g_ptr_array_new();
    const gchar *name;
    while ((name = g_dir_read_name(d))) {
        gchar *full = g_build_filename(dir, name, NULL);
        if (g_file_test(full, G_FILE_TEST_IS_REGULAR) &&
            (is_image_ext(name) || is_video_ext(name)))
            g_ptr_array_add(arr, full);
        else
            g_free(full);
    }
    g_dir_close(d);
    g_ptr_array_sort(arr, file_cmp);
    g_ptr_array_add(arr, NULL); /* sentinel for g_strfreev */
    int n = arr->len - 1;
    g_files = (gchar **)g_ptr_array_free(arr, FALSE);
    g_nfiles = n;
    g_free(g_scan_dir);
    g_scan_dir = g_strdup(dir);
    if (old) g_strfreev(old);
}

static void set_error(const char *msg) {
    g_free(g_last_error);
    g_last_error = g_strdup(msg && *msg ? msg : "unknown error");
}

/* Video goes through gtksink: it renders into a GtkWidget, so the same
   path works on X11 and on Wayland. The old ximagesink needed an XID
   from gdkx and stayed black in a pure Wayland session. */
static int ensure_pipeline(void) {
    if (g_pipeline) return 1;
    GstElement *playbin = gst_element_factory_make("playbin", "wv-play");
    if (!playbin) {
        set_error("playbin not found (gstreamer1.0-plugins-base)");
        return 0;
    }
    GstElement *vsink = gst_element_factory_make("gtksink", "wv-sink");
    if (!vsink) {
        set_error("gtksink not found (gstreamer1.0-gtk3)");
        gst_object_unref(playbin);
        return 0;
    }
    GtkWidget *widget = NULL;
    g_object_get(vsink, "widget", &widget, NULL);
    if (!widget) {
        set_error("gtksink gave no widget");
        gst_object_unref(vsink);
        gst_object_unref(playbin);
        return 0;
    }
    g_video_widget = widget;
    gtk_widget_set_hexpand(g_video_widget, TRUE);
    gtk_widget_set_vexpand(g_video_widget, TRUE);
    gtk_widget_set_halign(g_video_widget, GTK_ALIGN_FILL);
    gtk_widget_set_valign(g_video_widget, GTK_ALIGN_FILL);
    g_strlcpy(g_sink_name, "gtksink", sizeof g_sink_name);
    /* playbin takes ownership of the sinks; unreffing them here
       frees elements the pipeline still points at. */
    g_object_set(playbin, "video-sink", vsink, NULL);
    /* Audio is optional: a missing autoaudiosink must not kill video. */
    GstElement *asink = gst_element_factory_make("autoaudiosink", "wv-audio");
    if (asink) {
        g_object_set(playbin, "audio-sink", asink, NULL);
    }
    g_object_set(playbin, "subtitle-font-desc", "Sans Bold 22", NULL);
    g_object_set(playbin, "volume", g_volume / 100.0, NULL);
    GstBus *bus = gst_element_get_bus(playbin);
    if (bus) {
        gst_bus_add_watch(bus, bus_msg, NULL);
        gst_object_unref(bus);
    }
    g_pipeline = playbin;
    g_object_ref_sink(g_pipeline);
    apply_suburi();
    return 1;
}

static int classify_load(const char *path) {
    if (is_image_ext(path)) {
        GError *err = NULL;
        GdkPixbuf *pb = gdk_pixbuf_new_from_file(path, &err);
        if (err || !pb) {
            if (err) {
                set_error(err->message);
                g_clear_error(&err);
            } else {
                set_error("could not load image");
            }
            return 0;
        }
        GdkPixbuf *oriented = gdk_pixbuf_apply_embedded_orientation(pb);
        if (oriented) {
            g_object_unref(pb);
            pb = oriented;
        }
        if (g_pipeline) {
            gst_element_set_state(g_pipeline, GST_STATE_NULL);
        }
        g_resume_ms = -1;
        g_resume_done = TRUE;
        if (g_pixbuf) g_object_unref(g_pixbuf);
        g_pixbuf = pb;
        g_mode = WV_IMAGE;
        g_zoom = 1.0;
        g_pan_x = 0.0;
        g_pan_y = 0.0;
        g_rot = 0;
        if (g_image_da) gtk_widget_show(g_image_da);
        if (g_video_box) gtk_widget_hide(g_video_box);
        if (g_image_da) gtk_widget_queue_draw(g_image_da);
        return 1;
    } else if (is_video_ext(path)) {
        if (!ensure_pipeline()) return 0;
        g_resume_done = FALSE;
        g_rate_applied = (g_rate == 1.0);
        gchar *abs = abs_path(path);
        gchar *uri = abs ? g_filename_to_uri(abs, NULL, NULL) : NULL;
        g_free(abs);
        if (!uri) {
            set_error("could not build file URI");
            return 0;
        }
        gst_element_set_state(g_pipeline, GST_STATE_NULL);
        g_object_set(g_pipeline, "uri", uri, NULL);
        g_free(uri);
        /* After the uri: setting a new uri makes playbin drop the
           subtitle uri set before it. */
        apply_suburi();
        g_mode = WV_VIDEO;
        if (g_video_box) gtk_widget_show_all(g_video_box);
        if (g_image_da) gtk_widget_hide(g_image_da);
        if (gst_element_set_state(g_pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
            set_error("pipeline refused to start");
            return 0;
        }
        return 1;
    }
    set_error("unsupported file type");
    return 0;
}


/* ---------- wind-gtk stage ---------- */

/* wind-gtk keeps widget ids private, so the overlay built in Wind
   code is found by the name ui.wnd gives it. */
static GtkWidget *find_named(GtkWidget *w, const char *name) {
    const char *n = gtk_widget_get_name(w);
    if (n && !strcmp(n, name)) return w;
    if (GTK_IS_CONTAINER(w)) {
        GList *kids = gtk_container_get_children(GTK_CONTAINER(w));
        for (GList *l = kids; l; l = l->next) {
            GtkWidget *hit = find_named(GTK_WIDGET(l->data), name);
            if (hit) {
                g_list_free(kids);
                return hit;
            }
        }
        g_list_free(kids);
    }
    return NULL;
}

void vw_init_media(void) {
    /* gtk_init (wg_init) calls setlocale(LC_ALL, ""), but state.json
       and Wind's str(frac) need a dot as the decimal separator. */
    setlocale(LC_NUMERIC, "C");
    gst_init(NULL, NULL);
}

void vw_media_show(void) {
    if (g_mode == WV_VIDEO) {
        if (g_video_box) gtk_widget_show_all(g_video_box);
        if (g_image_da) gtk_widget_hide(g_image_da);
    } else {
        if (g_image_da) gtk_widget_show(g_image_da);
        if (g_video_box) gtk_widget_hide(g_video_box);
    }
}

static void wire_media_events(GtkWidget *w) {
    gtk_widget_add_events(w, GDK_BUTTON_PRESS_MASK | GDK_BUTTON_RELEASE_MASK |
                                 GDK_POINTER_MOTION_MASK |
                                 GDK_ENTER_NOTIFY_MASK | GDK_LEAVE_NOTIFY_MASK);
    g_signal_connect(w, "button-press-event", G_CALLBACK(on_press), NULL);
    g_signal_connect(w, "button-release-event", G_CALLBACK(on_release), NULL);
    g_signal_connect(w, "motion-notify-event", G_CALLBACK(on_motion), NULL);
    g_signal_connect(w, "enter-notify-event", G_CALLBACK(on_enter), NULL);
    g_signal_connect(w, "leave-notify-event", G_CALLBACK(on_leave), NULL);
}

int vw_attach_stage(void) {
    GtkWidget *overlay = NULL;
    GList *tops = gtk_window_list_toplevels();
    for (GList *l = tops; l && !overlay; l = l->next) {
        overlay = find_named(GTK_WIDGET(l->data), "wv-stage");
        if (overlay) g_window = GTK_WIDGET(l->data);
    }
    g_list_free(tops);
    if (!overlay || !GTK_IS_OVERLAY(overlay)) {
        set_error("wv-stage overlay not found");
        return 0;
    }
    g_image_da = gtk_drawing_area_new();
    gtk_widget_set_hexpand(g_image_da, TRUE);
    gtk_widget_set_vexpand(g_image_da, TRUE);
    g_signal_connect(g_image_da, "draw", G_CALLBACK(draw_image), NULL);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), g_image_da);
    gtk_overlay_set_overlay_pass_through(GTK_OVERLAY(overlay), g_image_da, FALSE);
    wire_media_events(g_image_da);

    int ok = ensure_pipeline();
    g_video_box = gtk_event_box_new();
    gtk_widget_set_hexpand(g_video_box, TRUE);
    gtk_widget_set_vexpand(g_video_box, TRUE);
    if (g_video_widget) {
        gtk_container_add(GTK_CONTAINER(g_video_box), g_video_widget);
        wire_media_events(g_video_widget);
    }
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), g_video_box);
    gtk_overlay_set_overlay_pass_through(GTK_OVERLAY(overlay), g_video_box, FALSE);
    wire_media_events(g_video_box);

    /* wind-gtk has no drag-and-drop, keep it on the window here. */
    gtk_drag_dest_set(g_window, GTK_DEST_DEFAULT_ALL, NULL, 0, GDK_ACTION_COPY);
    gtk_drag_dest_add_uri_targets(g_window);
    g_signal_connect(g_window, "drag-data-received", G_CALLBACK(on_drag_data), NULL);

    vw_media_show();
    return ok;
}

int vw_write_atomic(const char *path, const char *text) {
    if (!path || !*path || !text) return 0;
    GError *err = NULL;
    /* g_file_set_contents writes a temp file in the same directory
       and renames it over the target. */
    gboolean ok = g_file_set_contents(path, text, -1, &err);
    if (err) {
        set_error(err->message);
        g_clear_error(&err);
    }
    return ok ? 1 : 0;
}

/* ---------- public API ---------- */


int vw_argc(void) { return g_argc; }
const char *vw_arg(int i) { return (i >= 0 && i < g_argc) ? g_argv[i] : ""; }

int vw_is_image(const char *path) { return is_image_ext(path) ? 1 : 0; }
int vw_is_video(const char *path) { return is_video_ext(path) ? 1 : 0; }

const char *vw_dir(const char *path) {
    static char buf[4096];
    g_strlcpy(buf, path, sizeof buf);
    char *s = strrchr(buf, '/');
    if (s) {
        *s = 0;
        return buf;
    }
    g_strlcpy(buf, ".", sizeof buf);
    return buf;
}
const char *vw_base(const char *path) {
    const char *s = strrchr(path, '/');
    return s ? s + 1 : path;
}
const char *vw_canon(const char *path) {
    static char buf[4096];
    char *abs = abs_path(path);
    if (!abs) return "";
    g_strlcpy(buf, abs, sizeof buf);
    g_free(abs);
    return buf;
}

int vw_is_dir(const char *path) {
    return (path && *path && g_file_test(path, G_FILE_TEST_IS_DIR)) ? 1 : 0;
}


const char *vw_state_file(void) {
    static char *cached = NULL;
    if (cached) return cached;
    const char *xdg = getenv("XDG_STATE_HOME");
    char *dir = NULL;
    if (xdg && *xdg) {
        dir = g_build_filename(xdg, "windview", NULL);
    } else {
        const char *home = getenv("HOME");
        if (!home || !*home) return "";
        dir = g_build_filename(home, ".local", "state", "windview", NULL);
    }
    if (g_mkdir_with_parents(dir, 0700) != 0) {
        g_free(dir);
        return "";
    }
    cached = g_build_filename(dir, "state.json", NULL);
    g_free(dir);
    return cached;
}


void vw_set_rate(double rate) {
    if (rate < 0.25) rate = 0.25;
    if (rate > 4.0) rate = 4.0;
    if (rate == g_rate) return;
    g_rate = rate;
    g_rate_applied = FALSE;
    rate_seek();
}

void vw_set_resume(int ms) {
    g_resume_ms = ms > 0 ? (gint64)ms : -1;
    g_resume_done = FALSE;
    if (ms <= 0) g_resume_done = TRUE;
}

const char *vw_find_sub(const char *video) {
    static char buf[4096];
    if (!video || !*video) return "";
    char base[4096];
    g_strlcpy(base, video, sizeof base);
    const char *slash = strrchr(base, '/');
    char *dot = strrchr(base, '.');
    if (dot && (!slash || dot > slash)) *dot = 0;
    static const char *exts[] = {".srt", ".vtt", ".SRT", ".VTT", NULL};
    for (int i = 0; exts[i]; i++) {
        g_snprintf(buf, sizeof buf, "%s%s", base, exts[i]);
        if (g_file_test(buf, G_FILE_TEST_IS_REGULAR)) return buf;
    }
    return "";
}

void vw_set_sub(const char *path) {
    g_free(g_sub_path);
    g_sub_path = (path && *path) ? g_strdup(path) : NULL;
    if (g_pipeline) apply_suburi();
}

int vw_show_image(const char *path) {
    return classify_load(path) && g_pixbuf && g_mode == WV_IMAGE ? 1 : 0;
}
int vw_play(const char *path) {
    return classify_load(path) && g_mode == WV_VIDEO ? 1 : 0;
}
void vw_toggle(void) {
    if (!g_pipeline) return;
    GstState st;
    gst_element_get_state(g_pipeline, &st, NULL, 0);
    gst_element_set_state(g_pipeline, st == GST_STATE_PLAYING ? GST_STATE_PAUSED : GST_STATE_PLAYING);
}
void vw_seek_frac(double f) {
    if (!g_pipeline || f < 0.0 || f > 1.0) return;
    gint64 d = 0;
    if (gst_element_query_duration(g_pipeline, GST_FORMAT_TIME, &d) && d > 0)
        gst_element_seek_simple(g_pipeline, GST_FORMAT_TIME,
                                (GstSeekFlags)(GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_ACCURATE),
                                (gint64)(d * f));
}
void vw_seek_ms(int ms) {
    if (!g_pipeline || ms < 0) return;
    gst_element_seek_simple(g_pipeline, GST_FORMAT_TIME,
                            (GstSeekFlags)(GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_ACCURATE),
                            (gint64)ms * GST_MSECOND);
}
int vw_position(void) {
    gint64 p = 0;
    if (g_pipeline && gst_element_query_position(g_pipeline, GST_FORMAT_TIME, &p))
        return (int)(p / GST_MSECOND);
    return 0;
}
int vw_duration(void) {
    gint64 d = 0;
    if (g_pipeline && gst_element_query_duration(g_pipeline, GST_FORMAT_TIME, &d) && d > 0)
        return (int)(d / GST_MSECOND);
    return 0;
}
int vw_playing(void) {
    if (!g_pipeline) return 0;
    GstState st;
    gst_element_get_state(g_pipeline, &st, NULL, 0);
    return st == GST_STATE_PLAYING ? 1 : 0;
}
int vw_mode(void) { return g_mode; }
void vw_set_volume(int v) {
    g_volume = v < 0 ? 0 : (v > 100 ? 100 : v);
    if (g_pipeline) g_object_set(g_pipeline, "volume", g_volume / 100.0, NULL);
}
int vw_volume(void) { return (int)g_volume; }

void vw_set_zoom(double z) {
    g_zoom = z;
    if (g_image_da) gtk_widget_queue_draw(g_image_da);
}
void vw_pan(int dx, int dy) {
    g_pan_x += dx;
    g_pan_y += dy;
    if (g_image_da) gtk_widget_queue_draw(g_image_da);
}
void vw_rotate(int steps) {
    g_rot = ((g_rot + steps) % 4 + 4) % 4;
    if (g_image_da) gtk_widget_queue_draw(g_image_da);
}
void vw_reset_view(void) {
    g_zoom = 1.0;
    g_pan_x = 0.0;
    g_pan_y = 0.0;
    g_rot = 0;
    if (g_image_da) gtk_widget_queue_draw(g_image_da);
}
const char *vw_dropped(void) { return g_selected ? g_selected : ""; }

int vw_scan(const char *dir) {
    scan_files(dir);
    return g_nfiles;
}
const char *vw_list(int i) {
    return (i >= 0 && i < g_nfiles) ? g_files[i] : "";
}
int vw_find(const char *path) {
    for (int i = 0; i < g_nfiles; i++)
        if (!strcmp(g_files[i], path)) return i;
    return -1;
}

int vw_media_pump(void) {
    while (gtk_events_pending())
        gtk_main_iteration_do(FALSE);
    if (g_evh == g_evt) return MV_NONE;
    WvEv e = g_evq[g_evh];
    g_evh = (g_evh + 1) % EV_CAP;
    g_ev_a0 = e.a0;
    g_ev_a1 = e.a1;
    return e.code;
}
int vw_shot(const char *path) {
    if (!g_window) return 0;
    GdkWindow *win = gtk_widget_get_window(g_window);
    if (!win) return 0;
    int w = gtk_widget_get_allocated_width(g_window);
    int h = gtk_widget_get_allocated_height(g_window);
    if (w <= 0 || h <= 0) return 0;
    GdkPixbuf *pb = gdk_pixbuf_get_from_window(win, 0, 0, w, h);
    if (!pb) return 0;
    GError *err = NULL;
    gboolean ok = gdk_pixbuf_save(pb, path, "png", &err, NULL);
    if (err) g_clear_error(&err);
    g_object_unref(pb);
    return ok ? 1 : 0;
}
const char *vw_last_error(void) { return g_last_error ? g_last_error : ""; }
const char *vw_video_sink(void) { return g_sink_name; }
int vw_event_arg(void) { return g_ev_a0; }
int vw_event_arg2(void) { return g_ev_a1; }

void vw_shutdown(void) {
    if (g_pipeline) {
        gst_element_set_state(g_pipeline, GST_STATE_NULL);
        gst_object_unref(g_pipeline);
        g_pipeline = NULL;
    }
    if (g_pixbuf) {
        g_object_unref(g_pixbuf);
        g_pixbuf = NULL;
    }
    if (g_selected) {
        g_free(g_selected);
        g_selected = NULL;
    }
    if (g_files) {
        g_strfreev(g_files);
        g_files = NULL;
        g_nfiles = 0;
    }
    if (g_scan_dir) {
        g_free(g_scan_dir);
        g_scan_dir = NULL;
    }
    if (g_sub_path) {
        g_free(g_sub_path);
        g_sub_path = NULL;
    }
}

/* glibc passes the process arguments to ELF constructors. */
__attribute__((constructor))
static void capture_args(int argc, char **argv, char **envp) {
    (void)envp;
    g_argc = argc;
    g_argv = argv;
}
