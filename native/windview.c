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
static GtkWidget *g_window, *g_image_da, *g_video_box, *g_video_widget, *g_tray, *g_hud, *g_time, *g_slider;
static char *g_last_error = NULL;
static char g_sink_name[64] = "";
static GstElement *g_pipeline;
static GdkPixbuf *g_pixbuf;
static int g_mode = WV_IMAGE;
static double g_zoom = 1.0, g_pan_x = 0.0, g_pan_y = 0.0;
static int g_rot = 0;
static double g_volume = 0.0; /* 0..100 */
static char *g_selected = NULL;
static gboolean g_updating_slider = FALSE;
static double g_last_seek_sent = 0.0;

/* playback */
static double g_rate = 1.0;
static gboolean g_rate_applied = TRUE;
static gint64 g_resume_ms = -1;
static gboolean g_resume_done = TRUE;

/* subtitles */
static char *g_sub_path = NULL;

/* last window folder used as the open dialog start */
static char *g_open_dir = NULL;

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
static GtkWidget *icon_button(const char *name, int action);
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
static void on_tray_clicked(GtkWidget *w, gpointer data) {
    (void)w;
    int act = GPOINTER_TO_INT(data);
    push_ev(EV_TRAY, act, 0);
}

static GtkWidget *icon_button(const char *name, int action) {
    GtkWidget *b = gtk_button_new();
    GtkWidget *img = gtk_image_new_from_icon_name(name, GTK_ICON_SIZE_BUTTON);
    gtk_container_add(GTK_CONTAINER(b), img);
    g_signal_connect(b, "clicked", G_CALLBACK(on_tray_clicked), GINT_TO_POINTER(action));
    return b;
}

static gboolean bus_msg(GstBus *bus, GstMessage *m, gpointer data) {
    (void)bus; (void)data;
    GstMessageType type = GST_MESSAGE_TYPE(m);
    if (type == GST_MESSAGE_EOS) {
        push_ev(EV_MEDIA_END, 0, 0);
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
        push_ev(EV_MEDIA_ERR, 0, 0);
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

static gboolean on_key(GtkWidget *w, GdkEventKey *ev, gpointer data) {
    (void)w; (void)data;
    push_ev(EV_KEY, ev->keyval, 0);
    return TRUE;
}
static gboolean on_scroll(GtkWidget *w, GdkEventScroll *ev, gpointer data) {
    (void)w; (void)data;
    int dir = 0;
    if (ev->direction == GDK_SCROLL_UP) dir = 1;
    else if (ev->direction == GDK_SCROLL_DOWN) dir = -1;
    else if (ev->direction == GDK_SCROLL_SMOOTH) {
        if (ev->delta_y < 0) dir = 1;
        else if (ev->delta_y > 0) dir = -1;
    }
    if (dir != 0) push_ev(EV_WHEEL, dir, 0);
    return TRUE;
}
static gboolean on_enter(GtkWidget *w, GdkEventCrossing *ev, gpointer data) {
    (void)w; (void)data; (void)ev;
    push_ev(EV_MOTION, 1, 0);
    return FALSE;
}
static gboolean on_leave(GtkWidget *w, GdkEventCrossing *ev, gpointer data) {
    (void)w; (void)data; (void)ev;
    push_ev(EV_MOTION, 0, 0);
    return FALSE;
}
static void on_destroy(GtkWidget *w, gpointer data) {
    (void)w; (void)data;
    push_ev(EV_QUIT, 0, 0);
}
static gboolean on_delete(GtkWidget *w, GdkEvent *ev, gpointer data) {
    (void)ev; (void)data;
    gtk_widget_destroy(w);
    return TRUE;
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
            push_ev(EV_FILE, 0, 0);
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
    push_ev(EV_CLICK, ev->button, 0);
    return FALSE;
}
static gboolean on_motion(GtkWidget *w, GdkEventMotion *ev, gpointer data) {
    (void)w; (void)data;
    if (g_dragging) {
        push_ev(EV_DRAG, (int)ev->x - g_last_x, (int)ev->y - g_last_y);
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
static gboolean on_value_changed(GtkRange *r, gpointer data) {
    (void)data;
    if (g_updating_slider) return FALSE;
    double now = (double)g_get_monotonic_time() / 1e6;
    if (now - g_last_seek_sent < 0.08) return FALSE;
    g_last_seek_sent = now;
    push_ev(EV_TRAY, 1000 + (int)gtk_range_get_value(r), 0);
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
    g_object_set(playbin, "video-sink", vsink, NULL);
    gst_object_unref(vsink);
    /* Audio is optional: a missing autoaudiosink must not kill video. */
    GstElement *asink = gst_element_factory_make("autoaudiosink", "wv-audio");
    if (asink) {
        g_object_set(playbin, "audio-sink", asink, NULL);
        gst_object_unref(asink);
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
        gtk_widget_show(g_image_da);
        if (g_video_box) gtk_widget_hide(g_video_box);
        if (g_slider) gtk_widget_hide(g_slider);
        if (g_time) gtk_widget_hide(g_time);
        gtk_widget_queue_draw(g_image_da);
        return 1;
    } else if (is_video_ext(path)) {
        if (!ensure_pipeline()) return 0;
        apply_suburi();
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
        g_mode = WV_VIDEO;
        if (g_video_box) gtk_widget_show_all(g_video_box);
        gtk_widget_hide(g_image_da);
        if (g_slider) gtk_widget_show(g_slider);
        if (g_time) gtk_widget_show(g_time);
        if (gst_element_set_state(g_pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
            set_error("pipeline refused to start");
            return 0;
        }
        return 1;
    }
    set_error("unsupported file type");
    return 0;
}

/* ---------- public API ---------- */

int vw_boot(const char *title) {
    gtk_init(NULL, NULL);
    /* GTK calls setlocale(LC_ALL, ""), but state.json and Wind's str(frac)
       need a dot as the decimal separator. */
    setlocale(LC_NUMERIC, "C");
    gst_init(NULL, NULL);

    g_window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(g_window), title);
    gtk_window_set_default_size(GTK_WINDOW(g_window), 900, 560);
    gtk_window_set_position(GTK_WINDOW(g_window), GTK_WIN_POS_CENTER);
    gtk_widget_set_can_focus(g_window, TRUE);

    GtkWidget *overlay = gtk_overlay_new();
    gtk_container_add(GTK_CONTAINER(g_window), overlay);

    g_image_da = gtk_drawing_area_new();
    gtk_widget_set_hexpand(g_image_da, TRUE);
    gtk_widget_set_vexpand(g_image_da, TRUE);
    gtk_container_add(GTK_CONTAINER(overlay), g_image_da);
    g_signal_connect(g_image_da, "draw", G_CALLBACK(draw_image), NULL);

    ensure_pipeline();
    g_video_box = gtk_event_box_new();
    gtk_widget_set_hexpand(g_video_box, TRUE);
    gtk_widget_set_vexpand(g_video_box, TRUE);
    if (g_video_widget) gtk_container_add(GTK_CONTAINER(g_video_box), g_video_widget);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), g_video_box);

    gtk_widget_add_events(g_image_da, GDK_BUTTON_PRESS_MASK | GDK_BUTTON_RELEASE_MASK |
                                        GDK_POINTER_MOTION_MASK | GDK_SCROLL_MASK |
                                        GDK_ENTER_NOTIFY_MASK | GDK_LEAVE_NOTIFY_MASK);
    gtk_widget_add_events(g_video_box, GDK_BUTTON_PRESS_MASK | GDK_BUTTON_RELEASE_MASK |
                                        GDK_POINTER_MOTION_MASK | GDK_SCROLL_MASK |
                                        GDK_ENTER_NOTIFY_MASK | GDK_LEAVE_NOTIFY_MASK);
    g_signal_connect(g_image_da, "button-press-event", G_CALLBACK(on_press), NULL);
    g_signal_connect(g_image_da, "button-release-event", G_CALLBACK(on_release), NULL);
    g_signal_connect(g_image_da, "motion-notify-event", G_CALLBACK(on_motion), NULL);
    g_signal_connect(g_image_da, "scroll-event", G_CALLBACK(on_scroll), NULL);
    g_signal_connect(g_image_da, "enter-notify-event", G_CALLBACK(on_enter), NULL);
    g_signal_connect(g_image_da, "leave-notify-event", G_CALLBACK(on_leave), NULL);
    g_signal_connect(g_video_box, "button-press-event", G_CALLBACK(on_press), NULL);
    g_signal_connect(g_video_box, "button-release-event", G_CALLBACK(on_release), NULL);
    g_signal_connect(g_video_box, "motion-notify-event", G_CALLBACK(on_motion), NULL);
    g_signal_connect(g_video_box, "enter-notify-event", G_CALLBACK(on_enter), NULL);
    g_signal_connect(g_video_box, "leave-notify-event", G_CALLBACK(on_leave), NULL);

    /* HUD: top-left */
    g_hud = gtk_label_new("");
    gtk_widget_set_halign(g_hud, GTK_ALIGN_START);
    gtk_widget_set_valign(g_hud, GTK_ALIGN_START);
    gtk_widget_set_margin_start(g_hud, 10);
    gtk_widget_set_margin_top(g_hud, 8);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), g_hud);
    gtk_overlay_set_overlay_pass_through(GTK_OVERLAY(overlay), g_hud, TRUE);

    /* Tray: bottom */
    g_tray = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 5);
    gtk_widget_set_halign(g_tray, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(g_tray, GTK_ALIGN_END);
    gtk_widget_set_margin_bottom(g_tray, 8);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), g_tray);
    gtk_overlay_set_overlay_pass_through(GTK_OVERLAY(overlay), g_tray, FALSE);

    gtk_box_pack_start(GTK_BOX(g_tray), icon_button("document-open-symbolic", TRAY_OPEN), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(g_tray), icon_button("media-skip-backward-symbolic", TRAY_PREV), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(g_tray), icon_button("media-playback-start-symbolic", TRAY_PLAY), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(g_tray), icon_button("media-skip-forward-symbolic", TRAY_NEXT), FALSE, FALSE, 0);

    g_slider = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0.0, 1000.0, 1.0);
    gtk_range_set_value(GTK_RANGE(g_slider), 0);
    gtk_widget_set_size_request(g_slider, 220, -1);
    g_signal_connect(g_slider, "value-changed", G_CALLBACK(on_value_changed), NULL);
    gtk_box_pack_start(GTK_BOX(g_tray), g_slider, FALSE, FALSE, 0);

    g_time = gtk_label_new("00:00 / 00:00");
    gtk_box_pack_start(GTK_BOX(g_tray), g_time, FALSE, FALSE, 0);

    gtk_box_pack_start(GTK_BOX(g_tray), icon_button("view-fullscreen-symbolic", TRAY_FS), FALSE, FALSE, 0);

    /* styling: dark tray/HUD, light text */
    GtkCssProvider *css = gtk_css_provider_new();
    gtk_css_provider_load_from_data(css,
        "window { background-color: #0d0d0d; }"
        "#wv-tray { background-color: rgba(22,22,24,0.86); border-radius: 10px; padding: 6px 10px; }"
        "#wv-tray button { transition: background-color 150ms ease; border-radius: 6px; }"
        "#wv-tray button:hover { background-color: rgba(255,255,255,0.14); }"
        "#wv-tray button:active { background-color: rgba(255,255,255,0.24); }"
        "#wv-hud { color: rgba(255,255,255,0.92); font-size: 13px; "
                  "background-color: rgba(0,0,0,0.55); border-radius: 5px; padding: 4px 8px; }"
        "#wv-time { color: rgba(255,255,255,0.85); font-size: 12px; }"
        "scale trough { min-height: 4px; }", -1, NULL);
    gtk_style_context_add_provider_for_screen(gdk_screen_get_default(),
        GTK_STYLE_PROVIDER(css), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(css);
    gtk_widget_set_name(g_tray, "wv-tray");
    gtk_widget_set_name(g_hud, "wv-hud");
    gtk_widget_set_name(g_time, "wv-time");

    g_signal_connect(g_window, "key-press-event", G_CALLBACK(on_key), NULL);
    g_signal_connect(g_window, "destroy", G_CALLBACK(on_destroy), NULL);
    g_signal_connect(g_window, "delete-event", G_CALLBACK(on_delete), NULL);

    gtk_drag_dest_set(g_window, GTK_DEST_DEFAULT_ALL, NULL, 0, GDK_ACTION_COPY);
    gtk_drag_dest_add_uri_targets(g_window);
    g_signal_connect(g_window, "drag-data-received", G_CALLBACK(on_drag_data), NULL);

    gtk_widget_show_all(g_window);
    if (g_video_box) gtk_widget_hide(g_video_box);
    gtk_widget_grab_focus(g_window);
    return 1;
}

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

void vw_set_open_dir(const char *dir) {
    g_free(g_open_dir);
    g_open_dir = (dir && *dir) ? g_strdup(dir) : NULL;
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

void vw_set_title(const char *title) {
    if (!g_window || !title) return;
    const char *cur = gtk_window_get_title(GTK_WINDOW(g_window));
    if (!cur || strcmp(cur, title) != 0)
        gtk_window_set_title(GTK_WINDOW(g_window), title);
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
                                (GstSeekFlags)(GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_KEY_UNIT),
                                (gint64)(d * f));
}
void vw_seek_ms(int ms) {
    if (!g_pipeline || ms < 0) return;
    gst_element_seek_simple(g_pipeline, GST_FORMAT_TIME,
                            (GstSeekFlags)(GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_KEY_UNIT),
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
    gtk_widget_queue_draw(g_image_da);
}
void vw_pan(int dx, int dy) {
    g_pan_x += dx;
    g_pan_y += dy;
    gtk_widget_queue_draw(g_image_da);
}
void vw_rotate(int steps) {
    g_rot = ((g_rot + steps) % 4 + 4) % 4;
    gtk_widget_queue_draw(g_image_da);
}
void vw_reset_view(void) {
    g_zoom = 1.0;
    g_pan_x = 0.0;
    g_pan_y = 0.0;
    g_rot = 0;
    gtk_widget_queue_draw(g_image_da);
}
void vw_set_tray(int on) {
    if (on) {
        gtk_widget_show(g_tray);
        gtk_widget_show(g_hud);
    } else {
        gtk_widget_hide(g_tray);
        gtk_widget_hide(g_hud);
    }
}
void vw_hud(const char *text) {
    const char *cur = gtk_label_get_text(GTK_LABEL(g_hud));
    if (!cur || strcmp(cur, text) != 0)
        gtk_label_set_text(GTK_LABEL(g_hud), text);
}
void vw_time(const char *text) {
    const char *cur = gtk_label_get_text(GTK_LABEL(g_time));
    if (!cur || strcmp(cur, text) != 0)
        gtk_label_set_text(GTK_LABEL(g_time), text);
}
void vw_set_slider(int pos) {
    if (pos < 0) pos = 0;
    if (pos > 1000) pos = 1000;
    g_updating_slider = TRUE;
    gtk_range_set_value(GTK_RANGE(g_slider), pos);
    g_updating_slider = FALSE;
}
void vw_fs(void) {
    GdkWindow *win = gtk_widget_get_window(g_window);
    if (win && (gdk_window_get_state(win) & GDK_WINDOW_STATE_FULLSCREEN))
        gtk_window_unfullscreen(GTK_WINDOW(g_window));
    else
        gtk_window_fullscreen(GTK_WINDOW(g_window));
}
int vw_open_dialog(void) {
    GtkWidget *dialog = gtk_file_chooser_dialog_new("Открыть", GTK_WINDOW(g_window),
        GTK_FILE_CHOOSER_ACTION_OPEN, "_Отмена", GTK_RESPONSE_CANCEL, "_Открыть", GTK_RESPONSE_ACCEPT, NULL);
    gtk_file_chooser_set_select_multiple(GTK_FILE_CHOOSER(dialog), FALSE);
    if (g_open_dir && g_file_test(g_open_dir, G_FILE_TEST_IS_DIR))
        gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(dialog), g_open_dir);
    if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
        gchar *path = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dialog));
        if (path) {
            g_free(g_selected);
            g_selected = path;
            push_ev(EV_FILE, 0, 0);
            gtk_widget_destroy(dialog);
            return 1;
        }
    }
    gtk_widget_destroy(dialog);
    return 0;
}
const char *vw_selected(void) { return g_selected ? g_selected : ""; }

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

int vw_pump(void) {
    while (gtk_events_pending())
        gtk_main_iteration_do(FALSE);
    if (g_evh == g_evt) return EV_NONE;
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
    if (g_open_dir) {
        g_free(g_open_dir);
        g_open_dir = NULL;
    }
}

/* glibc passes the process arguments to ELF constructors. */
__attribute__((constructor))
static void capture_args(int argc, char **argv, char **envp) {
    (void)envp;
    g_argc = argc;
    g_argv = argv;
}
