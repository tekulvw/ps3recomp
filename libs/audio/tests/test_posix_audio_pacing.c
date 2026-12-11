/* Real POSIX mixer, inert SDL/VM, deterministic clock. No device opens.
 * argv: mode, then "clock" (default pacing) or "queue" (PS3RECOMP_AUDIO_PACING=queue). */
#include <stdint.h>
#include <time.h>
#include <unistd.h>
static int test_clock_gettime(clockid_t, struct timespec*);
static int test_usleep(useconds_t);
#define clock_gettime test_clock_gettime
#define usleep test_usleep
#include "../../../runtime/diagnostics/audio_chronology_impl.h"
#include "../cellAudio.c"
#undef clock_gettime
#undef usleep
#include <assert.h>

static uint8_t memory[0x20000];
uint8_t* vm_base=memory;
uint8_t g_vm_page_bitmap[65536/8];
uint32_t g_ww_lo,g_ww_hi;
int g_resv_store_active;
void SetLastError(DWORD e){(void)e;}
void ppu_resv_break_store(uint64_t a){(void)a;}
void ps3_ww_report_inline(uint32_t a,uint64_t v,int w){(void)a;(void)v;(void)w;}
int spu_coh_is_reserved(uint32_t a){(void)a;return 0;}
void spu_coh_notify_write(uint32_t a){(void)a;}
void spu_lockline_lock(void){}
void spu_lockline_unlock(void){}

static uint64_t now_ns=1999000000ull, start_ns, end_ns, last_ns, drain_fraction;
static uint64_t last_notify, resume_ns, resumed_first, stopped_cursor, submit_count;
static unsigned frames, peak_queue, notifications, max_batch, batch, sleeps, queue_queries;
static uint64_t silence_submits, min_gap=~0ull, pull_ns;
static unsigned starved_pulls, pulls;
static int queue_pacing;
static int mode, jumped, stopped, restarted, resumed;
static void fill_slot(unsigned slot) {
    for(unsigned i=0;i<512;i++) {
        unsigned char* p=(unsigned char*)s_ports[0].buffer+(slot*512+i)*4;
        p[0]=0x3e;p[1]=0x80;p[2]=p[3]=0; /* .25f, big endian */
    }
}
static int test_clock_gettime(clockid_t id,struct timespec* ts) {
    assert(id==CLOCK_MONOTONIC);
    /* Give each iteration a real cost, while sleeps determine the cadence. */
    now_ns+=10000;
    uint64_t elapsed=now_ns-start_ns;
    int freeze=mode==2 || (mode==3 && elapsed<200000000ull);
    if(mode==5 && elapsed>=100000000ull && !stopped) {
        stopped=1;assert(cellAudioPortStop(0)==0);stopped_cursor=s_ports[0].read_index;
        assert(cellAudioGetPortConfig(0,(CellAudioPortConfig*)(uintptr_t)0x1800)==0);
        assert(vm_read32(0x1804)==CELL_AUDIO_STATUS_READY);
    }
    if(mode==5 && elapsed>=200000000ull && !restarted) {
        assert(s_ports[0].read_index==stopped_cursor);
        restarted=1;assert(cellAudioPortStart(0)==0);
        assert(cellAudioGetPortConfig(0,(CellAudioPortConfig*)(uintptr_t)0x1800)==0);
        assert(vm_read32(0x1804)==CELL_AUDIO_STATUS_RUN);
    }
    if(mode==8) s_sdl_audio_dev=(elapsed>=200000000ull && elapsed<400000000ull)?0:1;
    if(mode==10) {
        /* CoreAudio through SDL: the device takes 512 frames (two blocks) per pull. */
        while(now_ns>=pull_ns) {
            pulls++;
            if(frames<512) { if(pull_ns-start_ns>50000000ull)starved_pulls++; frames=0; }
            else frames-=512;
            pull_ns+=512ull*1000000000ull/CELL_AUDIO_SAMPLE_RATE;
        }
    } else if(!freeze) {
        uint64_t amount=(now_ns-last_ns)*CELL_AUDIO_SAMPLE_RATE+drain_fraction;
        unsigned consumed=(unsigned)(amount/1000000000ull);
        drain_fraction=amount%1000000000ull;
        frames=consumed>frames?0:frames-consumed;
    }
    last_ns=now_ns;
    if(now_ns>=end_ns)s_mix_thread_running=0;
    ts->tv_sec=(time_t)(now_ns/1000000000ull);ts->tv_nsec=(long)(now_ns%1000000000ull);
    return 0;
}
static int test_usleep(useconds_t us) {
    sleeps++;now_ns+=(uint64_t)us*1000;
    if(mode==4 && !jumped && now_ns-start_ns>=200000000ull) {
        now_ns+=2000000000ull;jumped=1;resume_ns=now_ns;
    }
    struct timespec discarded;test_clock_gettime(CLOCK_MONOTONIC,&discarded);
    return 0;
}
SDL_AudioDeviceID SDL_OpenAudioDevice(const char* a,int b,const SDL_AudioSpec* c,SDL_AudioSpec* d,int e){(void)a;(void)b;(void)c;(void)d;(void)e;assert(!"no device opens");return 0;}
void SDL_PauseAudioDevice(SDL_AudioDeviceID d,int p){(void)d;(void)p;}
void SDL_CloseAudioDevice(SDL_AudioDeviceID d){(void)d;}
int SDL_QueueAudio(SDL_AudioDeviceID d,const void* pcm,Uint32 bytes) {
    assert(d==1 && bytes==256*2*sizeof(float));
    if(pcm==s_silence_block) {
        assert(!queue_pacing);
        for(unsigned i=0;i<512;i++)assert(((const float*)pcm)[i]==0.0f);
        silence_submits++;
    } else {
        assert(pcm==s_mix_buffer);
        assert(s_mix_buffer[0]==(s_ports[0].running?.25f:0.0f));
        submit_count++;
    }
    if(mode!=6)frames+=256;
    if(frames>peak_queue)peak_queue=frames;
    return mode==6?-1:0;
}
Uint32 SDL_GetQueuedAudioSize(SDL_AudioDeviceID d){assert(d==1);queue_queries++;return frames*2*sizeof(float);}
const char* SDL_GetError(void){return "synthetic rejection";}
const char* SDL_GetCurrentAudioDriver(void){return mode==9?"dummy":"fixture";}
void SDL_Delay(Uint32 ms){(void)ms;}
uint32_t sys_event_find_queue_by_key(uint64_t key){assert(key==42);return 7;}
uint32_t sys_event_queue_create_direct(uint64_t k,int32_t n){(void)k;(void)n;return 7;}
int sys_event_queue_push_by_id(uint32_t q,uint64_t k,uint64_t a,uint64_t b,uint64_t c) {
    assert(q==7 && k==42 && !a && !b && !c);
    if(s_ports[0].running) {
        unsigned consumed=(unsigned)((s_ports[0].read_index-1)%8);
        for(unsigned i=0;i<512;i++)assert(s_ports[0].buffer[consumed*512+i]==0.0f);
        assert(s_mix_buffer[0]==.25f);fill_slot(consumed);
    } else assert(s_mix_buffer[0]==0.0f);
    notifications++;
    if(notifications>1 && now_ns-last_notify<min_gap)min_gap=now_ns-last_notify;
    if(now_ns-last_notify<1000000ull)batch++;else batch=1;
    if(batch>max_batch)max_batch=batch;
    if(jumped) {
        if(!resumed){resumed=1;resumed_first=now_ns;}
        /* A suspension must not turn elapsed wall time into burst consumption. */
        if(now_ns-resumed_first<5000000ull)assert(batch==1);
    }
    last_notify=now_ns;
    assert(vm_read64(0x1000)==s_ports[0].read_index%8);
    return 0;
}
/* 11: the shared pacer alone with WASAPI-shaped parameters (a 40 ms, 1920-frame
 * endpoint buffer drained 480 frames per 10 ms period), as the Windows loop sets them. */
static int pacer_wasapi_shape(void) {
    const unsigned buf=1920;AudioPacer pc={0};
    pc.prime_frames=buf/2/256*256;pc.low_frames=256;pc.high_frames=buf-256+1;
    uint64_t t=5000000000ull,next_pull=t,last=0,gap_min=~0ull;audio_pace_restart(&pc,t);
    long long padding=0;unsigned reads=0,silence_total=0,starved=0,pulls=0,overfull=0;
    for(;t<5000000000ull+10000000000ull;t+=1000000ull+137) {   /* ~1 ms polling, like Sleep(1) */
        while(t>=next_pull){pulls++;if(padding<480){if(next_pull>5050000000ull)starved++;padding=0;}else padding-=480;next_pull+=10000000ull;}
        unsigned silence;
        if(!audio_pace(&pc,t,padding,&silence))continue;
        silence_total+=silence;padding+=256ll*silence;
        if(padding+256>(long long)buf)overfull++;
        padding+=256;reads++;
        if(last && t-last<gap_min)gap_min=t-last;
        last=t;
    }
    printf("mode=11 reads=%u pulls=%u silence=%u starved=%u overfull=%u min_gap_us=%llu\n",reads,pulls,silence_total,starved,overfull,(unsigned long long)(gap_min/1000));
    assert(reads>=1874 && reads<=1876 && !starved && !overfull && silence_total==3 && gap_min>=4000000ull);
    puts("PASS shared pacer with WASAPI-shaped device");return 0;
}
/* 12: late wake-ups. The waiter asks for the next read time (audio_pace_next_ns)
 * but wakes 0-3 ms late, as on a busy host or with coarse sleeps. Reads must stay
 * at least half a period apart and keep the long-run rate. */
static int pacer_late_wakeups(void) {
    AudioPacer pc={0};pc.prime_frames=1024;pc.low_frames=256;pc.high_frames=3072;
    uint64_t t=7000000000ull,last=0,gap_min=~0ull,end=t+10000000000ull;audio_pace_restart(&pc,t);
    unsigned reads=0,rng=12345,short_gaps=0;long long q=0;uint64_t drained=t;
    while(t<end) {
        unsigned silence;
        /* device: drains continuously */
        q-=(long long)((t-drained)*48000/1000000000ull);drained=t;if(q<0)q=0;
        if(audio_pace(&pc,t,q,&silence)) {
            q+=256ll*(silence+1);reads++;
            if(last){uint64_t g=t-last;if(g<gap_min)gap_min=g;if(g<2000000ull)short_gaps++;}
            last=t;continue;
        }
        uint64_t next=audio_pace_next_ns(&pc);if(next<t)next=t;
        rng=rng*1103515245u+12345u;
        t=next+(uint64_t)((rng>>8)%3000000u);
    }
    printf("mode=12 reads=%u min_gap_us=%llu short_gaps=%u\n",reads,(unsigned long long)(gap_min/1000),short_gaps);
    assert(reads>=1860 && reads<=1876 && gap_min>=2660000ull && !short_gaps);
    puts("PASS shared pacer with late wake-ups");return 0;
}
int main(int argc,char** argv) {
    assert(argc==3);setbuf(stdout,NULL);mode=atoi(argv[1]);start_ns=last_ns=pull_ns=now_ns;
    queue_pacing=!strcmp(argv[2],"queue");assert(queue_pacing || !strcmp(argv[2],"clock"));
    if(queue_pacing)setenv("PS3RECOMP_AUDIO_PACING","queue",1);else unsetenv("PS3RECOMP_AUDIO_PACING");
    if(mode==11)return queue_pacing?0:pacer_wasapi_shape();
    if(mode==12)return queue_pacing?0:pacer_late_wakeups();
    /* 13: PS3RECOMP_AUDIO_BUFFER_MS=80 primes 40 ms (8 blocks) instead of 4 blocks; the
     * priority request must not disturb the schedule. Clock pacing only. */
    if(mode==13){if(queue_pacing)return 0;setenv("PS3RECOMP_AUDIO_BUFFER_MS","80",1);setenv("PS3RECOMP_AUDIO_THREAD_PRIORITY","1",1);}
    end_ns=start_ns+(mode==4?3000000000ull:(mode==7?10000000000ull:1000000000ull));
    s_audio_initialized=1;mutex_init(&s_audio_mutex);audio_diagnostics_init();
    AudioPortSlot* p=&s_ports[0];p->in_use=p->running=1;p->param.nChannel=2;p->param.nBlock=8;p->param.level=1;
    p->buffer=(float*)(memory+0x2000);p->read_idx_addr=0x1000;p->port_addr=0x2000;p->buf_size=16384;
    assert(cellAudioGetPortConfig(0,(CellAudioPortConfig*)(uintptr_t)0x1800)==0);
    assert(vm_read32(0x1800)==0x1000 && vm_read64(0x1808)==2 && vm_read64(0x1810)==8);
    assert(vm_read32(0x1818)==16384 && vm_read32(0x181c)==0x2000);
    for(unsigned i=0;i<8;i++)fill_slot(i);
    s_notify_queues[0].in_use=1;s_notify_queues[0].key=42;
    s_sdl_audio_dev=mode==1?0:1;
    if(mode==2 || mode==3 || mode==9)frames=1024;
    /* 9: SDL's dummy driver with PS3RECOMP_AUDIO_DUMMY_CLOCK=1 paces on the clock even
     * though its queue never drains, and nothing is queued to it. */
    if(mode==9)setenv("PS3RECOMP_AUDIO_DUMMY_CLOCK","1",1);
    struct ps3recomp_audio_host_stats st;
    /* Host timing counters (include/ps3emu/audio_host_stats.h): none before the first read. */
    assert(ps3recomp_audio_host_stats(&st)==-1 && st.version==PS3RECOMP_AUDIO_HOST_STATS_VERSION &&
           !st.periods && !st.clock_frames && !st.sample_rate);
    s_mix_thread_running=1;audio_mix_thread_func(NULL);
    printf("mode=%d pacing=%s elapsed_ns=%llu blocks=%u cursor=%llu submit=%llu silence=%llu peak_queue=%u max_batch=%u min_gap_us=%llu pulls=%u starved=%u sleeps=%u queries=%u\n",
        mode,argv[2],(unsigned long long)(now_ns-start_ns),notifications,(unsigned long long)p->read_index,(unsigned long long)submit_count,
        (unsigned long long)silence_submits,peak_queue,max_batch,(unsigned long long)(min_gap/1000),pulls,starved_pulls,sleeps,queue_queries);
    /* Clock pacing sleeps until the next read when that is under 1 ms away. */
    if(queue_pacing)assert(sleeps>0 && sleeps<(mode==7?11000:1100));
    else assert(sleeps>0 && sleeps<(mode==7?13000:1300));
    if(queue_pacing) {
        /* The previous queue-gated pacing, unchanged. */
        if(mode==2){assert(notifications==0 && p->read_index==0 && ld_be_f32(p->buffer)==.25f);}
        else if(mode==3){assert(notifications>=148 && notifications<=154);}
        else if(mode==4){assert(jumped && resumed && notifications>=180 && notifications<=195);}
        else if(mode==7){assert(notifications>=1874 && notifications<=1880);}
        else {assert(notifications>=186 && notifications<=193);}
        if(mode==8)assert(submit_count+30<notifications);
        if(mode!=6 && mode!=10)assert(peak_queue<=1280);
        assert(max_batch<=4);
        /* With a two-block device pull it reads guest blocks in pairs: the defect. */
        if(mode==10)assert(max_batch>=2 && min_gap<2000000ull);
    } else {
        /* Clock pacing: one guest read per 5.33 ms, never back to back. */
        if(mode==2){assert(notifications==8 && peak_queue==3072);}   /* stalled device: stop at the 12-block cap */
        else if(mode==3){assert(notifications>=150 && notifications<=162);}
        else if(mode==4){assert(jumped && resumed && notifications>=180 && notifications<=195);}
        else if(mode==7){assert(notifications>=1874 && notifications<=1880);}
        else {assert(notifications>=186 && notifications<=193);}
        if(mode==8)assert(submit_count+30<notifications);
        if(mode!=6)assert(peak_queue<12*256+256);   /* a read is refused at 12 blocks queued */
        if(mode==0 || mode==10)assert(peak_queue<=6*256);
        if(mode==13)assert(peak_queue>=8*256 && peak_queue<=10*256);
        assert(max_batch==1);
        if(mode!=4)assert(min_gap>=4000000ull);
        if(mode==10){assert(pulls>=90 && !starved_pulls && silence_submits<=8);}
        if(mode==1 || mode==9)assert(!silence_submits);
    }
    if(mode==1){assert(!submit_count && max_batch==1);}
    if(mode==9){assert(!submit_count);}
    if(mode==5){assert(stopped && restarted && p->read_index+17<notifications && p->read_index+21>notifications);}
    else assert(p->read_index==notifications);
    /* The counters agree with what the fixture's device and guest saw. */
    const int got=ps3recomp_audio_host_stats(&st);
    if(!notifications) assert(got==-1);
    else {
        assert(got==0 && st.version==1 && st.sample_rate==48000 && !strcmp(st.backend,"none"));
        assert(st.clock_frames==(uint64_t)(notifications-1)*256);
        if(mode==6) assert(!st.periods && st.device_errors==submit_count+silence_submits);
        else assert(st.periods==submit_count && !st.device_errors);
        assert(st.starved_frames==st.underruns*256 && st.underruns<=silence_submits);
        const double drift=(double)st.clock_frames-(double)st.clock_ns*48000.0/1e9;
        printf("stats mode=%d periods=%llu underruns=%llu late=%llu dropped=%llu errors=%llu frames=%llu ns=%llu drift=%.1f\n",
            mode,(unsigned long long)st.periods,(unsigned long long)st.underruns,(unsigned long long)st.late_periods,
            (unsigned long long)st.dropped_periods,(unsigned long long)st.device_errors,(unsigned long long)st.clock_frames,
            (unsigned long long)st.clock_ns,drift);
        /* A steady clock: clock-paced reads keep 48 kHz within a period. The queue pacing reads
         * its three-block lead at once, so it runs those 768 frames ahead. */
        if((mode==0 || mode==7) && !queue_pacing) assert(drift>-256 && drift<256);
        if((mode==0 || mode==7) && queue_pacing) assert(drift>512 && drift<1024);
        if(mode==0 || mode==7 || mode==13) assert(!st.dropped_periods && !st.late_periods && !st.underruns);
        /* A two-second suspension drops about 375 periods of backlog, not reads them. */
        if(mode==4) assert(st.dropped_periods>=360 && st.dropped_periods<=380);
        /* The queue pacing also drops the backlog its frozen device built up (mode 3). */
        else if(!(mode==3 && queue_pacing)) assert(st.dropped_periods<=1);
        /* A stalled device: the clock pacer slips the schedule at the high-water mark. */
        if(mode==2 && !queue_pacing) assert(st.late_periods>=100);
    }
    mutex_destroy(&s_audio_mutex);puts("PASS actual POSIX mixer timing/queue/control fixture");return 0;
}
