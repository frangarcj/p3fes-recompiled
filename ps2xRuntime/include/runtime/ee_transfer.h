#pragma once

// This exception is the EE equivalent of a longjmp to the dispatcher. It is not an error. It ends either at
// EeScheduler::run() or, when the guest has a host stack of its own, where the guest waits (ee_fibers.h).
struct EeDispatcherTransfer final
{
};
