from pathlib import Path
import runpy,subprocess,tempfile
r=Path.home()/'smg-ps3/nebula-ps3';ns=runpy.run_path(str(r/'tools/check_water_fps.py'));code=ns['code']
code=code.replace('void sh_bind(const ShRows*r){}',r"""
static const ShRows *shaderRows;static unsigned bindCalls,programCalls;
void sh_bind(const ShRows*r){assert(r->rows==(const float(*)[4])gRows&&r->matrix_base==0&&r->world_base==0&&r->light_base==48&&!r->sample);shaderRows=r;bindCalls++;}
""")
code=code.replace('int sh_has_vertex(uint64_t id){return 0;}','int sh_has_vertex(uint64_t id){return id==0x11223344;}')
code=code.replace('int sh_vertex(uint64_t a,const ShIn*b,const float(*c)[4],RVarying*d){return 0;}',r"""
int sh_vertex(uint64_t a,const ShIn*b,const float(*c)[4],RVarying*d){
 assert(shaderRows&&a==0x11223344);float eye[3];const float(*m)[4]=shaderRows->rows+shaderRows->matrix_base;
 for(unsigned r=0;r<3;r++)eye[r]=m[r][0]*b->pos[0]+m[r][1]*b->pos[1]+m[r][2]*b->pos[2]+m[r][3];
 for(unsigned r=0;r<4;r++)d->pos[r]=shaderRows->projection[r][0]*eye[0]+shaderRows->projection[r][1]*eye[1]+shaderRows->projection[r][2]*eye[2]+shaderRows->projection[r][3];
 memcpy(d->color,b->color0,16);programCalls++;return 1;
}
""")
old='static void draw(const RDraw*d){verify_gpu(d->gpu);assert(d->gpu->rows[7][0]==1);assert(d->gpu->rows[6][0]==.2f);drawCalls++;}'
assert old in code
code=code.replace(old,r"""static void draw(const RDraw*d){
 if(d->gpu){verify_gpu(d->gpu);assert(d->gpu->rows[7][0]==1&&d->gpu->rows[6][0]==.2f);}
 else{assert(d->vertex_count==3);if(d->source_vertex==0x11223344)assert(shaderRows&&bindCalls);}
 drawCalls++;
}""")
needle=' puts("Actual core: 256';at=code.index(needle)
extra=r"""
 assert(bindCalls==0&&programCalls==0); // GPU mesh path never binds CPU rows
 memset(rows,0,sizeof(rows));rows[0][0]=rows[1][1]=rows[2][2]=1;matrices=1;
 pipeline.desc.vertex=0x11223344;pipeline.desc.pixel=0x55667788;gGpuOff=1;
 draw_item(&l,&item);assert(bindCalls==1&&programCalls==128&&drawCalls==257);
 float ringData[32]={0,0,-20,1,0,-20,0,1,-20};l.ring_vertices=ringData;
 item.flags=NEBULA_ITEM_RING;item.mesh=12;item.ring_count=item.count=3;item.ring_at=0;
 draw_item(&l,&item);assert(bindCalls==2&&programCalls==131&&drawCalls==258);
 pipeline.desc.vertex=pipeline.desc.pixel=NEBULA_PROGRAM_SITE|(uint64_t)NEBULA_SHADER_FLAT_COLOR<<1;
 draw_item(&l,&item);assert(bindCalls==2&&programCalls==131&&drawCalls==259);
 free(gVerts);free(gShaded);free(gClipped);
 puts("Lazy shader binding:256 GPU draws skip binding; CPU mesh/ring bind correct rows once; written ring skips binding");
"""
code=code[:at]+extra+code[at:]
with tempfile.TemporaryDirectory(prefix='smg-lazy-bind-') as tmp:
 p=Path(tmp);(p/'test.c').write_text(code)
 subprocess.run(['clang','-O2','-ffp-contract=off','-fsanitize=address,undefined','-fno-omit-frame-pointer','-ffunction-sections','-fdata-sections','-Wl,--gc-sections','-I'+str(r/'host'),'-I'+str(r.parent/'ref/nebula/native/include'),str(p/'test.c'),'-lm','-o',str(p/'test')],check=True)
 subprocess.run([str(p/'test')],check=True)
