#ifndef PAD_FILE_OWNED_H
#define PAD_FILE_OWNED_H
/* Optional D1 digital channel. Included after the existing POSIX diagnostic
 * lock, path and nonce declarations; legacy/A1 have no changed wire format. */
typedef struct { uint64_t window_id,generation,osk_token; int focused,osk_active,osk_focused; } PadOwnedFocus;
#ifndef PAD_D1_FOCUS_SNAPSHOT
#define PAD_D1_FOCUS_SNAPSHOT(out) memset((out),0,sizeof *(out))
#endif
typedef struct {
    uint64_t sequence,deadline,pid,window,generation;
    unsigned reports,mask,delivered;
    int phase; /* 0 idle, 1 held, 2 neutral awaiting positive guest report */
    const char* status;
} PadOwnedCommand;
static atomic_int pad_owned_mode; /* 0 unknown,1 off,2 D1 */
static int pad_owned_ready,pad_owned_seen;
static uint64_t pad_owned_sequence,pad_owned_state_time;
static PadOwnedFocus pad_owned_focus;
static PadOwnedCommand pad_owned_command;
static inline int pad_file_owned_selected(void) {
    int mode=atomic_load(&pad_owned_mode);
    if(!mode){const char*p=getenv("PAD_FILE_PROTOCOL");mode=p&&!strcmp(p,"D1")?2:1;atomic_store(&pad_owned_mode,mode);}
    return mode==2;
}
static inline int pad_owned_write(const char*suffix,const char*body) {
    char path[3900],tmp[4000];
    snprintf(path,sizeof path,"%s.%s",pad_analog_path,suffix);
    snprintf(tmp,sizeof tmp,"%s.tmp.%ld",path,(long)getpid());
    int fd=open(tmp,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW,0600);if(fd<0)return 0;
    const size_t n=strlen(body);int ok=write(fd,body,n)==(ssize_t)n;
    if(close(fd))ok=0;
    if(ok&&!rename(tmp,path))return 1;
    unlink(tmp);return 0;
}
static inline int pad_owned_number(const char**cursor,uint64_t*out) {
    const char*p=*cursor;while(isspace((unsigned char)*p))++p;
    if(*p<'0'||*p>'9')return 0;uint64_t value=0;
    do{unsigned digit=(unsigned)(*p++-'0');if(value>(UINT64_MAX-digit)/10)return 0;value=value*10+digit;}while(*p>='0'&&*p<='9');
    if(*p&&!isspace((unsigned char)*p))return 0;
    *cursor=p;*out=value;return 1;
}
static inline int pad_owned_parse(const char*line,uint64_t now,const PadOwnedFocus*expected,int cancel,PadOwnedCommand*out) {
    if(strncmp(line,"D1 ",3))return 0;
    const char*p=line+3,*start=p;while(*p&&!isspace((unsigned char)*p))++p;
    if((size_t)(p-start)!=strlen(pad_analog_nonce)||memcmp(start,pad_analog_nonce,(size_t)(p-start)))return 0;
    uint64_t v[7];for(unsigned i=0;i<7;i++)if(!pad_owned_number(&p,&v[i]))return 0;
    while(isspace((unsigned char)*p))++p;
    if(*p||!v[0]||v[0]<=pad_owned_sequence||v[1]>120||!v[2]||(!cancel&&v[2]<=now)||(v[2]>now&&v[2]-now>10000)||
       v[3]!=(uint64_t)getpid()||v[4]!=expected->window_id||v[5]!=expected->generation||
       !v[4]||v[6]>65535||(!v[1]&&v[6]))return 0;
    *out=(PadOwnedCommand){v[0],v[2],v[3],v[4],v[5],(unsigned)v[1],(unsigned)v[6],0,v[1]?1:2,v[1]?"consumed":"released"};return 1;
}
static inline int pad_owned_mailbox(char*line,size_t capacity,int discard) {
    int fd=open(pad_analog_path,O_RDWR|O_NOFOLLOW|O_NONBLOCK);if(fd<0)return errno==ENOENT?1:0;
    struct stat st;int ok=!fstat(fd,&st)&&S_ISREG(st.st_mode)&&st.st_uid==getuid();
    if(ok&&!discard){
        if(st.st_size>0&&st.st_size<(off_t)capacity){
            ssize_t n=read(fd,line,(size_t)st.st_size);
            if(n==st.st_size&&!memchr(line,0,(size_t)n))line[n]=0;else ok=0;
        }else if(st.st_size)ok=0;
    }
    /* Consume only the inspected ordinary inode; never follow links or clear a
     * replacement pathname. Invalid bounded commands cannot jam later input. */
    if(ok)ok=!ftruncate(fd,0);
    if(close(fd))ok=0;return ok;
}
static inline int pad_owned_state(uint64_t now) {
    char body[1024];
    snprintf(body,sizeof body,"{\"version\":1,\"protocol\":\"D1\",\"nonce\":\"%s\",\"pid\":%ld,\"window_id\":%llu,\"focus_generation\":%llu,\"focused\":%s,\"osk_active\":%s,\"osk_focused\":%s,\"osk_token\":%llu,\"clock_ms\":%llu}\n",
        pad_analog_nonce,(long)getpid(),(unsigned long long)pad_owned_focus.window_id,(unsigned long long)pad_owned_focus.generation,
        pad_owned_focus.focused?"true":"false",pad_owned_focus.osk_active?"true":"false",pad_owned_focus.osk_focused?"true":"false",(unsigned long long)pad_owned_focus.osk_token,(unsigned long long)now);
    if(!pad_owned_write("state",body))return 0;pad_owned_state_time=now;return 1;
}
static inline int pad_file_owned_begin(uint64_t now,unsigned*mask) {
    *mask=0;if(!pad_file_owned_selected())return 0;
    if(atomic_flag_test_and_set_explicit(&pad_analog_lock,memory_order_acquire))return 0;
    if(!pad_owned_seen){
        const char*p=getenv("PAD_FILE"),*n=getenv("PAD_FILE_ANALOG_NONCE"),*f=getenv("PAD_FILE_REQUIRE_FOCUS");
        pad_owned_seen=1;
        if(p&&p[0]=='/'&&strlen(p)<sizeof pad_analog_path&&pad_analog_token(n)&&f&&!strcmp(f,"1")){
            strcpy(pad_analog_path,p);strcpy(pad_analog_nonce,n);pad_owned_ready=1;
        }
    }
    if(!pad_owned_ready)return 1; /* selected but invalid configuration: neutral */
    PadOwnedFocus focus;memset(&focus,0,sizeof focus);PAD_D1_FOCUS_SNAPSHOT(&focus);
    if(focus.osk_active)focus.focused=0;
    int changed=focus.window_id!=pad_owned_focus.window_id||focus.generation!=pad_owned_focus.generation||focus.focused!=pad_owned_focus.focused||focus.osk_active!=pad_owned_focus.osk_active||focus.osk_focused!=pad_owned_focus.osk_focused||focus.osk_token!=pad_owned_focus.osk_token;
    int allowed=focus.focused&&!focus.osk_active&&focus.window_id;
    PadOwnedFocus previous=pad_owned_focus;
    int fresh=!previous.window_id;pad_owned_focus=focus;
    if((changed&&!fresh)||!allowed){
        if(pad_owned_command.phase){pad_owned_command.phase=2;pad_owned_command.status="canceled";}
        char queued[512]={0};PadOwnedCommand canceled;
        if(!pad_owned_mailbox(queued,sizeof queued,0))allowed=0;
        else if(!pad_owned_command.phase&&*queued&&
            pad_owned_parse(queued,now,fresh?&focus:&previous,1,&canceled)){
            canceled.phase=2;canceled.status="canceled";pad_owned_command=canceled;pad_owned_sequence=canceled.sequence;
        }
        /* A regain poll is cancellation-only. A later fresh command is needed. */
        if(changed&&!fresh)allowed=0;
    }
    if(changed||!pad_owned_state_time||now-pad_owned_state_time>=50)
        if(!pad_owned_state(now))allowed=0;
    if(!allowed&&pad_owned_command.phase==1){pad_owned_command.phase=2;pad_owned_command.status="canceled";}
    if(pad_owned_command.phase==1&&now>=pad_owned_command.deadline){pad_owned_command.phase=2;pad_owned_command.status="expired";}
    if(allowed){
        char line[512]={0};PadOwnedCommand command;
        if(pad_owned_mailbox(line,sizeof line,0)&&*line&&pad_owned_parse(line,now,&pad_owned_focus,0,&command)
            &&(!pad_owned_command.phase||!command.reports)){
            pad_owned_command=command;pad_owned_sequence=command.sequence;
        }
    }
    if(allowed&&pad_owned_command.phase==1)*mask=pad_owned_command.mask;
    return 1;
}
static inline void pad_file_owned_commit(int positive,uint64_t now) {
    if(positive&&pad_owned_command.phase){
        if(pad_owned_command.phase==1){if(++pad_owned_command.delivered==pad_owned_command.reports)pad_owned_command.phase=2;}
        else{
            char body[1024];PadOwnedCommand*c=&pad_owned_command;
            snprintf(body,sizeof body,"{\"version\":1,\"protocol\":\"D1\",\"nonce\":\"%s\",\"sequence\":%llu,\"pid\":%llu,\"window_id\":%llu,\"focus_generation\":%llu,\"mask\":%u,\"delivered\":%u,\"requested\":%u,\"status\":\"%s\",\"neutral_delivered\":true,\"clock_ms\":%llu}\n",
                pad_analog_nonce,(unsigned long long)c->sequence,(unsigned long long)c->pid,(unsigned long long)c->window,(unsigned long long)c->generation,
                c->mask,c->delivered,c->reports,c->status,(unsigned long long)now);
            if(pad_owned_write("ack",body))c->phase=0;
        }
    }
    atomic_flag_clear_explicit(&pad_analog_lock,memory_order_release);
}
#endif
