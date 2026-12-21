#ifndef SATURN_RUNTIME_SETTINGS_H
#define SATURN_RUNTIME_SETTINGS_H

enum { SATURN_MIN_WINDOW_WIDTH = 640, SATURN_MIN_WINDOW_HEIGHT = 480 };

/* Shared presentation settings. These do not change Saturn hardware state. */
typedef struct saturn_runtime_settings {
    int window_width,window_height;
    int fullscreen;
    int internal_scale;       /* 1..4 times native rendering resolution */
    int texture_filter;       /* 0 nearest, 1 bilinear */
    int antialiasing;         /* 0 off, 1 FXAA */
    int model_smoothing;      /* 0 native, 1 supersampled model edges */
    int interpolation;
    int target_hz;            /* preferred 60..240 Hz, retained when disabled */
    int volume;               /* 0..100, applied only to host playback */
    int muted;
    int aspect_mode;          /* 0 4:3 authentic, 1 integer scale, 2 fill window */
    int present_filter;       /* 0 nearest, 1 sharp bilinear, 2 bilinear */
    int mesh_transparency;    /* 0 original checkerboard, 1 smooth alpha blend */
    int pixel_upscaler;       /* 0 off, 1 xBR smooth pixel art */
    int crt_mode;             /* 0 off, 1 scanlines, 2 CRT Trinitron + glow */
    int color_mode;           /* 0 native, 1 vivid, 2 warm CRT */
    int controller_layout;    /* 0 PS5/Princess Crown, 1 PS5/Vanillaware, 2 Saturn Classic */
    int gpu_preference;       /* 0 auto (prefer discrete), 1 integrated (eco), 2 discrete */
    int skip_bios;            /* 0 full Saturn BIOS boot, 1 skip BIOS logo (fast boot) */
} saturn_runtime_settings;

void saturn_settings_defaults(saturn_runtime_settings *settings);
void saturn_settings_normalize(saturn_runtime_settings *settings);
int saturn_settings_load(saturn_runtime_settings *settings,const char *path);
int saturn_settings_save(const saturn_runtime_settings *settings,const char *path);

#endif
