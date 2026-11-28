from pathlib import Path
r=Path.home()/'smg-ps3/nebula-ps3'
src=(r/'tools/check_cpu_shaders.py').read_text()
import re
ids=re.findall(r'case (0x[0-9a-f]+ull):',(r/'host/hybrid_shaders.h').read_text())
assert len(ids)>5
src=src.replace("ids=re.findall(r'\\{(0x[0-9a-f]+ull),',src)","ids="+repr(ids))
src=src.replace('fixture<16','fixture<256')
needle='            unsigned before=lookups;'
assert src.count(needle)==1
src=src.replace(needle,r'''
            const unsigned dm=input.draw_matrix;
            const float (*m)[4]=rows+dm*6;
            const float pos[3]={input.pos[0],input.pos[1],input.pos[2]};
            const float nrm[3]={input.nrm[0],input.nrm[1],input.nrm[2]};
            for(unsigned k=0;k<3;++k) {
                input.pos[k]=m[k][0]*pos[0]+m[k][1]*pos[1]+m[k][2]*pos[2]+m[k][3];
                input.nrm[k]=m[k+3][0]*nrm[0]+m[k+3][1]*nrm[1]+m[k+3][2]*nrm[2];
            }
            input.draw_matrix=0;
            float saved[6][4]; std::memcpy(saved,rows,sizeof(saved));
            std::memset(rows,0,sizeof(saved));
            for(unsigned k=0;k<3;++k) rows[k][k]=rows[k+3][k]=1;
            unsigned before=lookups;''')
needle='            // lit_light is a legacy scalar'
assert src.count(needle)==1
src=src.replace(needle,'            std::memcpy(rows,saved,sizeof(saved));\n'+needle)
exec(compile(src,'hybrid_shader_equivalence','exec'))
