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
static GstElement *g_vsink; /* owned by the pipeline, weak pointer */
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
    g_vsink = vsink;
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
                /* HEIC and AVIF need a gdk-pixbuf loader from the
                   system (libheif or libavif); say so plainly. */
                const char *ext = strrchr(path, '.');
                if (ext && (!strcasecmp(ext, ".heic") ||
                            !strcasecmp(ext, ".heif") ||
                            !strcasecmp(ext, ".avif")))
                    set_error("no gdk-pixbuf loader for this format "
                              "(install libheif or libavif pixbuf loader)");
                else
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


/* g_file_trash refuses some filesystems ("Trashing on system
   internal mounts is not supported" in containers and on odd
   mounts). Fall back to the freedesktop trash layout by hand so
   Delete still works there. */
static int trash_by_hand(const char *path) {
    const char *data_home = g_getenv("XDG_DATA_HOME");
    char *trash = NULL;
    if (data_home && *data_home) {
        trash = g_build_filename(data_home, "Trash", NULL);
    } else {
        const char *home = g_get_home_dir();
        if (!home) return 0;
        trash = g_build_filename(home, ".local", "share", "Trash", NULL);
    }
    char *files_dir = g_build_filename(trash, "files", NULL);
    char *info_dir = g_build_filename(trash, "info", NULL);
    int ok = 0;
    if (g_mkdir_with_parents(files_dir, 0700) == 0 &&
        g_mkdir_with_parents(info_dir, 0700) == 0) {
        char *base = g_path_get_basename(path);
        char *abs = abs_path(path);
        for (int n = 0; n < 1000 && !ok; n++) {
            char *name = n == 0 ? g_strdup(base)
                                : g_strdup_printf("%s.%d", base, n);
            char *dest = g_build_filename(files_dir, name, NULL);
            char *info_name = g_strdup_printf("%s.trashinfo", name);
            char *info = g_build_filename(info_dir, info_name, NULL);
            if (!g_file_test(dest, G_FILE_TEST_EXISTS) &&
                !g_file_test(info, G_FILE_TEST_EXISTS)) {
                GFile *src = g_file_new_for_path(path);
                GFile *dst = g_file_new_for_path(dest);
                GError *err = NULL;
                if (g_file_move(src, dst, G_FILE_COPY_NONE, NULL, NULL,
                                NULL, &err)) {
                    char *escaped = g_uri_escape_string(abs ? abs : path,
                                                        "/", FALSE);
                    GDateTime *now = g_date_time_new_now_local();
                    char *when = g_date_time_format(now, "%Y-%m-%dT%H:%M:%S");
                    char *text = g_strdup_printf(
                        "[Trash Info]\nPath=%s\nDeletionDate=%s\n",
                        escaped, when);
                    ok = g_file_set_contents(info, text, -1, NULL) ? 1 : 0;
                    g_free(text);
                    g_free(when);
                    g_date_time_unref(now);
                    g_free(escaped);
                } else if (err) {
                    set_error(err->message);
                    g_clear_error(&err);
                }
                g_object_unref(src);
                g_object_unref(dst);
            }
            g_free(name);
            g_free(dest);
            g_free(info_name);
            g_free(info);
        }
        g_free(base);
        g_free(abs);
    }
    g_free(files_dir);
    g_free(info_dir);
    g_free(trash);
    return ok;
}

int vw_trash(const char *path) {
    if (!path || !*path) return 0;
    GFile *file = g_file_new_for_path(path);
    GError *err = NULL;
    gboolean ok = g_file_trash(file, NULL, &err);
    g_object_unref(file);
    if (ok) return 1;
    if (err) g_clear_error(&err);
    if (trash_by_hand(path)) return 1;
    if (!vw_last_error()[0]) set_error("could not move the file to trash");
    return 0;
}

const char *vw_pictures_dir(void) {
    const char *dir = g_get_user_special_dir(G_USER_DIRECTORY_PICTURES);
    if (dir && *dir) return dir;
    const char *home = g_get_home_dir();
    return home ? home : ".";
}

int vw_save_frame(const char *path) {
    if (!path || !*path) return 0;
    GError *err = NULL;
    if (g_mode == WV_IMAGE) {
        if (!g_pixbuf) return 0;
        GdkPixbuf *out = g_pixbuf;
        if (g_rot % 4 != 0) {
            GdkPixbufRotation rot = g_rot == 1 ? GDK_PIXBUF_ROTATE_CLOCKWISE
                                  : g_rot == 2 ? GDK_PIXBUF_ROTATE_UPSIDEDOWN
                                               : GDK_PIXBUF_ROTATE_COUNTERCLOCKWISE;
            out = gdk_pixbuf_rotate_simple(g_pixbuf, rot);
            if (!out) return 0;
        }
        gboolean ok = gdk_pixbuf_save(out, path, "png", &err, NULL);
        if (out != g_pixbuf) g_object_unref(out);
        if (err) { set_error(err->message); g_clear_error(&err); }
        return ok ? 1 : 0;
    }
    if (!g_pipeline) return 0;
    GstCaps *caps = gst_caps_new_simple("video/x-raw", "format",
                                        G_TYPE_STRING, "RGB", NULL);
    GstSample *sample = NULL;
    g_signal_emit_by_name(g_pipeline, "convert-sample", caps, &sample);
    gst_caps_unref(caps);
    if (!sample) {
        set_error("could not grab the current frame");
        return 0;
    }
    int ok = 0;
    GstBuffer *buffer = gst_sample_get_buffer(sample);
    GstCaps *sample_caps = gst_sample_get_caps(sample);
    gint width = 0, height = 0;
    if (buffer && sample_caps && gst_caps_get_size(sample_caps) > 0) {
        GstStructure *st = gst_caps_get_structure(sample_caps, 0);
        gst_structure_get_int(st, "width", &width);
        gst_structure_get_int(st, "height", &height);
    }
    if (width > 0 && height > 0) {
        GstMapInfo map;
        if (gst_buffer_map(buffer, &map, GST_MAP_READ)) {
            /* Packed RGB: the buffer is stride * height bytes. */
            int stride = (int)(map.size / (gsize)height);
            if (stride >= width * 3) {
                GdkPixbuf *pb = gdk_pixbuf_new_from_data(
                    map.data, GDK_COLORSPACE_RGB, FALSE, 8,
                    width, height, stride, NULL, NULL);
                if (pb) {
                    ok = gdk_pixbuf_save(pb, path, "png", &err, NULL) ? 1 : 0;
                    g_object_unref(pb);
                }
            }
            gst_buffer_unmap(buffer, &map);
        }
    }
    if (err) { set_error(err->message); g_clear_error(&err); }
    if (!ok && !vw_last_error()[0])
        set_error("could not grab the current frame");
    gst_sample_unref(sample);
    return ok;
}

void vw_step_frame(int dir) {
    if (!g_pipeline || g_mode != WV_VIDEO || dir == 0) return;
    gst_element_set_state(g_pipeline, GST_STATE_PAUSED);
    /* Frame length from the sink caps when they carry a framerate,
       25 fps as a plain fallback. */
    gint64 frame_ns = GST_SECOND / 25;
    if (g_vsink) {
        GstPad *pad = gst_element_get_static_pad(g_vsink, "sink");
        if (pad) {
            GstCaps *caps = gst_pad_get_current_caps(pad);
            if (caps && gst_caps_get_size(caps) > 0) {
                gint num = 0, den = 1;
                if (gst_structure_get_fraction(
                        gst_caps_get_structure(caps, 0), "framerate",
                        &num, &den) && num > 0)
                    frame_ns = GST_SECOND * den / num;
            }
            if (caps) gst_caps_unref(caps);
            gst_object_unref(pad);
        }
    }
    gint64 pos = 0;
    if (!gst_element_query_position(g_pipeline, GST_FORMAT_TIME, &pos))
        return;
    gint64 target = pos + (dir > 0 ? frame_ns : -frame_ns);
    if (target < 0) target = 0;
    gst_element_seek_simple(g_pipeline, GST_FORMAT_TIME,
                            (GstSeekFlags)(GST_SEEK_FLAG_FLUSH |
                                           GST_SEEK_FLAG_ACCURATE),
                            target);
}

/* ---------- file info and EXIF ---------- */

const char *vw_file_info(const char *path) {
    static char buf[512];
    buf[0] = '\0';
    if (!path || !*path) return buf;
    GStatBuf st;
    long long size = (g_stat(path, &st) == 0) ? (long long)st.st_size : -1;
    char size_text[64] = "";
    if (size >= 0) {
        if (size >= 1024 * 1024)
            g_snprintf(size_text, sizeof size_text, "%.1f MB",
                       size / (1024.0 * 1024.0));
        else if (size >= 1024)
            g_snprintf(size_text, sizeof size_text, "%.0f KB", size / 1024.0);
        else
            g_snprintf(size_text, sizeof size_text, "%lld B", size);
    }
    gint w = 0, h = 0;
    GdkPixbufFormat *fmt = gdk_pixbuf_get_file_info(path, &w, &h);
    if (fmt && w > 0 && h > 0) {
        const char *name = gdk_pixbuf_format_get_name(fmt);
        g_snprintf(buf, sizeof buf, "%s %d x %d%s%s",
                   name ? name : "image", w, h,
                   size_text[0] ? ", " : "", size_text);
    } else if (size_text[0]) {
        g_strlcpy(buf, size_text, sizeof buf);
    }
    return buf;
}

/* Minimal read-only EXIF reader for JPEG APP1 segments. It only
   pulls the fields a viewer shows; anything malformed just yields
   fewer lines, never a crash. */
typedef struct {
    const unsigned char *tiff;
    size_t len;
    int little;
} Exif;

static unsigned exif_u16(const Exif *e, size_t off) {
    if (off + 2 > e->len) return 0;
    const unsigned char *p = e->tiff + off;
    return e->little ? (unsigned)(p[0] | (p[1] << 8))
                     : (unsigned)((p[0] << 8) | p[1]);
}

static unsigned long exif_u32(const Exif *e, size_t off) {
    if (off + 4 > e->len) return 0;
    const unsigned char *p = e->tiff + off;
    return e->little
        ? (unsigned long)p[0] | ((unsigned long)p[1] << 8) |
              ((unsigned long)p[2] << 16) | ((unsigned long)p[3] << 24)
        : ((unsigned long)p[0] << 24) | ((unsigned long)p[1] << 16) |
              ((unsigned long)p[2] << 8) | (unsigned long)p[3];
}

static size_t exif_type_size(unsigned type) {
    switch (type) {
    case 1: case 2: case 6: case 7: return 1;
    case 3: case 8: return 2;
    case 4: case 9: case 11: return 4;
    case 5: case 10: case 12: return 8;
    default: return 0;
    }
}

/* Value bytes of one IFD entry, or NULL. */
static const unsigned char *exif_value(const Exif *e, size_t entry,
                                       unsigned *type_out,
                                       unsigned long *count_out) {
    unsigned type = exif_u16(e, entry + 2);
    unsigned long count = exif_u32(e, entry + 4);
    size_t unit = exif_type_size(type);
    if (!unit || count > 100000) return NULL;
    if (type_out) *type_out = type;
    if (count_out) *count_out = count;
    if (count * unit <= 4) return e->tiff + entry + 8;
    unsigned long off = exif_u32(e, entry + 8);
    if (off + count * unit > e->len) return NULL;
    return e->tiff + off;
}

static int exif_string(const Exif *e, size_t entry, char *out, size_t cap) {
    unsigned type = 0;
    unsigned long count = 0;
    const unsigned char *v = exif_value(e, entry, &type, &count);
    if (!v || type != 2 || count == 0) return 0;
    size_t n = count - 1;
    if (n >= cap) n = cap - 1;
    memcpy(out, v, n);
    out[n] = '\0';
    while (n > 0 && (out[n - 1] == ' ' || out[n - 1] == '\0')) out[--n] = '\0';
    return out[0] != '\0';
}

static int exif_rational(const Exif *e, size_t entry, double *out) {
    unsigned type = 0;
    unsigned long count = 0;
    const unsigned char *v = exif_value(e, entry, &type, &count);
    if (!v || (type != 5 && type != 10) || count == 0) return 0;
    size_t off = (size_t)(v - e->tiff);
    unsigned long num = exif_u32(e, off);
    unsigned long den = exif_u32(e, off + 4);
    if (den == 0) return 0;
    *out = (double)num / (double)den;
    return 1;
}

static int exif_short(const Exif *e, size_t entry, unsigned *out) {
    unsigned type = 0;
    unsigned long count = 0;
    const unsigned char *v = exif_value(e, entry, &type, &count);
    if (!v || count == 0) return 0;
    size_t off = (size_t)(v - e->tiff);
    if (type == 3) { *out = exif_u16(e, off); return 1; }
    if (type == 4) { *out = (unsigned)exif_u32(e, off); return 1; }
    if (type == 1) { *out = v[0]; return 1; }
    return 0;
}

typedef struct {
    char make[64], model[64], date[32];
    unsigned orientation, iso;
    double exposure, fnumber, focal;
    int has_exposure, has_fnumber, has_focal;
} ExifFields;

static void exif_read_ifd(const Exif *e, size_t ifd, int is_exif,
                          ExifFields *f) {
    if (ifd + 2 > e->len) return;
    unsigned entries = exif_u16(e, ifd);
    if (entries > 512) return;
    for (unsigned i = 0; i < entries; i++) {
        size_t entry = ifd + 2 + (size_t)i * 12;
        if (entry + 12 > e->len) return;
        unsigned tag = exif_u16(e, entry);
        if (!is_exif) {
            if (tag == 0x010F) exif_string(e, entry, f->make, sizeof f->make);
            else if (tag == 0x0110) exif_string(e, entry, f->model, sizeof f->model);
            else if (tag == 0x0112) exif_short(e, entry, &f->orientation);
            else if (tag == 0x0132 && !f->date[0])
                exif_string(e, entry, f->date, sizeof f->date);
            else if (tag == 0x8769) {
                unsigned long sub = exif_u32(e, entry + 8);
                if (sub < e->len) exif_read_ifd(e, sub, 1, f);
            }
        } else {
            if (tag == 0x829A) f->has_exposure = exif_rational(e, entry, &f->exposure);
            else if (tag == 0x829D) f->has_fnumber = exif_rational(e, entry, &f->fnumber);
            else if (tag == 0x8827) exif_short(e, entry, &f->iso);
            else if (tag == 0x9003) exif_string(e, entry, f->date, sizeof f->date);
            else if (tag == 0x920A) f->has_focal = exif_rational(e, entry, &f->focal);
        }
    }
}

const char *vw_exif_info(const char *path) {
    static char buf[1024];
    buf[0] = '\0';
    if (!path || !*path) return buf;
    gchar *data = NULL;
    gsize len = 0;
    if (!g_file_get_contents(path, &data, &len, NULL) || !data) return buf;
    const unsigned char *d = (const unsigned char *)data;
    ExifFields f;
    memset(&f, 0, sizeof f);
    int found = 0;
    if (len > 4 && d[0] == 0xFF && d[1] == 0xD8) {
        size_t pos = 2;
        while (pos + 4 <= len && d[pos] == 0xFF) {
            unsigned marker = d[pos + 1];
            if (marker == 0xDA || marker == 0xD9) break;
            size_t seg_len = ((size_t)d[pos + 2] << 8) | d[pos + 3];
            if (seg_len < 2 || pos + 2 + seg_len > len) break;
            if (marker == 0xE1 && seg_len > 8 &&
                memcmp(d + pos + 4, "Exif\0\0", 6) == 0) {
                Exif e;
                e.tiff = d + pos + 10;
                e.len = seg_len - 8;
                if (e.len >= 8 &&
                    ((e.tiff[0] == 'I' && e.tiff[1] == 'I') ||
                     (e.tiff[0] == 'M' && e.tiff[1] == 'M'))) {
                    e.little = e.tiff[0] == 'I';
                    if (exif_u16(&e, 2) == 42) {
                        exif_read_ifd(&e, exif_u32(&e, 4), 0, &f);
                        found = 1;
                    }
                }
                break;
            }
            pos += 2 + seg_len;
        }
    }
    g_free(data);
    if (!found) return buf;
    GString *out = g_string_new("");
    if (f.make[0] || f.model[0]) {
        /* Model often starts with the make; do not repeat it. */
        if (f.make[0] && f.model[0] &&
            !g_ascii_strncasecmp(f.model, f.make, strlen(f.make)))
            g_string_append_printf(out, "Camera: %s\n", f.model);
        else
            g_string_append_printf(out, "Camera: %s%s%s\n", f.make,
                                   (f.make[0] && f.model[0]) ? " " : "",
                                   f.model);
    }
    if (f.date[0]) g_string_append_printf(out, "Date: %s\n", f.date);
    if (f.has_exposure && f.exposure > 0) {
        if (f.exposure < 1.0)
            g_string_append_printf(out, "Exposure: 1/%.0f s\n",
                                   1.0 / f.exposure);
        else
            g_string_append_printf(out, "Exposure: %.1f s\n", f.exposure);
    }
    if (f.has_fnumber && f.fnumber > 0)
        g_string_append_printf(out, "Aperture: f/%.1f\n", f.fnumber);
    if (f.iso) g_string_append_printf(out, "ISO: %u\n", f.iso);
    if (f.has_focal && f.focal > 0)
        g_string_append_printf(out, "Focal length: %.0f mm\n", f.focal);
    if (f.orientation > 1)
        g_string_append_printf(out, "Orientation: %u (applied)\n",
                               f.orientation);
    if (out->len && out->str[out->len - 1] == '\n')
        g_string_truncate(out, out->len - 1);
    g_strlcpy(buf, out->str, sizeof buf);
    g_string_free(out, TRUE);
    return buf;
}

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
