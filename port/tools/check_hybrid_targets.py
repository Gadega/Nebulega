from pathlib import Path
import struct
r=Path.home()/'smg-ps3/nebula-ps3'
def entries(name):
    blob=(r/'programs'/name).read_bytes();count=struct.unpack_from('>I',blob,8)[0]
    result={}
    for i in range(count):
        pid,off,size,layout=struct.unpack_from('>QII24s',blob,16+40*i)
        result[pid]={(layout[k],layout[k+1]) for k in range(0,24,2) if layout[k]!=255}
    return result
v=entries('vprograms.bin');p=entries('programs.bin')
for vertex,pixel in [('ab86a46e5ce8c20f','5c4b41add1357d0e'),('ab86a46e5ce8c20f','d69ce112a4726eed'),('0b137007ebeafad0','512307aa769e6563')]:
    vi,pi=int(vertex,16),int(pixel,16)
    assert vi in v and pi in p,(vertex,pixel,'missing packed shader')
    assert p[pi].issubset(v[vi]),(vertex,pixel,'varying mismatch')
    print(f'Honeyhive v{vertex}/p{pixel}: present and layout-compatible')
