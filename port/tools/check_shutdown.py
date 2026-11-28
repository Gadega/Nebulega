from pathlib import Path
import subprocess,tempfile,re
r=Path.home()/'smg-ps3/nebula-ps3'
def function(file,name):
    s=(r/file).read_text()
    start=re.search(r'^(?:static )?(?:void|int) '+name+r'\([^\n]*\) \{',s,re.M).start()
    return s[start:s.index('\n}\n',start)+3]
worker=function('host/host.c','render_thread_main')
stop=function('host/host.c','render_thread_stop')
gpu=function('host/render_rsx.c','render_rsx_shutdown')
audio=function('host/audio.c','audio_shutdown')
threads=r'''
#include <pthread.h>
#include <stdint.h>
#include <time.h>
#include <unistd.h>
#include <assert.h>
#include <stdio.h>
typedef struct { unsigned released; } NebulaFrameList;
static pthread_mutex_t gMailLock=PTHREAD_MUTEX_INITIALIZER,gRenderLock=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gMailCond=PTHREAD_COND_INITIALIZER;
static NebulaFrameList* volatile gMail;
static int gRenderThreaded=1,gLockHolder;
static unsigned gRenderStop,gRenderStopped;
static volatile unsigned drawing,done;
static unsigned drawUs;
#define RSTATE(x) ((void)0)
#define sysMutexUnlock(m) pthread_mutex_unlock(&(m))
#define sysCondSignal(c) pthread_cond_signal(&(c))
#define sysCondWait(c,t) pthread_cond_wait(&(c),&gMailLock)
static uint64_t sysGetSystemTime(void) { struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec*1000000ull+t.tv_nsec/1000; }
static int sysMutexLockImpl(pthread_mutex_t* m,uint64_t timeout) {
    if(!timeout)return pthread_mutex_lock(m);
    struct timespec t;clock_gettime(CLOCK_REALTIME,&t);
    t.tv_nsec+=timeout*1000;t.tv_sec+=t.tv_nsec/1000000000;t.tv_nsec%=1000000000;
    return pthread_mutex_timedlock(m,&t);
}
#define sysMutexLock(m,t) sysMutexLockImpl(&(m),t)
static void sysUsleep(unsigned us) { usleep(us); }
static void sysThreadExit(int code) { pthread_exit(0); }
static void render_rsx_wait_flip(void) { usleep(1000); }
static void render_submit(void* u,NebulaFrameList* l) { drawing=1;usleep(drawUs);l->released=1;done=1; }
WORKER
STOP
static void* launch(void* unused) { render_thread_main(0);return 0; }
int main() {
    for(unsigned scenario=0;scenario<4;++scenario) {
        pthread_t t;NebulaFrameList list={0};
        gRenderStop=gRenderStopped=drawing=done=0;
        gMail=scenario?&list:0;drawUs=scenario==3?700000:50000;
        pthread_create(&t,0,launch,0);
        if(scenario>=2) while(!drawing)usleep(100);
        uint64_t start=sysGetSystemTime();int stopped=render_thread_stop();uint64_t duration=sysGetSystemTime()-start;
        assert(stopped==(scenario!=3));assert(duration<650000);
        if(stopped)assert(gRenderStopped);
        pthread_join(t,0);
        if(scenario)assert(list.released);
        printf("Render shutdown scenario %u: %s in %llu us\n",scenario,stopped?"stopped":"timed out",(unsigned long long)duration);
    }
}
'''.replace('WORKER',worker).replace('STOP',stop)
drain=r'''
#include <stdint.h>
#include <stddef.h>
#include <assert.h>
#include <stdio.h>
static uint64_t now;
static uint64_t sysGetSystemTime(void) { return now; }
static uint64_t us_now(void) { return now; }
static void usleep(unsigned us) { now+=us; }
static unsigned label=10,gFrames=10;
static volatile unsigned* gFrameLabel=&label;
static void* ctx=(void*)1;
static unsigned flushes,portCloses,signals;
static void flush_cpu_batch(void){}
static void rsxFlushBuffer(void* p) { ++flushes; }
static int gPortOpen=1,gRunning=1,gSpuReady=1,gSpuThread,gPort;
static unsigned gClockRate=400,gOutputStopped=1;
static void audioPortStop(int p) {}
static void audioPortClose(int p) { ++portCloses; }
static void audioQuit(void) {}
static void sysSpuThreadWriteSignal(int t,int p,int v) { ++signals; }
GPU
AUDIO
int main() {
    assert(render_rsx_shutdown()==1 && now==0 && flushes==1);
    label=9;assert(render_rsx_shutdown()==0 && now==500000);
    ctx=0;assert(render_rsx_shutdown()==1);
    assert(audio_shutdown()==1 && portCloses==1 && signals==1 && !gRunning);
    gPortOpen=gRunning=1;gOutputStopped=0;now=0;
    assert(audio_shutdown()==0 && now==500000 && portCloses==1);
    puts("GPU/audio shutdown: completion and 500 ms timeout cases passed; active audio buffer never closed");
}
'''.replace('\nGPU\n','\n'+gpu+'\n').replace('\nAUDIO\n','\n'+audio+'\n')
with tempfile.TemporaryDirectory(prefix='smg-shutdown-check-') as folder:
    d=Path(folder)
    for name,source in [('threads',threads),('drain',drain)]:
        p=d/(name+'.c');p.write_text(source)
        exe=d/name
        subprocess.run(['clang','-O2','-D_DEFAULT_SOURCE','-D__PPU__','-pthread',str(p),'-o',str(exe)],check=True)
        subprocess.run([str(exe)],check=True)
