/* Synthetic console URI ABI; no title data or network requests. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "../cellHttpUtil.c"
#ifndef _WIN32
#include "../cellHttp.c" /* Real descriptor consumer; never SendRequest. */
#include "../../../runtime/memory/vm_watch.c"
#endif
uint8_t* vm_base;
uint32_t ppu_vm_size;
int g_resv_store_active;
uint32_t g_ww_lo, g_ww_hi;
void ppu_resv_break_store(uint64_t a) { (void)a; }
void ps3_ww_report_inline(uint32_t a,uint64_t v,int w) { (void)a;(void)v;(void)w; }
int spu_coh_is_reserved(uint32_t a) { (void)a;return 0; }
void spu_coh_notify_write(uint32_t a) { (void)a; }
void spu_lockline_lock(void) {}
void spu_lockline_unlock(void) {}
#define URL 0x400
#define URI 0x90
#define POOL 0x800
#define REQUIRED 0x74
static void prepare(const char* url)
{
    memset(vm_base, 0xa5, ppu_vm_size);
    strcpy((char*)vm_base+URL,url);
}
static void parsed(const char* url,const char* scheme,const char* host,
                   const char* user,const char* password,const char* path,u32 port)
{
    prepare(url);
    assert(cellHttpUtilParseUri(NULL,(const char*)URL,NULL,0,(u32*)REQUIRED)==CELL_OK);
    const u32 needed=vm_read32(REQUIRED);
    const char* expected[]={scheme,host,user,password,path};
    u32 total=0;for(int i=0;i<5;++i)total+=(u32)strlen(expected[i])+1;
    assert(needed==total);
    assert(vm_base[URI]==0xa5 && vm_base[POOL]==0xa5);
    assert(cellHttpUtilParseUri((CellHttpUri*)URI,(const char*)URL,
                               (void*)POOL,needed,NULL)==CELL_OK);
    for(int i=0;i<5;++i) {
        u32 ea=vm_read32(URI+4*i);
        assert(ea>=POOL && ea<POOL+needed);
        assert(strcmp((char*)vm_base+ea,expected[i])==0);
    }
    assert(vm_read32(URI+20)==port && vm_read32(URI+24)==0);
    assert(vm_base[URI-1]==0xa5 && vm_base[URI+28]==0xa5);
    assert(vm_base[POOL-1]==0xa5 && vm_base[POOL+needed]==0xa5);
#ifndef _WIN32
    assert(cellHttpInit(NULL,0)==CELL_OK);
    assert(cellHttpCreateClient((CellHttpClientId*)0x200)==CELL_OK);
    u32 client=*(u32*)(vm_base+0x200);
    strcpy((char*)vm_base+0x300,"GET");
    assert(cellHttpCreateTransaction((CellHttpTransId*)0x204,client,
                                    (const char*)0x300,(const CellHttpUri*)URI)==CELL_OK);
    u32 transaction=vm_read32(0x204);
    assert(strcmp(s_transactions[transaction].hostname,host)==0);
    assert(strcmp(s_transactions[transaction].path,path)==0);
    assert(s_transactions[transaction].port==port);
    assert(cellHttpDestroyClient(client)==CELL_OK);
    assert(cellHttpEnd()==CELL_OK);
#endif
}
static void no_write(s32 error,const char* url,CellHttpUri* uri,const char* input,
                     void* pool,u32 size,u32* required)
{
    prepare(url);
    u8 snapshot[8192];memcpy(snapshot,vm_base,sizeof snapshot);
    assert(cellHttpUtilParseUri(uri,input,pool,size,required)==error);
    assert(memcmp(snapshot,vm_base,sizeof snapshot)==0);
}
int main(void)
{
    ppu_vm_size=8192;vm_base=malloc(ppu_vm_size);assert(vm_base);
    parsed("http://example.test/news","http","example.test","","","/news",80);
    parsed("https://u:p@example.test:8443/a%20b?q=x%2Fy#section",
           "https","example.test","u","p","/a%20b?q=x%2Fy",8443);
    parsed("https://example.test","https","example.test","","","/",443);
    parsed("http://[::1]:8080/","http","[::1]","","","/",8080);
    no_write((s32)0x80711003,"http://e/",(CellHttpUri*)URI,NULL,(void*)POOL,128,NULL);
    no_write((s32)0x80711002,"http://e/",NULL,(const char*)URL,NULL,0,NULL);
    const char* bad[]={"", "relative/path", "1bad://host/", "http:///x", "http://e:65536/",
                       "http://e:abc/", "http://e:/", "http://e/a b", "http://e/%xz", "http://[broken]/", "http://u[bad]@e/", "http://e/a[b]"};
    for(u32 i=0;i<sizeof bad/sizeof bad[0];++i)
        no_write((s32)0x80711005,bad[i],(CellHttpUri*)URI,(const char*)URL,(void*)POOL,128,(u32*)REQUIRED);
    no_write((s32)0x80711004,"http://e/",(CellHttpUri*)URI,(const char*)URL,(void*)POOL,1,(u32*)REQUIRED);
    no_write((s32)0x80711009,"http://e/",(CellHttpUri*)8180,(const char*)URL,(void*)POOL,128,NULL);
    no_write((s32)0x80711009,"http://e/",(CellHttpUri*)URI,(const char*)URL,(void*)8190,128,NULL);
    no_write((s32)0x80711009,"http://e/",NULL,(const char*)URL,NULL,0,(u32*)8190);
#if UINTPTR_MAX>UINT32_MAX
    no_write((s32)0x80711009,"http://e/",NULL,(const char*)(uintptr_t)0x100000400ull,NULL,0,(u32*)REQUIRED);
    no_write((s32)0x80711009,"http://e/",(CellHttpUri*)(uintptr_t)0x100000090ull,(const char*)URL,(void*)POOL,128,NULL);
    no_write((s32)0x80711009,"http://e/",(CellHttpUri*)URI,(const char*)URL,(void*)(uintptr_t)0x100000800ull,128,NULL);
#endif
#if UINTPTR_MAX>UINT32_MAX
    no_write((s32)0x80711009,"http://e/",(CellHttpUri*)(uintptr_t)0x100000090ull,(const char*)URL,NULL,0,(u32*)REQUIRED);
    no_write((s32)0x80711009,"http://e/",NULL,(const char*)URL,(void*)(uintptr_t)0x100000800ull,128,(u32*)REQUIRED);
#endif
    no_write((s32)0x80711009,"http://e/",(CellHttpUri*)URI,(const char*)URL,(void*)URI,128,NULL);
    no_write((s32)0x80711009,"http://e/",(CellHttpUri*)URI,(const char*)URL,(void*)POOL,128,(u32*)POOL);
    parsed("HtTpS://example.test?key=one","HtTpS","example.test","","","/?key=one",443);
    prepare("http://example.test/legacy");
    assert(ps3_http_util_parse_uri_inline((CellHttpUtilUri*)0x1000,(const char*)URL,NULL,0,NULL)==CELL_OK);
    assert(cellHttpUtilBuildUri((char*)0x600,128,(const CellHttpUtilUri*)0x1000,NULL)==CELL_OK);
    assert(strcmp((char*)vm_base+0x600,"http://example.test/legacy")==0);
    prepare("http://e/");memset(vm_base+URL,'x',ppu_vm_size-URL);
    u8 saved[8192];memcpy(saved,vm_base,sizeof saved);
    assert((u32)cellHttpUtilParseUri(NULL,(const char*)URL,NULL,0,(u32*)REQUIRED)==0x80711009u);
    assert(memcmp(saved,vm_base,sizeof saved)==0);
    free(vm_base);puts("PASS: console URI size query, exact28-byte fill, pool, errors and consumer interop");return 0;
}
