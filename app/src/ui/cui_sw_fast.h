/* For CUI's software renderer: cmake/Cui.cmake adds this to cui_render_sw.c */

/* The changed tiles as rectangles, in tiles: x0, y0, x1, y1. CUI painted all from a row's first changed tile to its last,
 * which with two live previews is also everything between and below them. Clears the marks */
static int cui__sw_changed_parts(uint8_t *changed, int tw, int th, int parts[CUI__SW_PARTS][4]) {
    int count = 0, x0 = tw, y0 = th, x1 = 0, y1 = 0;
    for (int ty = 0; ty < th; ty++)
        for (int tx = 0; tx < tw; tx++) {
            if (!changed[ty * tw + tx]) continue;
            int right = tx + 1, down = ty + 1;
            while (right < tw && changed[ty * tw + right]) right++;
            for (; down < th; down++) {
                int x = tx;
                while (x < right && changed[down * tw + x]) x++;
                if (x < right) break;
            }
            for (int y = ty; y < down; y++) memset(changed + y * tw + tx, 0, (size_t)(right - tx));
            x0 = CUI_MIN(x0, tx); y0 = CUI_MIN(y0, ty); x1 = CUI_MAX(x1, right); y1 = CUI_MAX(y1, down);
            if (count < CUI__SW_PARTS) {
                int *part = parts[count];
                part[0] = tx; part[1] = ty; part[2] = right; part[3] = down;
            }
            count++;
        }
    if (count <= CUI__SW_PARTS) return count;
    parts[0][0] = x0; parts[0][1] = y0; parts[0][2] = x1; parts[0][3] = y1;   /* too many: every one costs a look at all quads */
    return 1;
}

static void cui__sw_fill(uint8_t *p, int n, const uint8_t color[4]) {
    uint8_t block[32];
    for (int i = 0; i < 32; i++) block[i] = color[i & 3];
    for (; n >= 8; n -= 8, p += 32) memcpy(p, block, 32);
    memcpy(p, block, (size_t)n * 4);
}

/* A draw command that is only one live picture, drawn as it is. Notes it for the window */
static bool cui__sw_note_under(cui_sw_renderer *r, const cui_draw_data *dd, int command) {
    const cui_draw_cmd *cmd = &dd->commands[command];
    const int slot = (int)cmd->texture - 1;
    if (!r->under_on || r->under_count == CUI__SW_UNDER || cmd->index_count != 6) return false;
    if (slot < 0 || slot >= r->tex_count || !r->tex[slot].used || !r->tex[slot].live) return false;
    const uint32_t *ix = dd->indices + cmd->index_offset;
    if (ix[3] != ix[0] || ix[4] != ix[2] || ix[1] != ix[0] + 1 || ix[2] != ix[0] + 2 || ix[5] != ix[0] + 3) return false;
    const cui_vertex *q = &dd->vertices[ix[0]];
    for (int i = 0; i < 4; i++)
        if ((q[i].color.r & q[i].color.g & q[i].color.b & q[i].color.a) != 255) return false;
    if ((int)(q->mode + 0.5f) != CUI_SHADE_IMAGE) return false;
    if (q[0].y != q[1].y || q[1].x != q[2].x || q[2].y != q[3].y || q[3].x != q[0].x) return false;
    if (q[0].x >= q[2].x || q[0].y >= q[2].y) return false;
    /* to whole pixels outwards: beyond a texture's edge is more of its last row */
    const float x0 = floorf(q[0].x), y0 = floorf(q[0].y), x1 = ceilf(q[2].x), y1 = ceilf(q[2].y);
    const float du = (q[2].u - q[0].u) / (q[2].x - q[0].x), dv = (q[2].v - q[0].v) / (q[2].y - q[0].y);
    const cui__sw_tex *tex = &r->tex[slot];
    r->under[r->under_count++] = (cui__sw_under){ command, cmd->texture, tex->version, tex->data, tex->w, tex->h,
                                                 { x0, y0, x1, y1 },
                                                 { q[0].u + (x0 - q[0].x) * du, q[0].v + (y0 - q[0].y) * dv,
                                                   q[2].u + (x1 - q[2].x) * du, q[2].v + (y1 - q[2].y) * dv } };
    return true;
}

static bool cui__sw_is_under(const cui_sw_renderer *r, int command) {
    for (int i = 0; i < r->under_count; i++)
        if (r->under[i].command == command) return true;
    return false;
}

/* Clears the rounded rectangle of a picture that is shown from behind */
static void cui__sw_punch(const cui__sw_job *job, const cui_vertex *v, int cx0, int cy0, int cx1, int cy1) {
    const int x0 = CUI_MAX(cx0, (int)floorf(v[0].x)), x1 = CUI_MIN(cx1, (int)ceilf(v[2].x));
    const int y0 = CUI_MAX(cy0, (int)floorf(v[0].y)), y1 = CUI_MIN(cy1, (int)ceilf(v[2].y));
    const float round = CUI_MAX(CUI_MAX(v->r_tl, v->r_tr), CUI_MAX(v->r_br, v->r_bl));
    for (int y = y0; y < y1; y++) {
        uint8_t *p = job->pixels + (size_t)y * (size_t)job->stride + (size_t)x0 * 4;
        const float ly = v->ly + ((float)y + 0.5f - v->y);
        const bool straight = fabsf(ly) <= v->hh - 0.5f - round;   /* no corner on this line */
        for (int x = x0; x < x1; x++, p += 4) {
            const float lx = v->lx + ((float)x + 0.5f - v->x);
            if (straight && fabsf(lx) <= v->hw - 0.5f) {
                memset(p, 0, 4);
                continue;
            }
            const float left = 1.0f - cui__sat(0.5f - cui__sd_rrect(lx, ly, v->hw, v->hh, v->r_tl, v->r_tr, v->r_br, v->r_bl));
            for (int c = 0; c < 4; c++) p[c] = (uint8_t)((float)p[c] * left + 0.5f);
        }
    }
}
