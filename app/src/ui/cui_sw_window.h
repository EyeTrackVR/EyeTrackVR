/* What CUI's software renderer tells the window about a frame: cmake/Cui.cmake adds the functions to cui_render_sw.c */
#pragma once
#include "cui/cui_render.h"

enum { CUI__SW_PARTS = 16, CUI__SW_UNDER = 8 };

/* x0, y0, x1, y1 in pixels of each changed part. -1: all may have changed */
int cui__sw_last_parts(const cui_sw_renderer *r, const int (**parts)[4]);

/* A live picture: the frame is clear where it belongs, and the window shows it from behind. So a new one costs neither
 * stretching nor a redraw of anything, whatever the frame has on top of it */
typedef struct cui__sw_under {
    int command;            /* its place in the frame's draw commands */
    cui_texture texture;
    unsigned version;       /* another one has other pixels */
    const uint8_t *rgba;    /* opaque; until the next frame */
    int w, h;
    float rect[4], uv[4];   /* x0, y0, x1, y1. rect: whole pixels, uv: may be beyond 0 to 1 */
} cui__sw_under;

/* Off unless a window asks for it */
void cui__sw_set_under(cui_sw_renderer *r, bool on);
int cui__sw_last_under(const cui_sw_renderer *r, const cui__sw_under **under);

/* The window's pixels, outside of the heap: that keeps large blocks when they are freed, 200 MB after a window was dragged
 * larger. In cui_present_mac.m */
uint8_t *cui__sw_new_pixels(int w, int h);
void cui__sw_free_pixels(uint8_t *pixels, int w, int h);
