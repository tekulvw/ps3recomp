/* Version backend diagnostic. SPUs publish last use even before the first
 * mark. Only the primary PPU thread touches the hit counters and prints.
 * Storage is sparse, process lifetime. No per-hit symbolization or locks. */
enum { M_UNKNOWN, M_GET, M_UC, M_PPU, M_WATCH, M_OTHER, M_KINDS };
enum { Q_OFF, Q_WIDE, Q_SECTION, Q_OLD, Q_PLAIN, Q_WATCH, Q_PPU, Q_SPU,
       Q_ALIAS, Q_WAITER, Q_PIN, Q_DELAY, Q_TICK, Q_READY, Q_N };
typedef unsigned long long Hits;
typedef struct { Hits n[2], cold[2]; } Traffic;
typedef struct {
    unsigned kind, attached[3];
    int image, module, task;
    Traffic traffic;
    void* caller[2];
    unsigned last, at;
} MarkedLine;

static uint32_t marked_frame;
static uint32_t* use_pages[1u<<15];
static MarkedLine* line_pages[1u<<17];
#define M_LOAD(p) __atomic_load_n(p,__ATOMIC_RELAXED)
#define M_PAGE(type,name,table,bits) \
static inline type* name(unsigned l) { \
    type** slot = &table[l >> bits]; \
    type* p = __atomic_load_n(slot,__ATOMIC_ACQUIRE); \
    if (!p) { \
        type* fresh = (type*)calloc(1u<<bits,sizeof(type)); \
        if (!fresh) abort(); \
        if (__atomic_compare_exchange_n(slot,&p,fresh,0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) p = fresh; \
        else free(fresh); \
    } \
    return p + (l & ((1u<<bits)-1)); \
}
M_PAGE(uint32_t, use_slot, use_pages, 10)
M_PAGE(MarkedLine, marked_line, line_pages, 8)
#undef M_PAGE

void marked_flip(void) { __atomic_fetch_add(&marked_frame,1u,__ATOMIC_RELAXED); }

void marked_spu_use(uint32_t ea, unsigned size)
{
    if (!size) return;
    unsigned stamp = M_LOAD(&marked_frame)+1;
    for (unsigned l=ea>>7; l<=((ea+size-1)>>7); ++l) {
        uint32_t* p=use_slot(l);
        unsigned old=M_LOAD(p);
        while (old<stamp && !__atomic_compare_exchange_n(p,&old,stamp,1,__ATOMIC_RELAXED,__ATOMIC_RELAXED)) {}
    }
}

/* Only the fetch-or winner publishes origin. A concurrent first hit
 * may precede publication, so collect origin at report time. */
static void marked_origin(unsigned l, unsigned kind, const spu_context* c)
{
    MarkedLine* m=marked_line(l);
    if (c) { m->image=c->image_id; m->module=c->module_img_a00; m->task=c->resident_task; }
    __atomic_store_n(&m->kind,kind,__ATOMIC_RELEASE);
}
#define M_ATTACH(ea,i,d) ((void)__atomic_fetch_add(&marked_line((ea)>>7)->attached[i],d,__ATOMIC_RELAXED))
