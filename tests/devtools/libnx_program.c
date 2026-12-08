#include <switch.h>
#include <kumo/sqlite.h>

unsigned int __nx_applet_type = AppletType_None;
unsigned long __nx_heap_size = 2 * 1024 * 1024;

void __appInit(void) {}
void __appExit(void) {}

static int value = 32;
static int *volatile data_pointer = &value;

#ifdef DEVTOOLS_PROJECT_TEST
#include "project/math.h"
#else
static int add_ten(int input)
{
    return input + 10;
}
#endif

static int (*volatile function_pointer)(int) = add_ten;

int main(void)
{
    static const char pass[] = "[kumo-libnx] PASS\n";
    static const char fail[] = "[kumo-libnx] FAIL\n";
    static const char crc_input[] = "123456789";

    if (data_pointer == &value && function_pointer == add_ten &&
        function_pointer(*data_pointer) == 42 && sqliteGetVersion(0) != 0 &&
        crc32Calculate(crc_input, sizeof(crc_input) - 1) == 0xcbf43926u &&
        crc32cCalculate(crc_input, sizeof(crc_input) - 1) == 0xe3069283u) {
        svcOutputDebugString(pass, sizeof(pass) - 1);
        return 0;
    }

    svcOutputDebugString(fail, sizeof(fail) - 1);
    return 1;
}
