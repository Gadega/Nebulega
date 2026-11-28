/* Consecutive compatible pretransformed triangles, in original order. */
#ifndef SMG_DRAW_BATCH_H
#define SMG_DRAW_BATCH_H
enum { DRAW_BATCH_PIXEL_ROWS=128,DRAW_BATCH_LIGHT_ROWS=33 };
typedef struct DrawBatchKey {
 RDraw draw;float pixel[DRAW_BATCH_PIXEL_ROWS][4],lights[DRAW_BATCH_LIGHT_ROWS][4];
 uint32_t dimensions[8][2],width,height;int debug;
} DrawBatchKey;
static int draw_batch_eligible(const RDraw *d) {
 return !d->gpu&&!d->indices&&d->vertices&&d->vertex_count&&d->vertex_count%3==0&&d->map_count<=8&&
  d->pixel_row_count<=DRAW_BATCH_PIXEL_ROWS&&d->light_row_count<=DRAW_BATCH_LIGHT_ROWS&&
  (!d->pixel_row_count||d->pixel_rows)&&(!d->light_row_count||d->light_rows);
}
static void draw_batch_key(DrawBatchKey *key,const RDraw *d,uint32_t width,uint32_t height,int debug) {
 key->draw=*d;key->width=width;key->height=height;key->debug=debug;
 if(d->pixel_row_count)memcpy(key->pixel,d->pixel_rows,d->pixel_row_count*16);
 if(d->light_row_count)memcpy(key->lights,d->light_rows,d->light_row_count*16);
 for(unsigned k=0;k<d->map_count;k++) {
  key->dimensions[k][0]=d->maps[k].texture?d->maps[k].texture->width:0;
  key->dimensions[k][1]=d->maps[k].texture?d->maps[k].texture->height:0;
 }
}
static int draw_batch_matches(const DrawBatchKey *key,const RDraw *d,uint32_t width,uint32_t height,int debug) {
 const RDraw *a=&key->draw;
 if(!draw_batch_eligible(d)||key->width!=width||key->height!=height||key->debug!=debug||
  a->pixel_program!=d->pixel_program||a->site_pixel!=d->site_pixel||a->map_count!=d->map_count||
  a->pixel_row_count!=d->pixel_row_count||a->light_row_count!=d->light_row_count||
  memcmp(&a->blend,&d->blend,sizeof(a->blend))||a->depth_test!=d->depth_test||a->depth_func!=d->depth_func||
  a->depth_write!=d->depth_write||a->cull!=d->cull||a->depth_near!=d->depth_near||a->depth_far!=d->depth_far||a->stencil_test!=d->stencil_test||a->stencil_op!=d->stencil_op||
  memcmp(a->scissor,d->scissor,sizeof(a->scissor))||memcmp(a->maps,d->maps,d->map_count*sizeof(RMap)))return 0;
 if(d->pixel_row_count&&memcmp(key->pixel,d->pixel_rows,d->pixel_row_count*16))return 0;
 if(d->light_row_count&&memcmp(key->lights,d->light_rows,d->light_row_count*16))return 0;
 for(unsigned k=0;k<d->map_count;k++)if(key->dimensions[k][0]!=(d->maps[k].texture?d->maps[k].texture->width:0)||
  key->dimensions[k][1]!=(d->maps[k].texture?d->maps[k].texture->height:0))return 0;
 return 1;
}
#endif
