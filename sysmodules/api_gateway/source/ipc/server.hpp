#pragma once

namespace agw::ipc {

// Start registers agw:ctl and launches a fixed dispatcher thread. Stop tells
// it to close its live sessions and joins the thread. No vendor service changes.
bool Start();
bool Failed();
void Stop();

}
