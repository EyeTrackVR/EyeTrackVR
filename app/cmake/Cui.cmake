# What the app does differently from CUI as it ships
target_include_directories(cui PRIVATE "${cui_SOURCE_DIR}/src" "${CMAKE_CURRENT_SOURCE_DIR}/src/ui")

# Changes the text of one of CUI's sources, kept in the variable code. Stops when CUI has something else there
function(etvr_cui_change old new)
    string(FIND "${code}" "${old}" at)
    if(at EQUAL -1)
        message(FATAL_ERROR "CUI has changed, see cmake/Cui.cmake: ${old}")
    endif()
    string(REPLACE "${old}" "${new}" code "${code}")
    set(code "${code}" PARENT_SCOPE)
endfunction()

# Builds the changed text in the source's place
function(etvr_cui_use_changed file)
    cmake_path(GET file FILENAME name)
    cmake_path(GET file PARENT_PATH folder)
    file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/cui/${name}" CONTENT "${code}" @ONLY)
    get_target_property(sources cui SOURCES)
    list(REMOVE_ITEM sources "${file}")
    set_target_properties(cui PROPERTIES SOURCES "${sources}")
    target_sources(cui PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/cui/${name}")
    target_include_directories(cui PRIVATE "${cui_SOURCE_DIR}/${folder}")  # it includes by paths from there
endfunction()

# A new picture asks for one more frame, also when this frame shows it. With a live preview that never ends: it was drawn
# at the display's rate, not at the page's
file(READ "${cui_SOURCE_DIR}/src/cui_widgets.c" code)
etvr_cui_change("packed);\n    }\n    cui_request_redraw(ui);" "packed);\n    }\n    if (!ui->in_frame) cui_request_redraw(ui);")
etvr_cui_use_changed(src/cui_widgets.c)

if(NOT APPLE)
    return()  # the others draw on the GPU
endif()

# On macOS a window's first frame on the GPU takes 230 MB of memory for the graphics driver, so CUI draws there itself. The
# rest makes that cheaper than the GPU was
file(READ "${cui_SOURCE_DIR}/src/render/cui_render_sw.c" code)
etvr_cui_change("/* Fast path for axis aligned quads" "#include \"cui_sw_fast.h\"\n\n/* Fast path for axis aligned quads")
# One color also between a line's round corners, where every pixel was measured: the ring around the gaze dot is all corner
etvr_cui_change("#define CUI__DEEP(xx) " "                const float deep_r = rmax - inset, deep_y = ay - (hh - rmax);
                const float deep_x = deep_y > 0 && deep_y < deep_r ? hw - rmax + sqrtf(deep_r * deep_r - deep_y * deep_y) - 0.01f : -1.0f;
#define CUI__DEEP(xx) (fabsf(v0->lx + (((float)(xx) + 0.5f) - qx0)) <= deep_x) || ")
etvr_cui_change("for (int k = 0; k < n; k++) memcpy(p + (size_t)k * 4, opaque, 4);" "cui__sw_fill(p, n, opaque);")
etvr_cui_change("for (int x = 0, n = x1 - x0; x < n; x++) memcpy(row + (size_t)x * 4, c4, 4);" "cui__sw_fill(row, x1 - x0, c4);")
# Eight new threads for every frame of a live preview cost more than they save: at least half a megapixel for each
etvr_cui_change("    if (threads > h / 16) threads" "    threads = CUI_MIN(threads, 1 + (x1 - x0) * h / 500000);\n    if (threads > h / 16) threads")
etvr_cui_change("    int damage[4]; " "    int parts[CUI__SW_PARTS][4], part_count;  /* what it consists of */\n    int damage[4]; ")
etvr_cui_change("#include \"cui/cui_render.h\"\n" "#include \"cui/cui_render.h\"\n#include \"cui_sw_window.h\"\n")
string(FIND "${code}" "        /* one span of changed tiles per tile row" begin)
string(FIND "${code}" "        (void)dirty_tiles;\n" end)
if(begin EQUAL -1 OR end LESS begin)
    message(FATAL_ERROR "CUI has changed, see cmake/Cui.cmake: changed tiles")
endif()
math(EXPR length "${end} - ${begin}")
string(SUBSTRING "${code}" ${begin} ${length} spans)
etvr_cui_change("${spans}        (void)dirty_tiles;\n" "        for (int i = 0; i < tw * th; i++) r->force[i] |= r->tiles[i] != r->prev[i];
        r->part_count = cui__sw_changed_parts(r->force, tw, th, r->parts);
        for (int i = 0; i < r->part_count; i++) {
            int *part = r->parts[i];
            part[0] *= CUI__SW_TILE; part[1] *= CUI__SW_TILE;
            part[2] = CUI_MIN(width, part[2] * CUI__SW_TILE); part[3] = CUI_MIN(height, part[3] * CUI__SW_TILE);
            cui__sw_paint_rect(r, dd, pixels, width, height, stride, fmt, part[0], part[1], part[2], part[3]);
            r->damage[0] = CUI_MIN(r->damage[0], part[0]); r->damage[1] = CUI_MIN(r->damage[1], part[1]);
            r->damage[2] = CUI_MAX(r->damage[2], part[2]); r->damage[3] = CUI_MAX(r->damage[3], part[3]);
        }\n")
etvr_cui_change("    r->damage[0] = width; r->damage[1] = height;" "    r->part_count = full ? -1 : 0;\n    r->damage[0] = width; r->damage[1] = height;")

# Live pictures behind the frame, see src/ui/cui_sw_window.h. Live: written again as a whole after it was made, and opaque
etvr_cui_change("    bool used;\n} cui__sw_tex;" "    bool used, live;\n    unsigned version;\n} cui__sw_tex;")
etvr_cui_change("struct cui_sw_renderer {" "struct cui_sw_renderer {
    cui__sw_under under[CUI__SW_UNDER];
    int under_count;
    unsigned versions;
    bool under_on, under_changed, punch;   /* punch: while the window's frame is drawn, and not a screenshot */")
etvr_cui_change("t->used = true;" "t->used = true; t->live = false; t->version = 0;")
etvr_cui_change("(size_t)(cx1 - cx0) * (size_t)bpp);\n    }\n" "(size_t)(cx1 - cx0) * (size_t)bpp);\n    }
    t->version = ++r->versions;
    t->live = r->under_on && t->fmt == CUI_TEXTURE_RGBA8 && x == 0 && y == 0 && w == t->w && h == t->h;
    for (size_t i = 0, n = (size_t)t->w * (size_t)t->h; t->live && i < n; i++) t->live = t->data[i * 4 + 3] == 255;\n")
etvr_cui_change("    for (int i = 0; i < tw * th; i++) { tiles[i] = seed; force[i] = 0; }" "    for (int i = 0; i < tw * th; i++) { tiles[i] = seed; force[i] = 0; }
    r->under_count = 0;
    r->under_changed = false;")
etvr_cui_change("                break;
            }
        for (uint32_t k = 0;" "                break;
            }
        if (cui__sw_note_under(r, dd, ci)) {
            r->under_changed |= tex_changed;
            tex_changed = false;
            ch = ~ch;
        }
        for (uint32_t k = 0;")
etvr_cui_change("&r->tex[slot] : NULL;\n" "&r->tex[slot] : NULL;
        if (r->punch && cui__sw_is_under(r, ci)) {
            cui__sw_punch(job, &dd->vertices[dd->indices[cmd->index_offset]], cx0, cy0, cx1, cy1);
            continue;
        }\n")
etvr_cui_change("    if (full) {\n" "    r->punch = true;\n    if (full) {\n")
etvr_cui_change("    uint64_t *t = r->prev; r->prev" "    r->punch = false;
    for (int i = 0; i < r->under_count && r->under_changed && !full; i++) {
        const float *rect = r->under[i].rect;
        r->damage[0] = CUI_MIN(r->damage[0], CUI_MAX(0, (int)rect[0])); r->damage[1] = CUI_MIN(r->damage[1], CUI_MAX(0, (int)rect[1]));
        r->damage[2] = CUI_MAX(r->damage[2], CUI_MIN(width, (int)rect[2])); r->damage[3] = CUI_MAX(r->damage[3], CUI_MIN(height, (int)rect[3]));
    }
    uint64_t *t = r->prev; r->prev")

# What src/ui/cui_sw_window.h promises
string(APPEND code "
int cui__sw_last_parts(const cui_sw_renderer *r, const int (**parts)[4]) {
    *parts = r->parts;
    return r->part_count;
}
int cui__sw_last_under(const cui_sw_renderer *r, const cui__sw_under **under) {
    *under = r->under;
    return r->under_count;
}
void cui__sw_set_under(cui_sw_renderer *r, bool on) { r->under_on = on; }\n")
etvr_cui_use_changed(src/render/cui_render_sw.c)

file(READ "${cui_SOURCE_DIR}/src/platform/cui_app.c" code)
etvr_cui_change("free(app->sw_pixels);" "cui__sw_free_pixels(app->sw_pixels, app->sw_w, app->sw_h);")
etvr_cui_change("app->sw_pixels = malloc((size_t)w * (size_t)h * 4);" "app->sw_pixels = cui__sw_new_pixels(w, h);")
etvr_cui_change("#include \"cui_platform.h\"\n" "#include \"cui_platform.h\"\n#include \"cui_sw_window.h\"\n")
# What a click changes shows at once, and not one or two of the display's periods later
etvr_cui_change("void cui__app_render(cui_app *app) {\n" "static bool cui__clicked;  /* in the frame before this one */\n
void cui__app_render(cui_app *app) {\n    cui__clicked = app->ui->mreleased[0];\n")
etvr_cui_change("left > 0.0005 && app->running;" "left > 0.0005 && app->running && !cui__clicked && !app->ui->mreleased[0];")
etvr_cui_use_changed(src/platform/cui_app.c)

# Cmd+W first shows the close button pressed, for 0.1 s of nothing else
file(READ "${cui_SOURCE_DIR}/src/platform/cui_app_cocoa.m" code)
etvr_cui_change("[[NSWindow alloc] init" "[[ETVRWindow alloc] init")
etvr_cui_change("@interface CUIPlat :" "@interface ETVRWindow : NSWindow
@end
@implementation ETVRWindow
- (void)performClose:(id)sender { (void)sender; [self.delegate windowShouldClose:self]; }
@end

@interface CUIPlat :")
etvr_cui_use_changed(src/platform/cui_app_cocoa.m)
# The window's software pictures go to the screen by src/ui/cui_present_mac.m. CUI's own way keeps another name, unused
set_source_files_properties("${CMAKE_CURRENT_BINARY_DIR}/cui/cui_app_cocoa.m" TARGET_DIRECTORY cui PROPERTIES COMPILE_FLAGS "-fobjc-arc"
    COMPILE_DEFINITIONS "cui__plat_present=cui__cocoa_present;cui__plat_present_part=cui__cocoa_present_part")
set(present "${CMAKE_CURRENT_SOURCE_DIR}/src/ui/cui_present_mac.m")
target_sources(cui PRIVATE "${present}")
set_source_files_properties("${present}" TARGET_DIRECTORY cui PROPERTIES COMPILE_FLAGS "-fobjc-arc")
target_link_libraries(cui PUBLIC "-framework IOSurface")
