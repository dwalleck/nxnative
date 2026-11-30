/* Host-owned only. Never interpret guest storage bytes as diagnostic identities. */
struct life_tex { struct life_tex *next; const struct headless_texture *object; uint64_t tex,pool; };
static SRWLOCK life_lock=SRWLOCK_INIT;
static struct life_tex *life_buckets[4096]; static uint64_t life_seq;
static struct life_tex **life_find(const struct headless_texture *t){uintptr_t k=(uintptr_t)t>>4;struct life_tex **at=&life_buckets[(k^(k>>14))&4095];while(*at && (*at)->object!=t) at=&(*at)->next;return at;}
static void ledger_texture_birth(const struct headless_texture *t){
    AcquireSRWLockShared(&pool_alias_lock);const struct pool *owner=t->pool->backing?t->pool->backing:t->pool;
    const struct nvn_live_pool *live=*live_pool_link(owner);const uint64_t pool=live?live->ledger_serial:0;ReleaseSRWLockShared(&pool_alias_lock);
    AcquireSRWLockExclusive(&life_lock);struct life_tex **at=life_find(t);
    if(!*at){*at=calloc(1,sizeof **at);if(!*at)dm_fail("texture lifetime observer OOM");}
    (*at)->object=t;(*at)->tex=++life_seq;(*at)->pool=pool;ReleaseSRWLockExclusive(&life_lock);
}
static void ledger_texture_death(const struct headless_texture *t){AcquireSRWLockExclusive(&life_lock);struct life_tex **at=life_find(t);if(*at){struct life_tex *old=*at;*at=old->next;free(old);}ReleaseSRWLockExclusive(&life_lock);}
static void ledger_texture_registered(struct texture_binding *binding,const struct headless_texture *t,uint64_t serial){
    AcquireSRWLockShared(&life_lock);const struct life_tex *v=*life_find(t);binding->observed_reg=serial;if(v){binding->observed_tex=v->tex;binding->observed_pool=v->pool;}ReleaseSRWLockShared(&life_lock);
}
/* Replay already holds descriptor_lock shared. Generation is globally unique. */
int ledger_identity(uint64_t generation,unsigned tid,uint64_t *tex,uint64_t *reg,uint64_t *pool){
    for(const struct descriptor_table *t=descriptor_tables;t;t=t->next){
        if(t->generation!=generation || t->sampler) continue;
        if(tid<(unsigned)t->reserved || tid>=(unsigned)t->count)return 0;
        const struct texture_binding *b=t->textures[tid-(unsigned)t->reserved];if(!b || !b->observed_pool||!b->observed_tex||!b->observed_reg)return 0;
        *tex=b->observed_tex;*reg=b->observed_reg;*pool=b->observed_pool;return 1;
    } return 0;
}
