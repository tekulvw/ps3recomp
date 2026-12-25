/* RSX_ENGINE_FLASH_PROBE=1 (opt-in diagnostic): name the draw inputs that are
 * different for a moment and then come back. An object that shows a wrong
 * colour for one picture has some input that was steady, differed in that
 * picture, and is steady again afterwards; a normally animated input is never
 * steady and is not reported.
 *
 * Every depth-tested draw ("all": every draw) is recognised from picture to
 * picture by its fragment program, first sampled texture, per-instance array
 * addresses, transform constants 0-2 and its number among draws with the same
 * ones. Compared for each: the transform constants its vertex program reads,
 * the fragment program's inline constants, the current values and the first
 * bytes of the vertex arrays it reads, and the registers and first bytes of
 * the textures it samples. Equal for three pictures or more, then different
 * for at most three, then equal again is one line. A draw that is left out of
 * at most three pictures is a line too. Contents of render targets, and bytes
 * past the compared ones, are not seen.
 *
 * With RSX_ENGINE_VTX_PROBE_WATCH=1 the first reported memory input becomes
 * the write watch, which names its writer when it happens again. Included
 * from rsx_draw_engine.c; nothing is allocated or compared while it is off. */
enum {
    FLASH_VC = 0, FLASH_FC = FLASH_VC + RSX_DSP_NUM_CONSTANTS, FLASH_MAX_FC = 128,
    FLASH_CUR = FLASH_FC + FLASH_MAX_FC, FLASH_ARR = FLASH_CUR + 16,
    FLASH_TXR = FLASH_ARR + 16, FLASH_TXD = FLASH_TXR + 16, FLASH_FIELDS = FLASH_TXD + 16,
    FLASH_ITEMS = 8192, FLASH_PENDING = 512, FLASH_BYTES = 512, FLASH_HOLD = 3, FLASH_LINES = 4000
};
typedef struct {
    u64 key;                       /* 0: free */
    u32 last, since;               /* last picture drawn; first of an unbroken run */
    u32 hash[FLASH_FIELDS];
    u8 run[FLASH_FIELDS];          /* pictures in a row with this hash */
} flash_item;
typedef struct {
    flash_item* item;              /* NULL: free */
    u32 field, frame, frames, bytes, ea;
    const u8* p;                   /* guest bytes, NULL for register values */
    int at_flip;                   /* -1 not looked, 0 still as drawn, 1 changed since */
    unsigned long long ms;
    u8 was[FLASH_BYTES];
} flash_pending;
static int s_flash_on = -1;
static flash_item* s_flash_items;
static flash_pending* s_flash_pending;
static u32 s_flash_frame = 1, s_flash_used, s_flash_lines, s_flash_draw, s_flash_full;

static int eng_flash_on(void)
{
    if (s_flash_on < 0) {
        const char* e = getenv("RSX_ENGINE_FLASH_PROBE");
        s_flash_on = !e || !*e || !strcmp(e, "0") ? 0 : !strcmp(e, "all") ? 2 : 1;
        if (s_flash_on) {
            s_flash_items = (flash_item*)calloc(FLASH_ITEMS, sizeof *s_flash_items);
            s_flash_pending = (flash_pending*)calloc(FLASH_PENDING, sizeof *s_flash_pending);
            if (!s_flash_items || !s_flash_pending) s_flash_on = 0;
            fprintf(stderr, "[flash probe] %s\n", s_flash_on ? "on" : "off: no memory");
        }
    }
    return s_flash_on;
}
static unsigned long long eng_flash_ms(void)
{
    struct timespec ts;
    return timespec_get(&ts, TIME_UTC) ? (unsigned long long)ts.tv_sec * 1000u + (unsigned long long)ts.tv_nsec / 1000000u : 0;
}
static u64 eng_flash_mix(u64 h, const void* data, u32 bytes)
{
    const u8* p = (const u8*)data;
    for (; bytes >= 8; bytes -= 8, p += 8) {
        u64 w; memcpy(&w, p, 8);
        h = (h ^ w) * 0x9E3779B97F4A7C15ull; h ^= h >> 32;
    }
    for (; bytes; bytes--) { h = (h ^ *p++) * 0x9E3779B97F4A7C15ull; h ^= h >> 32; }
    return h;
}
static int eng_flash_line(void)
{
    if (s_flash_lines >= FLASH_LINES) return 0;
    if (++s_flash_lines == FLASH_LINES) fprintf(stderr, "[flash probe] last line: limit reached\n");
    return 1;
}
static void eng_flash_name(u32 f, char* out, size_t n)
{
    if (f < FLASH_FC) snprintf(out, n, "vertex constant c%u", f - FLASH_VC);
    else if (f < FLASH_CUR) snprintf(out, n, "fragment constant %u", f - FLASH_FC);
    else if (f < FLASH_ARR) snprintf(out, n, "current value a%u", f - FLASH_CUR);
    else if (f < FLASH_TXR) snprintf(out, n, "vertex array a%u", f - FLASH_ARR);
    else if (f < FLASH_TXD) snprintf(out, n, "texture %u registers", f - FLASH_TXR);
    else snprintf(out, n, "texture %u bytes", f - FLASH_TXD);
}
/* Sixteen bytes: constants as numbers, registers as words, memory as it is. */
static void eng_flash_value(u32 f, const u8* v, u32 at, u32 bytes)
{
    for (u32 i = at; i < at + 16u && i + 4u <= bytes; i += 4) {
        u32 w; float x;
        memcpy(&w, v + i, 4); memcpy(&x, v + i, 4);
        if (f < FLASH_ARR) fprintf(stderr, " %.9g", x);
        else if (f >= FLASH_TXR && f < FLASH_TXD) fprintf(stderr, " %08X", w);
        else fprintf(stderr, " %02X%02X%02X%02X", v[i], v[i + 1], v[i + 2], v[i + 3]);
    }
}
static flash_pending* eng_flash_find(const flash_item* it, u32 field)
{
    for (u32 i = 0; i < FLASH_PENDING; i++)
        if (s_flash_pending[i].item == it && s_flash_pending[i].field == field) return &s_flash_pending[i];
    return NULL;
}
/* One input of the draw `it`: `data` is what the draw uses, `p` its place in
 * guest memory when it has one. run[] is 255 while a different value is held. */
static void eng_flash_field(flash_item* it, u64 fp_hash, u32 field, const void* data,
                            u32 bytes, const u8* p)
{
    const u64 h64 = eng_flash_mix(field + 1u, data, bytes);
    /* mix already folded the high word into the low one. */
    const u32 h = (u32)h64;
    u8* run = &it->run[field];
    if (*run == 255) {
        flash_pending* w = eng_flash_find(it, field);
        if (w && it->hash[field] == h) {
            *run = 1;
            if (eng_flash_line()) {
                char name[40];
                const u8* now = (const u8*)data;
                u32 at = 0;
                eng_flash_name(field, name, sizeof name);
                while (at < w->bytes && at < bytes && w->was[at] == now[at]) at++;
                at &= ~15u;
                char where[24] = "";
                if (w->ea) snprintf(where, sizeof where, " ea 0x%08X", w->ea);
                fprintf(stderr, "[flash probe] t=%llu picture %u for %u: fp %016llx draw %u %s%s%s +0x%X:",
                        w->ms, w->frame, s_flash_frame - w->frame, (unsigned long long)fp_hash, s_flash_draw,
                        name, where, w->at_flip < 0 ? "" : w->at_flip ? " (rewritten by the flip)" : " (same at the flip)", at);
                eng_flash_value(field, w->was, at, w->bytes);
                fputs(" ; normally", stderr);
                eng_flash_value(field, now, at, bytes);
                fputc('\n', stderr);
            }
            if (w->ea) eng_vtx_probe_watch(w->ea, w->bytes);
            w->item = NULL;
        } else if (!w || s_flash_frame - w->frame >= FLASH_HOLD) {
            if (w) w->item = NULL;
            it->hash[field] = h; *run = 1;
        }
        return;
    }
    if (it->hash[field] == h) { if (*run < 254) ++*run; return; }
    if (*run >= 3) {
        for (u32 i = 0; i < FLASH_PENDING; i++) {
            flash_pending* w = &s_flash_pending[i];
            if (w->item && s_flash_frame - w->frame <= FLASH_HOLD) continue;
            w->item = it; w->field = field; w->frame = s_flash_frame;
            w->bytes = bytes < FLASH_BYTES ? bytes : FLASH_BYTES;
            memcpy(w->was, data, w->bytes);
            w->p = p; w->at_flip = -1; w->ms = eng_flash_ms();
            w->ea = p && vm_base ? (u32)(p - vm_base) : 0;
            *run = 255;
            return;
        }
    }
    it->hash[field] = h; *run = 1;
}
static void eng_flash_draw(u64 fp_hash, const rsx_be_render_state* rs,
                           const rsx_vertex_layout_plan* layout, u32 tex_used)
{
    if (s_flash_on == 1 && !rs->depth_test) return;
    if (dc.n_immediate || dc.inl_bytes) return;
    const u8* fp = NULL; u32 fp_size = 0;
    if (!eng_guest_programs(NULL, NULL, &fp, &fp_size)) return;
    s_flash_draw++;
    const u32 modulo = rsx_dsp_reg(&g.rsx, 0x1FC0), base = rsx_dsp_vertex_data_base_offset(&g.rsx);
    rsx_dsp_vertex_attr va[RSX_DSP_NUM_VERTEX_ATTR];
    rsx_dsp_texture tx[16];
    u64 key = fp_hash | 1u;
    for (u32 u = 0, first = 1; u < 16; u++) {
        if (!((tex_used >> u) & 1u)) continue;
        rsx_dsp_get_texture(&g.rsx, u, &tx[u]);
        if (first) { const u32 id[2] = { tx[u].location, tx[u].offset }; key = eng_flash_mix(key, id, sizeof id); first = 0; }
    }
    for (u32 a = 0; a < RSX_DSP_NUM_VERTEX_ATTR; a++) {
        rsx_dsp_get_vertex_attr(&g.rsx, a, &va[a]);
        if (!((layout->mask >> a) & 1u) || !va[a].size || va[a].frequency <= 1 || ((modulo >> a) & 1u)) continue;
        const u32 id[3] = { a, va[a].location, base + va[a].offset };
        key = eng_flash_mix(key, id, sizeof id);
    }
    if (g.vs_all || (g.vs_mask[0] & 7u)) key = eng_flash_mix(key, g.rsx.constants[0], 48);
    /* The same key again in this picture is the next draw of its kind. */
    flash_item* it = NULL;
    for (u32 n = 0, slot = (u32)(key >> 20); n < FLASH_ITEMS; n++, slot++) {
        flash_item* t = &s_flash_items[slot % FLASH_ITEMS];
        if (t->key == key && t->last == s_flash_frame) continue;
        if (t->key && t->key != key) continue;
        if (!t->key) {
            if (s_flash_used >= FLASH_ITEMS * 3u / 4u) break;
            s_flash_used++;
            t->key = key;
            t->last = 0;
        }
        it = t;
        break;
    }
    if (!it) { s_flash_full = 1; return; }
    const u32 gap = s_flash_frame - it->last;
    if (it->last && gap > 1 && gap <= FLASH_HOLD + 1u && it->last - it->since >= 2u && eng_flash_line())
        fprintf(stderr, "[flash probe] t=%llu picture %u for %u: fp %016llx draw %u was not drawn (seen again now)\n",
                eng_flash_ms(), it->last + 1u, gap - 1u, (unsigned long long)fp_hash, s_flash_draw);
    if (!it->last || gap > 1) it->since = s_flash_frame;
    it->last = s_flash_frame;

    for (u32 r = 0; r < RSX_DSP_NUM_CONSTANTS; r++)
        if (g.vs_all || ((g.vs_mask[r / 32u] >> (r & 31u)) & 1u))
            eng_flash_field(it, fp_hash, FLASH_VC + r, g.rsx.constants[r], 16, NULL);
    static rsx_fp_constant_block fc;
    if (rsx_fp_collect_constants(fp, fp_size, &fc) >= 0)
        for (u32 i = 0; i < fc.count && i < FLASH_MAX_FC; i++)
            eng_flash_field(it, fp_hash, FLASH_FC + i, fc.values[i], 16, NULL);
    for (u32 a = 0; a < RSX_DSP_NUM_VERTEX_ATTR; a++) {
        if (!((layout->mask >> a) & 1u)) continue;
        if (!va[a].size) {
            float cur[4];
            rsx_dsp_vertex_default(&g.rsx, a, cur);
            eng_flash_field(it, fp_hash, FLASH_CUR + a, cur, 16, NULL);
            continue;
        }
        if (!va[a].stride) continue;
        const int divided = va[a].frequency > 1 && !((modulo >> a) & 1u);
        u32 first = dc.n_arr ? dc.arr[0].first : 0;
        if (divided) first /= va[a].frequency;
        /* A divided array holds one record per `frequency` vertices: never
         * compare past the records the draw uses. */
        u32 bytes = FLASH_BYTES;
        if (divided && dc.n_source_refs) {
            const u64 used = ((u64)dc.n_source_refs / va[a].frequency + 1u) * va[a].stride;
            if (used < bytes) bytes = (u32)used;
        }
        const u8* p = eng_guest_ptr(NULL, va[a].location, base + va[a].offset + first * va[a].stride, bytes);
        if (p) eng_flash_field(it, fp_hash, FLASH_ARR + a, p, bytes, p);
    }
    for (u32 u = 0; u < 16; u++) {
        if (!((tex_used >> u) & 1u)) continue;
        const u32 regs[8] = { tx[u].enabled, tx[u].location, tx[u].offset, tx[u].format,
                              tx[u].width << 16 | tx[u].height, tx[u].wrap, tx[u].remap, tx[u].control0 };
        eng_flash_field(it, fp_hash, FLASH_TXR + u, regs, sizeof regs, NULL);
        const u8* p = tx[u].enabled ? eng_guest_ptr(NULL, tx[u].location, tx[u].offset, 256) : NULL;
        if (p) eng_flash_field(it, fp_hash, FLASH_TXD + u, p, 256, p);
    }
}
/* The guest's flip in the command stream: the picture's last draw is behind us. */
static void eng_flash_flip(void)
{
    for (u32 i = 0; i < FLASH_PENDING; i++) {
        flash_pending* w = &s_flash_pending[i];
        if (w->item && w->frame == s_flash_frame && w->p) w->at_flip = memcmp(w->p, w->was, w->bytes) != 0;
    }
    if (s_flash_full == 1) { s_flash_full = 2; fprintf(stderr, "[flash probe] draw table full: later kinds of draw are not compared\n"); }
    s_flash_frame++;
    s_flash_draw = 0;
}
