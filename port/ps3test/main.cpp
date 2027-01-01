// Toolchain probe: clang-compiled C++ linked by PSL1GHT's ppu-g++ (GCC 7.2).
#include <cstdio>
#include <cstring>
#include <vector>
#include <sys/process.h>
#include <sys/thread.h>
#include <sys/memory.h>

SYS_PROCESS_PARAM(1001, 0x100000);

struct Base { virtual ~Base() {} virtual int f(int x) const { return x + 1; } };
struct Derived : Base { int f(int x) const override { return x * 3; } };
static Derived gDerived;          // a static constructor
static int dynamicInit() { volatile int v = 7; return v * 6; }  // not foldable: needs the startup constructor list
static int gInit = dynamicInit();

static void threadMain(void* arg) {
    *static_cast<int*>(arg) = 42;
    sysThreadExit(0);
}

int main() {
    std::vector<int> v{1, 2, 3};
    const Base* b = &gDerived;
    sys_mem_addr_t mem = 0;
    int alloc = sysMemoryAllocate(1 << 20, SYS_MEMORY_PAGE_SIZE_1M, &mem);
    int out = 0;
    sys_ppu_thread_t t;
    sysThreadCreate(&t, threadMain, &out, 1000, 64 * 1024, THREAD_JOINABLE, (char*)"probe");
    u64 ret;
    sysThreadJoin(t, &ret);
    long double ld = 1.5L;
    std::printf("probe: vector %zu, virtual %d, ctor %d (42 = constructors ran), thread %d, mem %d at 0x%llx, sizeof(void*) %zu, long double %zu %.1f\n",
                v.size(), b->f(5), gInit, out, alloc, (unsigned long long)mem, sizeof(void*), sizeof(ld), (double)ld);
    FILE* f = std::fopen("/dev_hdd0/tmp/smg_probe.txt", "w");
    if (f) { std::fprintf(f, "probe ok: virtual %d thread %d ctor %d mem 0x%llx\n", b->f(5), out, gInit, (unsigned long long)mem); std::fclose(f); }
    return 0;
}
