#ifndef PH_CPUCURRENT_H
#define PH_CPUCURRENT_H

// Tracks which thread each processor is running, from kernel context switch events (ETW).
// Needs administrator rights; without them the start fails and nothing is tracked.

BOOLEAN PhStartCpuCurrentThreads(
    _In_ ULONG NumberOfProcessors
    );

VOID PhStopCpuCurrentThreads(
    VOID
    );

// The thread Processor switched to in the latest event received (events arrive in batches,
// up to about a second late). 0 is the idle thread; ULONG_MAX means not known yet.
ULONG PhGetCpuCurrentThreadId(
    _In_ ULONG Processor
    );

// The latest non-idle thread Processor ran since the previous call (which this one starts
// over), or ULONG_MAX if it ran none.
ULONG PhGetCpuRecentThreadId(
    _In_ ULONG Processor
    );

#endif
