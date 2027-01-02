/* Smoke test without the Wind compiler: builds the same chrome
   ui.wnd builds (wind-gtk window, overlay, HUD, tray, slider),
   attaches the media surface, then opens a photo and a video.
   Run through tests/smoke.sh under Xvfb. */
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "../native/windview.h"
#include "wind_gtk.h"

static int failures = 0;
static void check(const char *name, int ok) {
    printf("%s %s\n", ok ? "ok  " : "FAIL", name);
    if (!ok) failures++;
}

static void pump_ms(int ms) {
    for (int i = 0; i < ms / 20; i++) {
        wg_pump();
        vw_media_pump();
        usleep(20000);
    }
}

int main(int argc, char **argv) {
    if (argc < 4) {
        fprintf(stderr, "usage: smoke IMAGE VIDEO BROKEN_VIDEO\n");
        return 2;
    }
    const char *image = argv[1], *video = argv[2], *broken = argv[3];

    wg_init();
    vw_init_media();

    int win = wg_window("WindView", 900, 560);
    int overlay = wg_overlay();
    int stage = wg_box(0, 0);
    wg_set_size(stage, 900, 560);
    wg_set_child(overlay, stage);
    wg_set_child(win, overlay);
    wg_set_name(overlay, "wv-stage");

    check("media surface attaches to wv-stage", vw_attach_stage() == 1);
    check("video sink is gtksink", !strcmp(vw_video_sink(), "gtksink"));

    int hud = wg_label("");
    wg_set_align(hud, 1, 1);
    wg_overlay_add(overlay, hud, 1);
    int tray = wg_box(1, 5);
    wg_set_align(tray, 3, 2);
    wg_overlay_add(overlay, tray, 0);
    wg_box_pack(tray, wg_icon_button("document-open-symbolic"), 0, 0, 0);
    wg_box_pack(tray, wg_icon_button("media-playback-start-symbolic"), 0, 0, 0);
    int slider = wg_slider(0, 1000, 1);
    wg_box_pack(tray, slider, 0, 0, 0);
    wg_show_all(win);
    vw_media_show();
    pump_ms(200);

    check("photo opens", vw_show_image(image) == 1 && vw_mode() == WV_IMAGE);
    vw_set_zoom(2.0);
    vw_pan(10, -5);
    vw_rotate(1);
    vw_reset_view();
    pump_ms(200);
    check("window screenshot", vw_shot("smoke-photo.png") == 1);

    check("missing photo fails with an error",
          vw_show_image("no-such-file.png") == 0 && vw_last_error()[0] != '\0');

    const char *sub = vw_find_sub(video);
    check("sibling subtitle found", sub[0] != '\0');
    vw_set_sub(sub);
    vw_set_resume(0);
    vw_set_volume(60);
    check("video starts", vw_play(video) == 1 && vw_mode() == WV_VIDEO);
    pump_ms(1500);
    check("video duration known", vw_duration() > 0);
    check("video position advances", vw_position() > 0);
    check("video screenshot", vw_shot("smoke-video.png") == 1);
    vw_toggle();
    pump_ms(200);
    check("pause works", vw_playing() == 0);
    vw_toggle();
    vw_seek_frac(0.5);
    pump_ms(400);
    printf("seek pos=%d dur=%d playing=%d\n", vw_position(), vw_duration(), vw_playing()); check("seek works", vw_position() > vw_duration() / 4);
    vw_set_rate(1.5);
    pump_ms(300);

    vw_seek_ms(1000);
    pump_ms(400);
    vw_toggle(); /* pause */
    pump_ms(300);
    int before_step = vw_position();
    vw_step_frame(1);
    pump_ms(400);
    printf("step %d -> %d\n", before_step, vw_position());
    check("frame step moves forward", vw_position() > before_step);
    check("frame step pauses", vw_playing() == 0);
    check("save video frame", vw_save_frame("frame-video.png") == 1);
    check("pictures dir known", vw_pictures_dir()[0] != '\0');

    check("photo again after video", vw_show_image(image) == 1);
    check("save photo frame", vw_save_frame("frame-photo.png") == 1);
    FILE *trash_me = fopen("trash-me.txt", "w");
    if (trash_me) { fputs("x", trash_me); fclose(trash_me); }
    check("trash moves the file",
          vw_trash("trash-me.txt") == 1 && access("trash-me.txt", F_OK) != 0);
    pump_ms(200);
    check("video again after photo", vw_play(video) == 1);
    pump_ms(800);
    check("video plays again", vw_position() > 0 || vw_playing() == 1);

    /* A broken file must surface an error, not a silent black box.
       playbin may accept the URI and fail on the bus instead. */
    int started = vw_play(broken);
    int saw_error = 0;
    for (int i = 0; i < 100 && !saw_error; i++) {
        wg_pump();
        if (vw_media_pump() == MV_MEDIA_ERR) saw_error = 1;
        usleep(20000);
    }
    check("broken video reports an error",
          (!started && vw_last_error()[0] != '\0') || saw_error);

    check("atomic write", vw_write_atomic("smoke-state.json", "{\"folder\":\"x\"}") == 1);
    FILE *f = fopen("smoke-state.json", "r");
    char buf[64] = "";
    if (f) {
        size_t n = fread(buf, 1, sizeof buf - 1, f);
        buf[n] = '\0';
        fclose(f);
    }
    check("atomic write content", !strcmp(buf, "{\"folder\":\"x\"}"));

    const char *info = vw_file_info(image);
    check("file info has dimensions", strstr(info, "64 x 48") != NULL);
    const char *exif = vw_exif_info("exif.jpg");
    printf("exif:\n%s\n", exif);
    check("exif camera", strstr(exif, "TestCam X100") != NULL);
    check("exif exposure", strstr(exif, "1/125") != NULL);
    check("exif aperture", strstr(exif, "f/2.8") != NULL);
    check("exif iso", strstr(exif, "ISO: 200") != NULL);
    check("exif orientation", strstr(exif, "Orientation: 6") != NULL);
    check("exif empty for png", vw_exif_info(image)[0] == '\0');

    check("scan finds media", vw_scan(".") >= 2);
    vw_shutdown();
    printf(failures ? "SMOKE FAILED (%d)\n" : "SMOKE OK\n", failures);
    return failures ? 1 : 0;
}
