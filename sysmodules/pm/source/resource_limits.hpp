#pragma once

#include <switch.h>

namespace pm {

enum class ProcessGroup : u16 { System, Application, Applet };

Result InitializeResourceLimits();
Handle ResourceLimitFor(ProcessGroup group);
Result ReadAppletLimits(bool peak, PmResourceLimitValues &out);
Result BoostSystemMemory(u64 bytes);
Result BoostApplicationThreads();
Result BoostSystemThreads();

}
