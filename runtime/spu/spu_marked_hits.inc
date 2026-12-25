/* Snapshot of quiet's gates at the access, not a prediction that a racing
 * demotion will commit. No change to the thread's 1-in-16 attempt phase. */
static unsigned marked_reason(MarkedLine* m, unsigned a, unsigned size, int store)
{
    if (!quiet_on()) return Q_OFF;
    unsigned l=a>>7, i;
    if (!quiet_narrow(a,size)) return Q_WIDE;
    if (cohv_section_index(a&~127u,&i)) return Q_SECTION;
    if (store && M_LOAD(&g_spu_cohv_old_ppu_resv)) return Q_OLD;
    if (!quiet_proto(l,__ATOMIC_RELAXED)) return Q_PLAIN;
    quiet_census* c=quiet_census_of(l);
    if (M_LOAD(&c->holders)) {
        if (M_LOAD(&m->attached[0])) return Q_WATCH;
        if (M_LOAD(&m->attached[1])) return Q_PPU;
        if (M_LOAD(&m->attached[2])) return Q_SPU;
        return Q_ALIAS;
    }
    if (M_LOAD(spu_cohv_word(a)) & SPU_COHV_WAITERS) return Q_WAITER;
    unsigned level=M_LOAD(&c->level);
    if (level>=7) return Q_PIN;
    if (quiet_now_ms()-M_LOAD(&c->quiet_since)<(32u<<level)) return Q_DELAY;
    return ((t_cohv_sec.quiet_tick+1u)&15u) ? Q_TICK : Q_READY;
}

static SPU_THREAD_LOCAL int marked_main;
static unsigned from_flip, to_flip;
static uint32_t (*marked_guest)(void*);
static Traffic reasons[Q_N], total, never, previous;
static void add_hit(Traffic* t,int store,int cold)
{
    ++t->n[store];
    t->cold[store]+=cold;
}

void marked_hit(uint32_t ea, unsigned size, int store, void* caller)
{
    if (!marked_main) return;
    unsigned frame=M_LOAD(&marked_frame);
    if (frame<from_flip) return;
    if (frame>=to_flip) { marked_finish(); return; }
    if (!size || size>16 || ea>UINT32_MAX-(size-1)) return;
    for (unsigned l=ea>>7; l<=((ea+size-1)>>7); ++l) {
        if (!spu_coh_is_reserved(l<<7)) continue;
        MarkedLine* m=marked_line(l);
        unsigned last=M_LOAD(use_slot(l));
        /* stamp is flip+1. Require an entire intervening picture.
         * A use in the immediately preceding picture is ambiguous. */
        int cold=frame>=2 && last<frame;
        if (!last) add_hit(&never,store,cold);
        else if (last==frame) add_hit(&previous,store,0);
        add_hit(&total,store,cold);
        add_hit(&m->traffic,store,cold);
        add_hit(&reasons[marked_reason(m,ea,size,store)],store,cold);
        m->caller[store]=caller;
        m->last=last;
        m->at=frame;
    }
}

typedef struct { Traffic t; unsigned key, hot; } Region;
static Hits volume(Traffic t) { return t.n[0]+t.n[1]; }
static int by_hits(const void* a,const void* b)
{
    Hits x=volume(((const Region*)a)->t), y=volume(((const Region*)b)->t);
    return (x<y)-(x>y);
}
#define M_TRAFFIC " L=%llu S=%llu coldL=%llu coldS=%llu"
#define M_ARGS(t) (t).n[0],(t).n[1],(t).cold[0],(t).cold[1]
void marked_finish(void)
{
    if (!marked_main) return;
    marked_main=0;
    static const char* const origin[]={"pending","GETLLAR","PUTLLUC","lwarx/ldarx","watch","other"};
    static const char* const why[]={"off","wide","section","oldPPU","plain","watch","lastPPU",
        "recentSPU","alias/race","waiter","pinned","backoff","cadence","eligible"};
    fprintf(stderr,"[marked] from=%u end=%u quiet=%d" M_TRAFFIC
        " never=%llu/%llu previous=%llu/%llu\n",from_flip,M_LOAD(&marked_frame),quiet_on(),
        M_ARGS(total),never.n[0],never.n[1],previous.n[0],previous.n[1]);
    for (unsigned j=0;j<Q_N;j++) if (volume(reasons[j]))
        fprintf(stderr,"[marked] gate=%s" M_TRAFFIC "\n",why[j],M_ARGS(reasons[j]));
    /* 1 MiB regions x first marker. Include hottest line and its last
     * load/store callers. Resolve only these exemplars, off the hot path. */
    Region* rows=(Region*)calloc(4096*M_KINDS,sizeof(Region));
    if (!rows) return;
    for (unsigned page=0;page<(1u<<17);page++) {
        MarkedLine* block=__atomic_load_n(&line_pages[page],__ATOMIC_ACQUIRE);
        if (!block) continue;
        for (unsigned i=0;i<256;i++) {
            MarkedLine* m=block+i;
            if (!volume(m->traffic)) continue;
            unsigned l=(page<<8)+i;
            unsigned k=(l>>13)*M_KINDS+__atomic_load_n(&m->kind,__ATOMIC_ACQUIRE);
            Region* r=rows+k;
            if (!volume(r->t) || volume(m->traffic)>volume(marked_line(r->hot)->traffic)) r->hot=l;
            r->key=k;
            for (unsigned s=0;s<2;s++) {
                r->t.n[s]+=m->traffic.n[s];
                r->t.cold[s]+=m->traffic.cold[s];
            }
        }
    }
    qsort(rows,4096*M_KINDS,sizeof(*rows),by_hits);
    for (unsigned i=0;i<200-1-Q_N && volume(rows[i].t);i++) {
        Region r=rows[i];
        MarkedLine* m=marked_line(r.hot);
        unsigned k=r.key%M_KINDS;
        fprintf(stderr,"[marked] region=%08X first=%s" M_TRAFFIC
            " hot=%08X img/module/task=%d/%d/%d hits=%llu/%llu at=%u spu=%lld guestL/S=%08X/%08X\n",
            (r.key/M_KINDS)<<20,origin[k],M_ARGS(r.t),r.hot<<7,
            k?m->image:0,k?m->module:0,k?m->task:0,m->traffic.n[0],m->traffic.n[1],m->at,
            (long long)m->last-1,m->caller[0]?marked_guest(m->caller[0]):0,
            m->caller[1]?marked_guest(m->caller[1]):0);
    }
    free(rows);
    fflush(stderr);
}

void marked_main_begin(uint32_t (*resolve)(void*))
{
    if (!cohv_on()) return;
    const char* start=getenv("PS3RECOMP_MARKED_FROM");
    const char* end=getenv("PS3RECOMP_MARKED_TO");
    from_flip=start?(unsigned)strtoul(start,NULL,10):0;
    to_flip=end?(unsigned)strtoul(end,NULL,10):UINT32_MAX;
    marked_guest=resolve;
    marked_main=1;
    atexit(marked_finish);
}
