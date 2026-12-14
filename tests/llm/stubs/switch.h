#pragma once
#include "../../vm/stubs/switch.h"

inline constexpr unsigned Module_Kernel = 1;
inline constexpr unsigned KernelError_TimedOut = 117;
#define MAKERESULT(module, description) ((module) | ((description) << 9))
#define R_SUCCEEDED(value) (!R_FAILED(value))

Result eventWait(Event *event, u64 timeout);
void eventClose(Event *event);
