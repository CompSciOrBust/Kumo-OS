#include <switch.h>

// Minimal libnx startup for this system module. HTTP handlers live in main.cpp.
extern "C" {
u32 __nx_applet_type = AppletType_None;

void __libnx_initheap() {
    alignas(0x1000) static char heap[1024 * 1024];
    extern char *fake_heap_start;
    extern char *fake_heap_end;
    fake_heap_start = heap;
    fake_heap_end = heap + sizeof(heap);
}

void __appInit() {
    SecmonArgs config{{0xC3000002, 65011}};
    svcCallSecureMonitor(&config);
    if (config.X[0] != 0 || config.X[1] == 0)
        svcExitProcess();
    hosversionSet(BIT(31) | static_cast<u32>(config.X[1] >> 8));
    if (R_FAILED(smInitialize()))
        svcExitProcess();
}

void __appExit() { smExit(); }
void __libnx_exit(int) { svcExitProcess(); }
}
