/* Synthetic console header descriptor and transaction storage; no requests. */
#include <assert.h>
#include "../cellHttp.c"
#include "../../../runtime/memory/vm_watch.c"
uint8_t* vm_base;
uint32_t ppu_vm_size;
int g_resv_store_active;
uint32_t g_ww_lo,g_ww_hi;
void ppu_resv_break_store(uint64_t a){(void)a;}
void ps3_ww_report_inline(uint32_t a,uint64_t v,int w){(void)a;(void)v;(void)w;}
int spu_coh_is_reserved(uint32_t a){(void)a;return 0;}
void spu_coh_notify_write(uint32_t a){(void)a;}
void spu_lockline_lock(void){}
void spu_lockline_unlock(void){}
#define DESCRIPTOR 0x100
#define NAME 0x200
#define VALUE 0x400
static void header(const char* name,const char* value)
{
    strcpy((char*)vm_base+NAME,name);strcpy((char*)vm_base+VALUE,value);
    vm_write32(DESCRIPTOR,NAME);vm_write32(DESCRIPTOR+4,VALUE);
}
static void unchanged(u32 error,const CellHttpHeader* descriptor)
{
    HttpTransSlot before=s_transactions[0];u8 guest[4096];memcpy(guest,vm_base,sizeof guest);
    assert((u32)cellHttpRequestSetHeader(0,descriptor)==error);
    assert(memcmp(&before,&s_transactions[0],sizeof before)==0);
    assert(memcmp(guest,vm_base,sizeof guest)==0);
}
int main(void)
{
    vm_base=calloc(1,4096);assert(vm_base);ppu_vm_size=4096;
    assert(sizeof(CellHttpHeader)==8);
    assert((u32)cellHttpRequestSetHeader(0,NULL)==0x80710002u);
    s_http_initialized=1;
    assert((u32)cellHttpRequestSetHeader(0,NULL)==0x80710011u);
    s_transactions[0].in_use=1;s_transactions[0].sock=HTTP_INVALID_SOCKET;
    header("X-Synthetic","SyntheticValue");
    assert(cellHttpRequestSetHeader(0,(const CellHttpHeader*)DESCRIPTOR)==CELL_OK);
    assert(s_transactions[0].custom_header_count==1);
    assert(strcmp(s_transactions[0].custom_headers[0].name,"X-Synthetic")==0);
    assert(strcmp(s_transactions[0].custom_headers[0].value,"SyntheticValue")==0);
    memset(vm_base+NAME,'z',4);memset(vm_base+VALUE,'z',4);
    assert(strcmp(s_transactions[0].custom_headers[0].name,"X-Synthetic")==0);
    assert(strcmp(s_transactions[0].custom_headers[0].value,"SyntheticValue")==0);
    header("x-sYnThEtIc","replacement");
    assert(cellHttpRequestSetHeader(0,(const CellHttpHeader*)DESCRIPTOR)==CELL_OK);
    assert(s_transactions[0].custom_header_count==1);
    assert(strcmp(s_transactions[0].custom_headers[0].value,"replacement")==0);
    /* Set replaces all existing case-insensitive matches, unlike append. */
    s_transactions[0].custom_headers[1]=s_transactions[0].custom_headers[0];
    strcpy(s_transactions[0].custom_headers[2].name,"Other");
    strcpy(s_transactions[0].custom_headers[2].value,"keep");
    s_transactions[0].custom_header_count=3;
    assert(cellHttpRequestSetHeader(0,(const CellHttpHeader*)DESCRIPTOR)==CELL_OK);
    assert(s_transactions[0].custom_header_count==2);
    assert(strcmp(s_transactions[0].custom_headers[1].value,"keep")==0);
    header("Empty-Value","");assert(cellHttpRequestSetHeader(0,(const CellHttpHeader*)DESCRIPTOR)==CELL_OK);
    header("Valid-Token","spaces and\ttab");assert(cellHttpRequestSetHeader(0,(const CellHttpHeader*)DESCRIPTOR)==CELL_OK);
    unchanged(0x80710004u,NULL);
    header("Bad Name","value");unchanged(0x80710008u,(const CellHttpHeader*)DESCRIPTOR);
    header("","value");unchanged(0x80710008u,(const CellHttpHeader*)DESCRIPTOR);
    header("Name","bad\r\nInjected: value");unchanged(0x80710008u,(const CellHttpHeader*)DESCRIPTOR);
    header("Name","bad\x7f");unchanged(0x80710008u,(const CellHttpHeader*)DESCRIPTOR);
    header("Name","value");vm_write32(DESCRIPTOR,0);unchanged(0x80710008u,(const CellHttpHeader*)DESCRIPTOR);
    header("Name","value");vm_write32(DESCRIPTOR+4,0);unchanged(0x80710008u,(const CellHttpHeader*)DESCRIPTOR);
    header("Name","value");unchanged(0x80710008u,(const CellHttpHeader*)4092);
    vm_write32(DESCRIPTOR+4,4094);vm_base[4094]='a';vm_base[4095]='a';unchanged(0x80710008u,(const CellHttpHeader*)DESCRIPTOR);
#if UINTPTR_MAX>UINT32_MAX
    header("Name","value");unchanged(0x80710008u,(const CellHttpHeader*)(uintptr_t)0x100000100ull);
    unchanged(0x80710008u,(const CellHttpHeader*)(uintptr_t)0x100000000ull);
#endif
    header("Name","value");memset(vm_base+NAME,'n',127);vm_base[NAME+127]=0;
    memset(vm_base+VALUE,'v',511);vm_base[VALUE+511]=0;
    assert(cellHttpRequestSetHeader(0,(const CellHttpHeader*)DESCRIPTOR)==CELL_OK);
    header("Name","value");memset(vm_base+NAME,'n',128);unchanged(0x80710045u,(const CellHttpHeader*)DESCRIPTOR);
    header("Name","value");memset(vm_base+VALUE,'v',512);unchanged(0x80710045u,(const CellHttpHeader*)DESCRIPTOR);
    s_transactions[0].custom_header_count=CELL_HTTP_MAX_CUSTOM_HEADERS;
    for(u32 i=0;i<CELL_HTTP_MAX_CUSTOM_HEADERS;++i)snprintf(s_transactions[0].custom_headers[i].name,128,"Header-%u",i);
    header("Brand-New","value");unchanged(0x80710003u,(const CellHttpHeader*)DESCRIPTOR);
    header("header-0","full-table replacement");assert(cellHttpRequestSetHeader(0,(const CellHttpHeader*)DESCRIPTOR)==CELL_OK);
    assert(s_transactions[0].custom_header_count==CELL_HTTP_MAX_CUSTOM_HEADERS);
    assert(strcmp(s_transactions[0].custom_headers[0].value,"full-table replacement")==0);
    free(vm_base);puts("PASS: console SetHeader guest descriptor, copy, replacement and atomic validation");return 0;
}
