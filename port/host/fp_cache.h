/* Render-thread-owned immutable fragment variants. Never overwrite in-flight code. */
#ifndef SMG_FP_CACHE_H
#define SMG_FP_CACHE_H
#ifndef SMG_FP_CACHE
#define SMG_FP_CACHE 1
#endif
#ifndef SMG_BIND_FRAGMENT
#define SMG_BIND_FRAGMENT(fp,offset) rsxLoadFragmentProgramLocation(ctx,(rsxFragmentProgram*)(fp),offset,GCM_LOCATION_RSX)
#endif
#ifndef SMG_FRAGMENT_CODE_CHANGED
#define SMG_FRAGMENT_CODE_CHANGED() ((void)0)
#endif
enum { FP_BIND_MAX=128, FP_PLAN_BUCKETS=512, FP_VARIANT_BUCKETS=4096, FP_VARIANTS=2048,
 FP_CODE_BUDGET=8u<<20, FP_KEY_BUDGET=2u<<20 };
typedef struct FpBinding {uint32_t kind,row,count;const uint32_t *offsets;} FpBinding;
typedef struct FpPlan {
 const rsxFragmentProgram *program;uint32_t size,code_size,count;const char *fold;
 struct FpPlan *next;FpBinding bindings[];
} FpPlan;
typedef struct FpVariant {
 FpPlan *plan;uint64_t hash;uint32_t offset,last_frame,bytes,next;uint8_t *key,*code;
} FpVariant;
static FpPlan *gFpPlans[FP_PLAN_BUCKETS];
static FpVariant gFpVariants[FP_VARIANTS];
static uint32_t gFpBuckets[FP_VARIANT_BUCKETS],gFpPlanCount,gFpCodeBytes,gFpKeyBytes,gFpVariantCount;
static uint32_t gFpCacheHits,gFpCacheMisses,gFpCacheFallback,gFpCacheEvictions,gFpCacheUploads;
static uint32_t gFpEvictFrame,gFpEvictThisFrame,gFpNextSlot;
static uint64_t gFpPatchAvoided,gFpCacheNs;
static FpPlan *fp_plan(const rsxFragmentProgram *fp,uint32_t size) {
 uint32_t bucket=((uintptr_t)fp>>6)&(FP_PLAN_BUCKETS-1);
 for(FpPlan *p=gFpPlans[bucket];p;p=p->next)if(p->program==fp && p->size==size)return p;
 if(gFpPlanCount>=2048 || size<fp->ucode_off || fp->num_const>1024 ||
    fp->const_off>size || fp->num_const>(size-fp->const_off)/sizeof(rsxProgramConst))return NULL;
 FpBinding bindings[FP_BIND_MAX];uint32_t count=0;const char *fold=NULL;
 const uint8_t *base=(const uint8_t*)fp;
 const rsxProgramConst *cs=(const rsxProgramConst*)(base+fp->const_off);
 int folded=0;
 for(uint32_t i=0;i<fp->num_const;i++) /* a folded program: its constants are read through k<j> too, so all are in its key */
  if(cs[i].index!=0xffffffffu && !cs[i].is_internal && cs[i].name_off<size && ((const char*)base+cs[i].name_off)[0]=='k')folded=1;
 for(uint32_t i=0;i<fp->num_const;i++) {
  if(cs[i].is_internal)continue;
  if(cs[i].index==0xffffffffu && !folded)continue;
  if(cs[i].name_off>=size)return NULL;
  const char *name=(const char*)base+cs[i].name_off;
  if(!memchr(name,0,size-cs[i].name_off))return NULL;
  uint32_t kind=0,row=0;
  if(name[0]=='m'&&name[1]=='['){kind=1;row=(uint32_t)atoi(name+2);}
  else if(!strncmp(name,"lights[",7)){kind=2;row=(uint32_t)atoi(name+7);}
  else if(!strcmp(name,"sheet"))kind=3;
  else if(!strcmp(name,"screen"))kind=4;
  else if(!strcmp(name,"wscreen"))kind=5;
  else if(!strcmp(name,"ringk"))kind=11; /* ring_values: ocean_ring_fast2 */
  else if(!strcmp(name,"wflip"))kind=12;
  else if(!strcmp(name,"pk0"))kind=13; /* part_values: the slim particle cases */
  else if(!strcmp(name,"pk1"))kind=14;
  else if(!strcmp(name,"pref"))kind=15;
  else if(!strcmp(name,"wcama"))kind=16; /* wcam_values: water_camera_fast */
  else if(!strncmp(name,"scrmaps[",8)){kind=6;row=(uint32_t)atoi(name+8);}
  else if(!strcmp(name,"scrxf"))kind=7;
  else if(name[0]=='m'&&name[1]=='r'&&name[2]=='['){kind=8;row=(uint32_t)atoi(name+3);} /* 1/m[row] (tools/fp_slim.py) */
  else if(name[0]=='m'&&name[1]=='f'&&name[2]=='['){kind=9;row=(uint32_t)atoi(name+3);} /* m[row]'s fog range as scale, offset */
  else {const char *prog=NULL;const int j=fold_name(name,&prog);if(j>=0){kind=10;row=(uint32_t)j;if(prog)fold=prog;}} /* tools/fp_fold.py */
  if(!kind)continue;
  if(count==FP_BIND_MAX)return NULL;
  if(cs[i].index==0xffffffffu){bindings[count++]=(FpBinding){kind,row,0,NULL};continue;} /* read only by the fold: keyed, not patched */
  if(cs[i].index>size-4)return NULL;
  const uint32_t *table=(const uint32_t*)(base+cs[i].index);uint32_t n=table[0];
  if(n>(size-cs[i].index-4)/4)return NULL;
  for(uint32_t k=0;k<n;k++)if(table[1+k]>size-fp->ucode_off || size-fp->ucode_off-table[1+k]<16)return NULL;
  bindings[count++]=(FpBinding){kind,row,n,table+1};
 }
 FpPlan *p=malloc(sizeof(*p)+count*sizeof(FpBinding));if(!p)return NULL;
 p->program=fp;p->size=size;p->code_size=size-fp->ucode_off;p->count=count;p->fold=fold;
 memcpy(p->bindings,bindings,count*sizeof(FpBinding));p->next=gFpPlans[bucket];gFpPlans[bucket]=p;gFpPlanCount++;return p;
}
static int fp_evict_one(void) {
 if(gFpEvictFrame!=gFrames){gFpEvictFrame=gFrames;gFpEvictThisFrame=0;}
 if(gFpEvictThisFrame>=32 || !gFrameLabel)return 0;
 uint32_t completed=*gFrameLabel,best=FP_VARIANTS;
 for(uint32_t i=0;i<FP_VARIANTS;i++) {
  FpVariant *v=&gFpVariants[i];
  if(!v->plan || v->last_frame==gFrames || (int32_t)(completed-v->last_frame)<0)continue;
  if(best==FP_VARIANTS || (int32_t)(v->last_frame-gFpVariants[best].last_frame)<0)best=i;
 }
 if(best==FP_VARIANTS)return 0;
 FpVariant *v=&gFpVariants[best];uint32_t *link=&gFpBuckets[v->hash&(FP_VARIANT_BUCKETS-1)];
 while(*link && *link!=best+1)link=&gFpVariants[*link-1].next;
 if(*link)*link=v->next;
 gFpCodeBytes-=v->bytes;gFpKeyBytes-=v->plan->count*16;gFpVariantCount--;
 rsxFree(v->code);free(v->key);memset(v,0,sizeof(*v));gFpCacheEvictions++;gFpEvictThisFrame++;gFpNextSlot=best;return 1;
}
static int cached_fragment(const rsxFragmentProgram *fp,uint32_t size,const RDraw *d) {
 if(!SMG_FP_CACHE || gNoCaches)return 0;
 /* the clock on one frame in eight (two reads a draw were a fifth of a hit's time) */
 const int timed=(gFrames&7u)==0;const uint64_t started=timed?smg_now_ns():0;FpPlan *plan=fp_plan(fp,size);if(!plan)return 0;
 {int picks=0;for(uint32_t i=0;i<plan->count;i++)if(plan->bindings[i].kind==6)picks=1;screen_copy_note(d,picks);}
 float values[FP_BIND_MAX][4];uint64_t hash=1469598103934665603ull;
 for(uint32_t i=0;i<plan->count;i++) {
  FpBinding *b=&plan->bindings[i];memset(values[i],0,16);
  if(b->kind==1 && b->row<d->pixel_row_count)memcpy(values[i],d->pixel_rows[b->row],16);
  else if(b->kind==2 && b->row<d->light_row_count)memcpy(values[i],d->light_rows[b->row],16);
  else if(b->kind==3) {
   const RTexture *t=d->map_count?d->maps[0].texture:NULL;
   values[i][0]=t?(float)t->width:1;values[i][1]=t?(float)t->height:1;
  }
  else if(b->kind==4){values[i][0]=1.0f/(float)W;values[i][1]=1.0f/(float)H;values[i][2]=(float)W;values[i][3]=(float)H;}
  else if(b->kind==5){values[i][0]=1.0f/(float)W;values[i][1]=1.0f/(float)H;values[i][2]=gWaterWposOff?0.0f:1.0f;values[i][3]=0.0f;}
  else if(b->kind==6)screen_copy_values((int)b->row,d,values[i]);
  else if(b->kind==7)screen_copy_values(-1,d,values[i]);
  else if((b->kind==8||b->kind==9) && b->row<d->pixel_row_count)slim_values(b->kind==9,d->pixel_rows[b->row],values[i]);
  else if(b->kind==11||b->kind==12)ring_values(b->kind==12,d,values[i]);
  else if(b->kind>=13&&b->kind<=15)part_values((int)b->kind-13,d,values[i]);
  else if(b->kind==16)wcam_values(d,values[i]);
  uint32_t words[4];memcpy(words,values[i],16);
  for(int j=0;j<4;j++){hash^=words[j];hash*=1099511628211ull;}
 }
 hash^=(uintptr_t)fp^((uint64_t)pc_fix_on(d)<<63);hash*=1099511628211ull;
 uint32_t bucket=hash&(FP_VARIANT_BUCKETS-1),keyBytes=plan->count*16;
 for(uint32_t link=gFpBuckets[bucket];link;link=gFpVariants[link-1].next) {
  FpVariant *v=&gFpVariants[link-1];
  if(v->plan==plan && v->hash==hash && (!keyBytes || !memcmp(v->key,values,keyBytes))) {
   v->last_frame=gFrames;gFpCacheHits++;gFpPatchAvoided+=plan->code_size;
   SMG_BIND_FRAGMENT(fp,v->offset);
   if(timed)gFpCacheNs+=(smg_now_ns()-started)*8u;return 1;
  }
 }
 gFpCacheMisses++;uint32_t bytes=(plan->code_size+63u)&~63u;
 if(bytes>FP_CODE_BUDGET || keyBytes>FP_KEY_BUDGET)return 0;
 while(gFpVariantCount==FP_VARIANTS || bytes>FP_CODE_BUDGET-gFpCodeBytes || keyBytes>FP_KEY_BUDGET-gFpKeyBytes)
  if(!fp_evict_one()){gFpCacheFallback++;return 0;}
 uint32_t slot=gFpNextSlot;for(uint32_t tries=0;tries<FP_VARIANTS;tries++,slot=(slot+1)%FP_VARIANTS)if(!gFpVariants[slot].plan)break;
 gFpNextSlot=(slot+1)%FP_VARIANTS;
 uint8_t *key=keyBytes?malloc(keyBytes):NULL,*code=rsxMemalign(64,bytes);uint32_t offset;
 if((keyBytes&&!key)||!code||rsxAddressToOffset(code,&offset)) {
  free(key);if(code)rsxFree(code);gFpCacheFallback++;return 0;
 }
 if(keyBytes)memcpy(key,values,keyBytes);
 if(plan->fold) { /* the folded constants: from the others, once for this variant (not part of its key) */
  float k[FOLD_KS][4];fold_eval(plan->fold,d,k);
  for(uint32_t i=0;i<plan->count;i++)if(plan->bindings[i].kind==10 && plan->bindings[i].row<FOLD_KS)memcpy(values[i],k[plan->bindings[i].row],16);
 }
 memcpy(code,(const uint8_t*)fp+fp->ucode_off,plan->code_size);
 if(pc_fix_on(d))fp_pc_fix(code,plan->code_size);
 for(uint32_t i=0;i<plan->count;i++)patch_value(code,plan->bindings[i].offsets,plan->bindings[i].count,values[i]);
 /* GPU instruction/texture fetch caches must not retain old pool contents. */
 rsxInvalidateTextureCache(ctx,GCM_INVALIDATE_TEXTURE);
 SMG_FRAGMENT_CODE_CHANGED();
 gFpVariants[slot]=(FpVariant){plan,hash,offset,gFrames,bytes,gFpBuckets[bucket],key,code};gFpBuckets[bucket]=slot+1;
 gFpVariantCount++;gFpCodeBytes+=bytes;gFpKeyBytes+=keyBytes;gFpCacheUploads+=bytes;
 SMG_BIND_FRAGMENT(fp,offset);
 if(timed)gFpCacheNs+=(smg_now_ns()-started)*8u;return 1;
}
static void fp_cache_stats(void) {
 smg_log("[fp-cache] %u hits %u misses %u fallback %u evictions; %u variants %u KB code %u KB keys; %llu KB copy/patch avoided, %u KB uploaded, %.2f ms cache CPU\n",
 gFpCacheHits,gFpCacheMisses,gFpCacheFallback,gFpCacheEvictions,gFpVariantCount,gFpCodeBytes>>10,gFpKeyBytes>>10,
 (unsigned long long)(gFpPatchAvoided>>10),gFpCacheUploads>>10,(double)gFpCacheNs/1e6);
 smg_log("[fp-fold] %u folded-constant evaluations, %u faults\n",gFoldEvals,gFoldErrors);gFoldEvals=gFoldErrors=0;
 gFpCacheHits=gFpCacheMisses=gFpCacheFallback=gFpCacheEvictions=gFpCacheUploads=0;gFpPatchAvoided=gFpCacheNs=0;
}
#endif
