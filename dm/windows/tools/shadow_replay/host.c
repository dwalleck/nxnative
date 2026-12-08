#define main ticket_embedded_main
#include "m2_host.c"
#undef main
void ticket_watch_region(void *data,size_t size) {
    arena=heap=(struct dm_span){(uintptr_t)data,size};texture_watch_enable(arena.base,arena.size);
}
int ticket_replace_pages(void *data,size_t size) {
    MEMORY_BASIC_INFORMATION info;
    decommit((uintptr_t)data,size);
    if(VirtualQuery(data,&info,sizeof(info))!=sizeof(info) || info.State!=MEM_RESERVE) return 0;
    commit((uintptr_t)data,size);
    return VirtualQuery(data,&info,sizeof(info))==sizeof(info) && info.State==MEM_COMMIT;
}
