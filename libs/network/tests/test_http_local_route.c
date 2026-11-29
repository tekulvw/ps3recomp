/* Real guest-EA HTTP calls; only the manufactured loopback server can be used. */
#ifdef _WIN32
#include <stdio.h>
int main(void){puts("SKIP: POSIX fixture");return 0;}
#else
#include <assert.h>
#include <sys/socket.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
static int real_transport;
static int policy_dns(const char* node,const char* service,const struct addrinfo* hints,struct addrinfo** out)
{
    if(!real_transport){puts("NETWORK_TRIPWIRE");fflush(stdout);_Exit(91);}
    assert(!strcmp(node,"127.0.0.1")&&hints->ai_family==AF_INET&&(hints->ai_flags&AI_NUMERICHOST));
    return getaddrinfo(node,service,hints,out);
}
static int policy_socket(int domain,int type,int protocol)
{if(!real_transport){puts("NETWORK_TRIPWIRE");fflush(stdout);_Exit(92);}return socket(domain,type,protocol);}
static int policy_connect(int fd,const struct sockaddr* a,socklen_t n)
{if(!real_transport){puts("NETWORK_TRIPWIRE");fflush(stdout);_Exit(93);}return connect(fd,a,n);}
#define getaddrinfo policy_dns
#define socket policy_socket
#define connect policy_connect
#include "../cellHttp.c"
#include "../cellHttpUtil.c"
#include "../../../runtime/memory/vm_watch.c"
#undef getaddrinfo
#undef socket
#undef connect
uint8_t* vm_base;uint32_t ppu_vm_size;
int g_resv_store_active;uint32_t g_ww_lo,g_ww_hi;
void ppu_resv_break_store(uint64_t a){(void)a;}
void ps3_ww_report_inline(uint32_t a,uint64_t v,int w){(void)a;(void)v;(void)w;}
int spu_coh_is_reserved(uint32_t a){(void)a;return 0;}
void spu_coh_notify_write(uint32_t a){(void)a;}
void spu_lockline_lock(void){}void spu_lockline_unlock(void){}
int main(int argc,char** argv)
{
    assert(PS3RECOMP_HTTP_LOCAL_POLICY_VERSION==1u);
    assert(argc==2);const char* mode=argv[1];setvbuf(stdout,NULL,_IONBF,0);
    vm_base=calloc(1,65536);assert(vm_base);ppu_vm_size=65536;
    strcpy((char*)vm_base+0x100,"http");strcpy((char*)vm_base+0x120,"127.0.0.1");
    strcpy((char*)vm_base+0x180,"/news/index.xml");strcpy((char*)vm_base+0x380,"GET");
    strcpy((char*)vm_base+0x400,"BODY_SECRET_CANARY");
    int listener=-1;unsigned port=8080;
    if(!strcmp(mode,"allow")||!strcmp(mode,"allow-framing")||!strcmp(mode,"parse-allow")||!strcmp(mode,"redirect")){
        listener=socket(AF_INET,SOCK_STREAM,0);assert(listener>=0);
        struct sockaddr_in a={0};a.sin_family=AF_INET;a.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
        socklen_t n=sizeof a;assert(!bind(listener,(struct sockaddr*)&a,n)&&!listen(listener,1));
        assert(!getsockname(listener,(struct sockaddr*)&a,&n));port=ntohs(a.sin_port);
        char text[8];snprintf(text,sizeof text,"%u",port);setenv("PS3RECOMP_HTTP_LOCAL_PORT",text,1);real_transport=1;
    }
    if(!strcmp(mode,"route"))strcpy((char*)vm_base+0x180,"/other");
    if(!strcmp(mode,"query"))strcpy((char*)vm_base+0x180,"/news/index.xml?QUERY_SECRET_CANARY#FRAGMENT_SECRET_CANARY");
    if(!strcmp(mode,"control"))strcpy((char*)vm_base+0x180,"/news/\nindex.xml");
    if(!strcmp(mode,"configured-host")){const char* h=getenv("PS3RECOMP_HTTP_LOCAL_HOST");assert(h&&strlen(h)<256);strcpy((char*)vm_base+0x120,h);}
    if(!strcmp(mode,"host"))strcpy((char*)vm_base+0x120,"127.0.0.2");
    if(!strcmp(mode,"public"))strcpy((char*)vm_base+0x120,"198.51.100.212");
    if(!strcmp(mode,"hostname"))strcpy((char*)vm_base+0x120,"localhost");
    if(!strcmp(mode,"method"))strcpy((char*)vm_base+0x380,"POST");
    if(!strcmp(mode,"scheme"))strcpy((char*)vm_base+0x100,"https");
    if(!strcmp(mode,"long-path")){memset(vm_base+0x1800,'a',600);vm_base[0x1800]='/';vm_base[0x1800+600]=0;}
    vm_write32(0x200,0x100);vm_write32(0x204,0x120);vm_write32(0x208,0);vm_write32(0x20C,0);
    if(!strcmp(mode,"credentials"))vm_write32(0x208,0x400);
    vm_write32(0x210,!strcmp(mode,"long-path")?0x1800:0x180);vm_write32(0x214,port);vm_write32(0x218,0);
    if(!strncmp(mode,"parse-",6)) {
        snprintf((char*)vm_base+0x2000,256,"http://127.0.0.1:%u/news/index.xml%s",port,
            !strcmp(mode,"parse-fragment")?"#FRAGMENT_SECRET_CANARY":"");
        vm_write32(0x320,0xA5A5A5A5);unsigned char saved[28];memcpy(saved,vm_base+0x200,28);
        s32 parsed=cellHttpUtilParseUri(NULL,(void*)(uintptr_t)0x2000,NULL,0,(void*)(uintptr_t)0x320);
        if(parsed==(s32)CELL_HTTP_UTIL_ERROR_INVALID_URI) {
            assert(!strcmp(mode,"parse-fragment")&&vm_read32(0x320)==0xA5A5A5A5);
            assert(cellHttpUtilParseUri((void*)(uintptr_t)0x200,(void*)(uintptr_t)0x2000,
                (void*)(uintptr_t)0x2800,512,(void*)(uintptr_t)0x320)==parsed);
            assert(!memcmp(saved,vm_base+0x200,28));puts("LOCAL_URI_REJECT");return 0;
        }
        assert(parsed==CELL_OK);
        assert(cellHttpUtilParseUri((void*)(uintptr_t)0x200,(void*)(uintptr_t)0x2000,
            (void*)(uintptr_t)0x2800,vm_read32(0x320),NULL)==CELL_OK);
    }
    assert(cellHttpInit(NULL,0)==CELL_OK&&cellHttpCreateClient((void*)(uintptr_t)0x300)==CELL_OK);
    CellHttpClientId c=*(CellHttpClientId*)(vm_base+0x300);
    assert(cellHttpCreateTransaction((void*)(uintptr_t)0x304,c,(void*)(uintptr_t)0x380,(void*)(uintptr_t)0x200)==CELL_OK);
    CellHttpTransId t=vm_read32(0x304);
    strcpy((char*)vm_base+0x500,"HEADER_NAME_SECRET_CANARY");strcpy((char*)vm_base+0x540,"HEADER_HMAC_SECRET_CANARY");
    assert(cellHttpAddRequestHeader(t,(void*)(uintptr_t)0x500,(void*)(uintptr_t)0x540)==CELL_OK);
    if(!strncmp(mode,"header-",7)) {
        const char* name="X-Test";const char* value="normal";
        if(!strcmp(mode,"header-length")){name="Content-Length";value="1";}
        if(!strcmp(mode,"header-transfer")){name="Transfer-Encoding";value="chunked";}
        if(!strcmp(mode,"header-host")){name="Host";value="external.invalid";}
        if(!strcmp(mode,"header-crlf"))value="value\r\nGET /other HTTP/1.1";
        strcpy((char*)vm_base+0x600,name);strcpy((char*)vm_base+0x680,value);
        assert(cellHttpAddRequestHeader(t,(void*)(uintptr_t)0x600,(void*)(uintptr_t)0x680)==CELL_OK);
    }
    if(!strcmp(mode,"allow-framing")) {
        strcpy((char*)vm_base+0x600,"Host");strcpy((char*)vm_base+0x680,"127.0.0.1");
        assert(cellHttpAddRequestHeader(t,(void*)(uintptr_t)0x600,(void*)(uintptr_t)0x680)==CELL_OK);
        strcpy((char*)vm_base+0x600,"Content-Length");strcpy((char*)vm_base+0x680,"0");
        assert(cellHttpAddRequestHeader(t,(void*)(uintptr_t)0x600,(void*)(uintptr_t)0x680)==CELL_OK);
        assert(cellHttpSetRequestContentLength(t,0)==CELL_OK);
    }
    if(!strcmp(mode,"length"))assert(cellHttpSetRequestContentLength(t,1)==CELL_OK);
    if(!strcmp(mode,"header-overflow")) {
        strcpy((char*)vm_base+0x600,"X-Large");memset(vm_base+0x680,'x',500);vm_base[0x680+500]=0;
        for(unsigned i=0;i<10;i++)assert(cellHttpAddRequestHeader(t,(void*)(uintptr_t)0x600,(void*)(uintptr_t)0x680)==CELL_OK);
    }
    const int body=!strcmp(mode,"body");
    assert(cellHttpSendRequest(t,body?(void*)(uintptr_t)0x400:NULL,body?18:0,(void*)(uintptr_t)0x308)==CELL_OK);
    assert(listener>=0);int peer=accept(listener,NULL,NULL);assert(peer>=0);
    char req[4096]={0};size_t used=0;while(!strstr(req,"\r\n\r\n")){ssize_t n=recv(peer,req+used,sizeof req-used-1,0);assert(n>0);used+=(size_t)n;}
    assert(strstr(req,"GET /news/index.xml HTTP/1.1\r\nHost: 127.0.0.1\r\n"));
    assert(strstr(req,"HEADER_NAME_SECRET_CANARY: HEADER_HMAC_SECRET_CANARY\r\n"));
    const char* xml="<news>XML_BODY_SECRET_CANARY</news>";char response[512];
    if(!strcmp(mode,"redirect"))snprintf(response,sizeof response,"HTTP/1.1 302 Found\r\nLocation: http://external.invalid/QUERY_SECRET_CANARY\r\nContent-Length: 0\r\n\r\n");
    else snprintf(response,sizeof response,"HTTP/1.1 200 OK\r\nContent-Length: %zu\r\n\r\n%s",strlen(xml),xml);
    assert(send(peer,response,strlen(response),0)==(ssize_t)strlen(response));close(peer);close(listener);
    assert(cellHttpResponseGetStatusCode(t,(void*)(uintptr_t)0x310)==CELL_OK);
    assert(vm_read32(0x310)==(!strcmp(mode,"redirect")?302u:200u));
    if(strcmp(mode,"redirect")){
        assert(cellHttpRecvResponse(t,(void*)(uintptr_t)0x1000,256,(void*)(uintptr_t)0x314)==CELL_OK);
        assert(vm_read32(0x314)==strlen(xml)&&!memcmp(vm_base+0x1000,xml,strlen(xml)));
    }
    cellHttpDestroyTransaction(t);cellHttpDestroyClient(c);cellHttpEnd();free(vm_base);
    puts("LOCAL_FIXTURE_PASS");return 0;
}
#endif
