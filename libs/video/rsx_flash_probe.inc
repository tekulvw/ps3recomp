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
 * its bound constants, decoded attributes, index ranges, blend state and
 * actual Vulkan uniform ranges. Raw guest samples for the write watch are
 * taken separately before fetch/bind. They cannot prove what was uploaded.
 * Equal for three pictures or more, different for at most three, then
 * equal again is one line. A draw that is left out of
 * at most three pictures is a line too. Contents of render targets, and bytes
 * past the compared ones, are not seen.
 *
 * With RSX_ENGINE_VTX_PROBE_WATCH=1 the first reported memory input becomes
 * the write watch, which names its writer when it happens again.
 *
 * RSX_ENGINE_FLASH_START=<file> keeps the probe idle until that file exists,
 * so menus and loading use none of the lines; RSX_ENGINE_FLASH_LINES=<n> sets
 * how many there are (4000), after which draws are no longer compared. Mixed
 * products, wrong reuse and split instance reads each have as many lines of
 * their own; harmless drift and reuse stop at 96. Included
 * from rsx_draw_engine.c; nothing is allocated or compared while it is off. */
enum {
    FLASH_VC = 0, FLASH_FC = FLASH_VC + RSX_DSP_NUM_CONSTANTS, FLASH_MAX_FC = 128,
    FLASH_CUR = FLASH_FC + FLASH_MAX_FC, FLASH_ARR = FLASH_CUR + 16,
    FLASH_TXR = FLASH_ARR + 16, FLASH_TXD = FLASH_TXR + 16, FLASH_ATTR = FLASH_TXD + 16,
    FLASH_VS = FLASH_ATTR + 16, FLASH_PS, FLASH_VK_VS, FLASH_VK_PS,
    FLASH_VERTS, FLASH_INDICES, FLASH_RANGE, FLASH_BLEND, FLASH_FIELDS,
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
    u32 field, frame, draw, bytes, ea;
    u32 min_id, max_id, blend;
    const u8* p;                   /* guest bytes, NULL for register values */
    int at_flip;                   /* -1 not looked, 0 still as drawn, 1 changed since */
    unsigned long long ms;
    u8 was[FLASH_BYTES];
} flash_pending;
static int s_flash_on = -1;
static flash_item* s_flash_items;
static flash_pending* s_flash_pending;
static u32 s_flash_frame = 1, s_flash_used, s_flash_lines, s_flash_draw, s_flash_full;
static int s_flash_drawn;    /* any draw since the last flip, compared or not */
static u32 s_flash_line_max = FLASH_LINES;

static struct {
    unsigned long long checks[2], drift[2], mixed[2], uploads, reuse, stale, wrong, dropped;
    unsigned long long divided, splits;
    u32 events[4];
    flash_item* item;
    u32 min_id, max_id, blend;
    u64 fp;
} s_flash;
static unsigned long long eng_flash_ms(void);
static void eng_flash_flip(void);
static int eng_flash_on(void)
{
    if (s_flash_on < 0) {
        const char* e = getenv("RSX_ENGINE_FLASH_PROBE");
        const char* start = getenv("RSX_ENGINE_FLASH_START");
        if (e && *e && strcmp(e, "0") && start && *start) {
            /* Looked for at every 4096th draw: a few times a second. */
            static u32 asked;
            FILE* f = asked++ & 4095u ? NULL : fopen(start, "rb");
            if (!f) return 0;
            fclose(f);
        }
        const char* lines = getenv("RSX_ENGINE_FLASH_LINES");
        const unsigned long max = lines ? strtoul(lines, NULL, 10) : 0;
        s_flash_line_max = max && max <= 10000000ul ? (u32)max : FLASH_LINES;
        s_flash_on = !e || !*e || !strcmp(e, "0") ? 0 : !strcmp(e, "all") ? 2 : 1;
        if (s_flash_on) {
            s_flash_items = (flash_item*)calloc(FLASH_ITEMS, sizeof *s_flash_items);
            s_flash_pending = (flash_pending*)calloc(FLASH_PENDING, sizeof *s_flash_pending);
            if (!s_flash_items || !s_flash_pending) {
                free(s_flash_items);
                free(s_flash_pending);
                s_flash_on = 0;
            }
            if (s_flash_on) rsx_fifo_busy_on_flip(eng_flash_flip);
            fprintf(stderr, "[flash probe] %s, %llu, up to %u lines\n", s_flash_on ? "on" : "off: no memory", eng_flash_ms(), s_flash_line_max);
        }
    }
    return s_flash_on;
}
static unsigned long long eng_flash_ms(void)
{
    struct timespec ts;
    return timespec_get(&ts, TIME_UTC) ? (unsigned long long)ts.tv_sec * 1000u + (unsigned long long)ts.tv_nsec / 1000000u : 0;
}
static inline u64 eng_flash_word(u64 h, u64 w)
{
    h = (h ^ w) * 0x9E3779B97F4A7C15ull;
    return h ^ (h >> 32);
}

static u64 eng_flash_mix(u64 h, const void* data, u32 bytes)
{
    const u8* p = (const u8*)data;
    /* Overlap four independent multiplies on long inputs, especially
     * full 8 KiB VS blocks. Merge in order so swapping lanes is visible. */
    if (bytes >= 64) {
        u64 lane[4] = { h, h + 1, h + 2, h + 3 };
        for (; bytes >= 32; bytes -= 32, p += 32) {
            u64 words[4];
            memcpy(words, p, sizeof words);
            for (u32 i = 0; i < 4; i++) lane[i] = eng_flash_word(lane[i], words[i]);
        }
        for (u32 i = 0; i < 4; i++) h = eng_flash_word(h, lane[i]);
    }
    for (; bytes >= 8; bytes -= 8, p += 8) {
        u64 w; memcpy(&w, p, 8);
        h = eng_flash_word(h, w);
    }
    for (; bytes; bytes--) h = eng_flash_word(h, *p++);
    return h;
}
static int eng_flash_line(void)
{
    if (s_flash_lines >= s_flash_line_max) return 0;
    if (++s_flash_lines == s_flash_line_max) fprintf(stderr, "[flash probe] last line: limit reached\n");
    return 1;
}
/* Keep evidence of drift and stale reuse independent of the transient
 * line budget. Summaries include zeroes and count events beyond the cap. */
static void eng_flash_totals(void)
{
    fprintf(stderr, "[flash probe] totals at picture %u constants=%llu/%llu hash=%llu/%llu "
            "mixed=%llu/%llu uploads=%llu reuse=%llu after-skip=%llu wrong=%llu dropped=%llu splits=%llu/%llu\n",
            s_flash_frame, s_flash.drift[0], s_flash.checks[0], s_flash.drift[1], s_flash.checks[1],
            s_flash.mixed[0], s_flash.mixed[1], s_flash.uploads, s_flash.reuse,
            s_flash.stale, s_flash.wrong, s_flash.dropped, s_flash.splits, s_flash.divided);
}

static int eng_flash_drift(const eng_fp_memo* m, int hash)
{
    if (!m) return 0;
    s_flash.checks[hash]++;
    if (!memcmp(m->copy, m->uc, m->size)) return 0;
    s_flash.drift[hash]++;
    return 1;
}

/* A changed guest byte need not affect a product (cache hit, inline value
 * excluded from the key, etc.). Compare the actual result with the copy. */
static void eng_flash_product(const eng_fp_memo* m, int hash, int cached,
                              u64 seed, u64 result)
{
    int mixed;
    if (hash) mixed = result != rsx_fp_structural_hash(m->copy, m->size, seed);
    else {
        static rsx_fp_constant_block expected;
        int rc = rsx_fp_collect_constants(m->copy, m->size, &expected);
        mixed = rc != (int)result || (rc >= 0 && (expected.count != g.fp_constants.count ||
            memcmp(expected.values, g.fp_constants.values, expected.count * 16u)));
    }
    if (mixed) s_flash.mixed[hash]++;
    if (s_flash.events[hash]++ < 96 || (mixed && s_flash.mixed[hash] <= s_flash_line_max))
        fprintf(stderr, "[flash probe] t=%llu picture %u fp-drift %s program=%08X copy=%016llx "
                "cached=%d mixed=%d count=%llu\n", eng_flash_ms(), s_flash_frame,
                hash ? "hash" : "constants", rsx_dsp_reg(&g.rsx, 0x08E4),
                (unsigned long long)eng_fp_debug_hash(m->copy, m->size), cached, mixed,
                s_flash.drift[hash]);
}

static void eng_flash_name(u32 f, char* out, size_t n)
{
    if (f < FLASH_FC) snprintf(out, n, "vertex constant c%u", f - FLASH_VC);
    else if (f < FLASH_CUR) snprintf(out, n, "fragment constant %u", f - FLASH_FC);
    else if (f < FLASH_ARR) snprintf(out, n, "current value a%u", f - FLASH_CUR);
    else if (f < FLASH_TXR) snprintf(out, n, "vertex array a%u", f - FLASH_ARR);
    else if (f < FLASH_TXD) snprintf(out, n, "texture %u registers", f - FLASH_TXR);
    else if (f < FLASH_ATTR) snprintf(out, n, "texture %u sample", f - FLASH_TXD);
    else if (f < FLASH_VS) snprintf(out, n, "decoded a%u", f - FLASH_ATTR);
    else {
        static const char* names[] = { "bound VS", "bound PS", "uploaded VS", "uploaded PS",
            "decoded vertices", "indices", "indexed range", "blend" };
        snprintf(out, n, "%s", names[f - FLASH_VS]);
    }
}
/* Sixteen bytes: constants as numbers, registers as words, memory as it is. */
static void eng_flash_value(u32 f, const u8* v, u32 at, u32 bytes)
{
    if (f == FLASH_BLEND || f == FLASH_RANGE) {
        u32 w[10];
        memcpy(w, v, bytes);
        if (f == FLASH_RANGE) fprintf(stderr, " first=%u count=%u min=%u max=%u base=%u batches=%u",
                                     w[0], w[1], w[2], w[3], w[4], w[5]);
        else fprintf(stderr, " enable=%u rgb=%X/%X/%X alpha=%X/%X/%X mask=%X mrt=%X/%X",
                     w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9]);
        return;
    }
    if (f >= FLASH_ATTR) {
        u64 h;
        memcpy(&h, v, sizeof h);
        fprintf(stderr, " %016llx", (unsigned long long)h);
        return;
    }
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
        if (s_flash_pending[i].item == it && s_flash_pending[i].field == field &&
            s_flash_frame - s_flash_pending[i].frame <= FLASH_HOLD) return &s_flash_pending[i];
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
                at = field >= FLASH_ATTR ? 0 : at & ~15u;
                char where[24] = "";
                if (w->ea) snprintf(where, sizeof where, " ea 0x%08X", w->ea);
                fprintf(stderr, "[flash probe] t=%llu picture %u for %u: fp %016llx draw %u %s%s%s +0x%X:",
                        w->ms, w->frame, s_flash_frame - w->frame, (unsigned long long)fp_hash, w->draw,
                        name, where, w->at_flip < 0 ? "" : w->at_flip ? " (rewritten by the flip)" : " (same at the flip)", at);
                eng_flash_value(field, w->was, at, w->bytes);
                fputs(" ; normally", stderr);
                eng_flash_value(field, now, at, bytes);
                fprintf(stderr, " blend=%u", w->blend);
                if (w->min_id <= w->max_id) fprintf(stderr, " ids=%u..%u", w->min_id, w->max_id);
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
            w->item = it; w->field = field; w->frame = s_flash_frame; w->draw = s_flash_draw;
            w->min_id = s_flash.min_id; w->max_id = s_flash.max_id; w->blend = s_flash.blend;
            w->bytes = bytes < FLASH_BYTES ? bytes : FLASH_BYTES;
            memcpy(w->was, data, w->bytes);
            w->p = p; w->at_flip = -1; w->ms = eng_flash_ms();
            w->ea = p && vm_base ? (u32)(p - vm_base) : 0;
            *run = 255;
            return;
        }
        s_flash.dropped++;
    }
    it->hash[field] = h; *run = 1;
}
/* Guest samples are context for the existing flip/write watch only.
 * Use the fetcher's checked span, including base, restart, division and
 * modulo. Never infer a span from the count of index occurrences. */
typedef struct {
    const u8* ptr;
    u32 bytes;
    u8 data[FLASH_BYTES];
} flash_sample;
static flash_sample s_arrays[16], s_textures[16];

static int eng_flash_geometry(void)
{
    return s_flash_on > 0 && s_flash_lines < s_flash_line_max && !dc.n_immediate && !dc.inl_bytes &&
           (s_flash_on == 2 || (rsx_dsp_reg(&g.rsx, M_DEPTH_TEST_ENABLE) & 1u));
}

static void eng_flash_arrays(void)
{
    const rsx_vertex_fetch_plan* plan = &dc.fetch_plan;
    for (u32 i = 0; i < plan->layout.count; i++) {
        u32 a = plan->layout.attrs[i];
        const rsx_vertex_fetch_attr* f = &plan->attr[a];
        flash_sample* sample = &s_arrays[a];
        sample->ptr = f->stable_base;
        if (!sample->ptr) continue;
        u64 span = (u64)(f->stable_last - f->stable_first) * f->stride + f->elem_size;
        sample->bytes = span < FLASH_BYTES ? (u32)span : FLASH_BYTES;
        memcpy(sample->data, sample->ptr, sample->bytes);
    }
}

static void eng_flash_textures(u32 used)
{
    for (u32 u = 0; u < 16; u++) if (used & (1u << u)) {
        rsx_dsp_texture t;
        eng_get_texture(u, &t);
        flash_sample* sample = &s_textures[u];
        sample->ptr = t.enabled ? eng_guest_ptr(NULL, t.location, t.offset, 256) : NULL;
        if (sample->ptr) memcpy(sample->data, sample->ptr, 256);
    }
}

static u64 eng_flash_vs_hash(const u8* data, u32 bytes, const u32* mask)
{
    if (!mask) return eng_flash_mix(bytes, data, bytes);
    if (!rsx_be_row_mask_fits(mask, bytes)) return 0;
    u64 h = eng_flash_mix(bytes, mask, 16 * sizeof(u32));
    for (u32 r = 0, n = 0; rsx_be_row_run(mask, &r, &n); r += n)
        h = eng_flash_mix(h, data + r * 16u, n * 16u);
    return eng_flash_mix(h, data + bytes - 32u, 32u);
}

int rsx_draw_engine_flash_active(void) { return s_flash_on > 0; }

void rsx_draw_engine_flash_upload(const u8* vs, u32 vs_bytes, const u32* mask,
                                  const u8* ps, u32 ps_bytes, int reuse, int pending)
{
    if (s_flash_on <= 0) return;
    s_flash.uploads++;
    if (reuse) s_flash.reuse++;
    if (!pending && !s_flash.item) return;
    u64 vh = eng_flash_vs_hash(vs, vs_bytes, mask);
    u64 ph = eng_flash_mix(ps_bytes, ps, ps_bytes);
    if (pending) {
        s_flash.stale++;
        /* An older block may lack rows now required. Never read its holes. */
        int missing = vs_bytes != ENG_VP_CB_BYTES;
        if (mask) for (u32 w = 0; w < 16; w++)
            if ((g.vs_all ? ~0u : g.vs_mask[w]) & ~mask[w]) missing = 1;
        const u32* used = g.vs_all ? NULL : g.vs_mask;
        int wrong = missing || eng_flash_vs_hash(vs, vs_bytes, used) !=
                               eng_flash_vs_hash(g.vp_cb, ENG_VP_CB_BYTES, used);
        if (wrong) s_flash.wrong++;
        if (s_flash.events[2]++ < 96 || (wrong && s_flash.wrong <= s_flash_line_max))
            fprintf(stderr, "[flash probe] t=%llu picture %u fp %016llx arena-after-skip "
                    "wrong=%d missing=%d vs=%016llx count=%llu\n", eng_flash_ms(), s_flash_frame,
                    (unsigned long long)s_flash.fp, wrong, missing, (unsigned long long)vh, s_flash.stale);
    }
    if (s_flash.item) {
        eng_flash_field(s_flash.item, s_flash.fp, FLASH_VK_VS, &vh, sizeof vh, NULL);
        eng_flash_field(s_flash.item, s_flash.fp, FLASH_VK_PS, &ph, sizeof ph, NULL);
    }
}

/* Adjacent vertices of a divided array can read the same instance
 * record twice. Differing decoded values there are stronger evidence
 * than a transient hash. Check the uploaded order, not guest memory. */
static void eng_flash_instances(u32 a, const u8* values, u32 stride,
                                 const rsx_vertex_ref* refs, u32 n, u32 frequency)
{
    s_flash.divided++;
    for (u32 i = 1; i < n; i++) {
        const u8* here = values + (size_t)i * stride;
        if (!memcmp(here, here - stride, 16)) continue;
        const u32 record = refs[i].vertex_id / frequency;
        if (record != refs[i - 1].vertex_id / frequency) continue;
        s_flash.splits++;
        if (s_flash.events[3]++ < 96 || s_flash.splits <= s_flash_line_max)
            fprintf(stderr, "[flash probe] t=%llu picture %u fp %016llx draw %u instance-split "
                    "a%u record=%u ids=%u,%u count=%llu\n", eng_flash_ms(), s_flash_frame,
                    (unsigned long long)s_flash.fp, s_flash_draw, a, record, refs[i - 1].vertex_id,
                    refs[i].vertex_id, s_flash.splits);
        break;
    }
}

static void eng_flash_draw(u64 fp_hash, const rsx_be_render_state* rs,
                           const rsx_vertex_layout_plan* layout, u32 tex_used, u32 fp_bytes,
                           u32 uploaded, u32 index_count, u32 index_size,
                           const rsx_vertex_host_streams* host)
{
    s_flash.fp = fp_hash;
    s_flash.item = NULL;
    if (!fp_hash || !eng_flash_geometry()) return;
    s_flash_draw++;
    const rsx_vertex_fetch_plan* plan = &dc.fetch_plan;
    rsx_dsp_texture tx[16];
    u64 key = fp_hash | 1u;
    for (u32 u = 0, first = 1; u < 16; u++) {
        if (!((tex_used >> u) & 1u)) continue;
        eng_get_texture(u, &tx[u]);
        if (first) { const u32 id[2] = { tx[u].location, tx[u].offset }; key = eng_flash_mix(key, id, sizeof id); first = 0; }
    }
    for (u32 slot = 0; slot < layout->count; slot++) {
        const u32 a = layout->attrs[slot];
        const rsx_dsp_vertex_attr* va = &plan->attr[a].desc;
        if (!va->size || va->frequency <= 1 || ((plan->divider_mask >> a) & 1u)) continue;
        const u32 id[3] = { a, va->location, plan->base_offset + va->offset };
        key = eng_flash_mix(key, id, sizeof id);
    }
    if (g.vs_all || (g.vs_mask[0] & 7u)) key = eng_flash_mix(key, g.vp_cb, 48);
    /* The same key again in this picture is the next draw of its kind. */
    flash_item *it = NULL, *expired = NULL;
    for (u32 n = 0, slot = (u32)(key >> 20); n < FLASH_ITEMS; n++, slot++) {
        flash_item* t = &s_flash_items[slot % FLASH_ITEMS];
        /* Recycle old views in place, but search through them first so an
         * existing collision remains reachable. No pending event survives
         * this long. */
        if (t->key && s_flash_frame - t->last > 120u && !expired) expired = t;
        if (t->key == key && t->last == s_flash_frame) continue;
        if (t->key && t->key != key) continue;
        if (!t->key) {
            if (expired) {
                memset(expired, 0, sizeof *expired);
                expired->key = key;
                it = expired;
                break;
            }
            if (s_flash_used >= FLASH_ITEMS * 3u / 4u) break;
            s_flash_used++;
            t->key = key;
            t->last = 0;
        }
        it = t;
        break;
    }
    if (!it) { if (!s_flash_full) s_flash_full = 1; s_flash.dropped++; return; }
    s_flash.item = it;
    s_flash.blend = rs->blend_enable;
    s_flash.min_id = ~0u;
    s_flash.max_id = 0;
    if (dc.n_idx) for (u32 i = 0; i < dc.n_refs; i++) {
        u32 id = dc.refs[i].vertex_id;
        if (id < s_flash.min_id) s_flash.min_id = id;
        if (id > s_flash.max_id) s_flash.max_id = id;
    }
    const u32 gap = s_flash_frame - it->last;
    if (it->last && gap > 1 && gap <= FLASH_HOLD + 1u && it->last - it->since >= 2u && eng_flash_line())
        fprintf(stderr, "[flash probe] t=%llu picture %u for %u: fp %016llx draw %u was not drawn (seen again now)\n",
                eng_flash_ms(), it->last + 1u, gap - 1u, (unsigned long long)fp_hash, s_flash_draw);
    if (!it->last || gap > 1) it->since = s_flash_frame;
    it->last = s_flash_frame;

    for (u32 row = 0, n = RSX_DSP_NUM_CONSTANTS; row < RSX_DSP_NUM_CONSTANTS; row += n) {
        if (!g.vs_all && !rsx_be_row_run(g.vs_mask, &row, &n)) break;
        for (u32 r = row; r < row + n; r++)
            eng_flash_field(it, fp_hash, FLASH_VC + r, g.vp_cb + r * 16u, 16, NULL);
    }
    for (u32 i = 0; i < g.fp_constants.count && i < FLASH_MAX_FC; i++)
        eng_flash_field(it, fp_hash, FLASH_FC + i, g.fp_cb + i * 16u, 16, NULL);
    const u64 vh = eng_flash_vs_hash(g.vp_cb, ENG_VP_CB_BYTES, g.vs_bound_all ? NULL : g.vs_bound_mask);
    const u64 ph = eng_flash_mix(fp_bytes, g.fp_cb, fp_bytes);
    eng_flash_field(it, fp_hash, FLASH_VS, &vh, sizeof vh, NULL);
    eng_flash_field(it, fp_hash, FLASH_PS, &ph, sizeof ph, NULL);
    const u32 blend[] = { rs->blend_enable, rs->sf_rgb, rs->df_rgb, rs->eq_rgb,
        rs->sf_a, rs->df_a, rs->eq_a, rs->color_mask, rs->blend_mrt, rs->color_mask_mrt };
    eng_flash_field(it, fp_hash, FLASH_BLEND, blend, sizeof blend, NULL);

    /* Hash each stream once, then combine. A moving position must not hide
     * a one-picture change in a normally steady instance attribute. */
    u64 attrs[16];
    for (u32 slot = 0; slot < layout->count; slot++) {
        const u32 a = layout->attrs[slot];
        const u8* v = dc.verts + (host ? host->offset[slot] : slot * 16u);
        if (host) {
            const u32 size = rsx_vertex_host_format_bytes(host->format[slot]);
            attrs[slot] = eng_flash_mix(host->format[slot], v, size * uploaded);
        } else {
            u64 h = uploaded;
            for (u32 i = 0; i < uploaded; i++)
                h = eng_flash_mix(h, v + (size_t)i * layout->stride, 16);
            attrs[slot] = h;
        }
        if (!plan->attr[a].desc.size) {
            eng_flash_field(it, fp_hash, FLASH_CUR + a, v, 16, NULL);
            continue;
        }
        const rsx_vertex_fetch_attr* fetch = &plan->attr[a];
        if (!host && fetch->stable_base && fetch->desc.frequency > 1 &&
            !(plan->divider_mask & (1u << a)))
            eng_flash_instances(a, v, layout->stride, dc.refs, uploaded, fetch->desc.frequency);
        eng_flash_field(it, fp_hash, FLASH_ATTR + a, &attrs[slot], sizeof(u64), NULL);
        flash_sample* sample = &s_arrays[a];
        if (sample->ptr) eng_flash_field(it, fp_hash, FLASH_ARR + a, sample->data, sample->bytes, sample->ptr);
    }
    const u64 vertices = eng_flash_mix(layout->mask, attrs, layout->count * sizeof(u64));
    eng_flash_field(it, fp_hash, FLASH_VERTS, &vertices, sizeof vertices, NULL);
    u64 indices = index_count ? eng_flash_mix(index_size, g.indices, index_count * index_size) : 0;
    if (dc.n_idx) {
        u32 count = 0;
        for (u32 i = 0; i < dc.n_idx; i++) count += dc.idx[i].count;
        const u32 range[] = { dc.idx[0].first, count, s_flash.min_id, s_flash.max_id,
                              dc.refs[0].base_index, dc.n_idx };
        eng_flash_field(it, fp_hash, FLASH_RANGE, range, sizeof range, NULL);
        indices = eng_flash_mix(indices, dc.idx, dc.n_idx * sizeof *dc.idx);
        indices = eng_flash_mix(indices, dc.refs, dc.n_refs * sizeof *dc.refs);
    }
    eng_flash_field(it, fp_hash, FLASH_INDICES, &indices, sizeof indices, NULL);
    for (u32 u = 0; u < 16; u++) {
        if (!((tex_used >> u) & 1u)) continue;
        const u32 regs[8] = { tx[u].enabled, tx[u].location, tx[u].offset, tx[u].format,
                              tx[u].width << 16 | tx[u].height, tx[u].wrap, tx[u].remap, tx[u].control0 };
        eng_flash_field(it, fp_hash, FLASH_TXR + u, regs, sizeof regs, NULL);
        flash_sample* sample = &s_textures[u];
        if (sample->ptr) eng_flash_field(it, fp_hash, FLASH_TXD + u, sample->data, 256, sample->ptr);
    }
}
/* The guest's flip in the command stream: the picture's last draw is behind us. It comes as the
 * flip method or as a flip word (rsx_fifo_busy_on_flip); if a title sends both for one picture,
 * the second has no draws of its own and does not count. */
static void eng_flash_flip(void)
{
    if (!s_flash_drawn) return;
    s_flash_drawn = 0;
    for (u32 i = 0; i < FLASH_PENDING; i++) {
        flash_pending* w = &s_flash_pending[i];
        if (w->item && w->frame == s_flash_frame && w->p) w->at_flip = memcmp(w->p, w->was, w->bytes) != 0;
    }
    if (s_flash_full == 1) { s_flash_full = 2; fprintf(stderr, "[flash probe] draw table full: some new draws are not compared\n"); }
    if (!(s_flash_frame % 900u)) eng_flash_totals();
    s_flash_frame++;
    s_flash_draw = 0;
}
