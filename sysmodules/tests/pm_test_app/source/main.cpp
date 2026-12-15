#include <switch.h>
#include <cstring>

extern "C" {
u32 __nx_applet_type = AppletType_None;

void __libnx_initheap() {
    alignas(16) static char heap[64 * 1024];
    extern char *fake_heap_start, *fake_heap_end;
    fake_heap_start = heap;
    fake_heap_end = heap + sizeof(heap);
}

void __appInit() {}
void __appExit() {}
void __libnx_exit(int) { svcExitProcess(); }
}

int main(int argc, char **argv) {
    if (argc > 1 && std::strcmp(argv[1], "crash") == 0)
        svcBreak(BreakReason_Panic, 0, 0);
    for (;;)
        svcSleepThread(1'000'000'000);
}
