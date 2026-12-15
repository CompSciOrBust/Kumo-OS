#pragma once

#include <switch.h>

namespace pm {

Result InitializeProcesses();
Result Launch(const NcmProgramLocation &location, u32 flags, u64 &pid);
Result Start(u64 pid);
Result Terminate(u64 id, bool by_program);
Result GetProcessId(u64 program_id, u64 &pid);
Result GetProgramId(u64 pid, u64 &program_id);
Result GetApplicationProcessId(u64 &pid);
Result GetExceptionProcesses(void *buffer, size_t bytes, u32 &count);
Result HookProgram(u64 program, Handle &event);
Result HookApplication(Handle &event);
void ClearHooks(u32 mask);
Result NotifyBootFinished();
Handle GetBootFinishedEvent();
Handle GetProcessEvent();
PmProcessEventInfo TakeProcessEvent();

}
