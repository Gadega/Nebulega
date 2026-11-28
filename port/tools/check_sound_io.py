from pathlib import Path
import subprocess,tempfile
r=Path.home()/'smg-ps3/nebula-ps3'
old=subprocess.check_output(['git','show','HEAD:host/host.c'],cwd=r,text=True)
new=(r/'host/host.c').read_text()
def extract(s):
    start=s.index('static int plat_sound_read(')
    end=s.index('\n}\n',start)+3
    return s[start:end]
code=r'''
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <unistd.h>
typedef int32_t s32; typedef uint64_t u64;
#define SYS_O_RDONLY 0
static pthread_mutex_t gSoundLock=PTHREAD_MUTEX_INITIALIZER;
static s32 gSoundFile=-1; static const char* gPakPath="test";
static atomic_uint_fast64_t cursor;
static atomic_uint opens, errors;
static uint8_t filebytes[1024];
static int sysLwMutexLock(pthread_mutex_t* m,uint64_t t) { return pthread_mutex_lock(m); }
static int sysLwMutexUnlock(pthread_mutex_t* m) { return pthread_mutex_unlock(m); }
static int sysLv2FsOpen(const char* p,int flags,s32* fd,int x,void* a,int b) { atomic_fetch_add(&opens,1);*fd=3;return 0; }
static int sysLv2FsLSeek64(s32 fd,uint64_t at,int from,u64* pos) {
    atomic_store(&cursor,at);*pos=at;
    usleep(20); /* let the other reader seek before this reader reaches read */
    return 0;
}
static int sysLv2FsRead(s32 fd,void* dst,size_t size,u64* got) {
    uint64_t at=atomic_fetch_add(&cursor,size);
    if(at+size>sizeof(filebytes)) return -1;
    memcpy(dst,filebytes+at,size);*got=size;return 0;
}
OLD_FUNCTION
NEW_FUNCTION
static int (*reader)(uint64_t,void*,size_t);
static void* worker(void* arg) {
    uint64_t offset=(uintptr_t)arg;
    for(unsigned i=0;i<2000;++i) {
        uint8_t data[32];
        if(!reader(offset,data,sizeof(data)) || memcmp(data,filebytes+offset,sizeof(data))) atomic_fetch_add(&errors,1);
    }
    return 0;
}
static unsigned stress(int fixed) {
    pthread_t a,b;
    atomic_store(&errors,0);atomic_store(&opens,0);gSoundFile=-1;
    reader=fixed?plat_sound_read:old_plat_sound_read;
    pthread_create(&a,0,worker,(void*)(uintptr_t)0);
    pthread_create(&b,0,worker,(void*)(uintptr_t)512);
    pthread_join(a,0);pthread_join(b,0);
    printf("%s: %u corrupted/failed reads out of 4000; %u opens\n",fixed?"locked":"old",atomic_load(&errors),atomic_load(&opens));
    if(fixed && atomic_load(&opens)!=1) exit(2);
    return atomic_load(&errors);
}
int main() {
    for(unsigned i=0;i<sizeof(filebytes);++i) filebytes[i]=(uint8_t)(i/256+1);
    unsigned before=stress(0),after=stress(1);
    return before>0 && after==0 ? 0:1;
}
'''.replace('OLD_FUNCTION',extract(old).replace('plat_sound_read','old_plat_sound_read')).replace('NEW_FUNCTION',extract(new))
stream=(r.parent/'ref/nebula/native/petari/src/Game/Sound/StreamPlayer.cpp').read_text()
start=stream.index('    bool validStreamHeader('); end=stream.index('\n    }',start)+6
helper=stream[start:end]
validation='''
#include <cstdint>
#include <cstdio>
struct StreamPlayer {
    struct Header { uint32_t tag,channels,rate,samples,loop,loop_start,loop_end,volume; };
    static const unsigned cTag=0x4e535452,cChannels=6;
};
'''+helper+'''
int main() {
    StreamPlayer::Header good={0x4e535452,2,32000,10000,1,100,9000,127};
    if(!validStreamHeader(good)) return 1;
    for(unsigned channel=1;channel<=6;++channel) { auto h=good;h.channels=channel;if(!validStreamHeader(h))return 2; }
    for(unsigned i=0;i<8;++i) {
        auto h=good;
        switch(i) {
        case 0:h.tag=0;break;case 1:h.channels=0;break;case 2:h.channels=7;break;
        case 3:h.channels=0xffffffff;break;case 4:h.rate=0;break;case 5:h.samples=0;break;
        case 6:h.loop_end=10001;break;case 7:h.loop_start=h.loop_end;break;
        }
        if(validStreamHeader(h)) return 3;
    }
    good.loop=0;good.loop_start=good.loop_end=10000;
    if(!validStreamHeader(good)) return 4;
    puts("Stream header checks: valid channel range and non-looping case accepted; corrupt tag/count/rate/sample/loop bounds rejected");
}
'''
with tempfile.TemporaryDirectory(prefix='smg-io-check-') as folder:
    d=Path(folder);(d/'io.c').write_text(code);(d/'header.cpp').write_text(validation)
    for compiler,source,args in [('clang','io.c',['-std=c11','-D_DEFAULT_SOURCE','-pthread']),('clang++','header.cpp',['-std=c++17'])]:
        exe=d/(source+'.test')
        subprocess.run([compiler,'-O2',*args,str(d/source),'-o',str(exe)],check=True)
        subprocess.run([str(exe)],check=True)
