/*
 * Which thread each processor is running, from kernel context switch events.
 *
 * Windows has no query for the thread a processor is running. A private kernel trace session
 * (system logger mode, Windows 8 and later) delivers every context switch with its processor
 * number; the last switch seen on a processor names the thread it is running.
 */

#include <phapp.h>
#include <evntcons.h>
#include <cpucurrent.h>

#define PH_CPU_SWITCH_LOGGER_NAME L"SiCpuSwitchSession"
#define PH_CSWITCH_OPCODE 36

// {9d2a7927-a1e5-4c44-966b-6907aa5f75ae}
static CONST GUID PhpCpuSwitchSessionGuid = { 0x9d2a7927, 0xa1e5, 0x4c44, { 0x96, 0x6b, 0x69, 0x07, 0xaa, 0x5f, 0x75, 0xae } };
// ThreadGuid: the kernel's thread events, CSwitch among them.
static CONST GUID PhpThreadGuid = { 0x3d6fa8d1, 0xfe05, 0x11d0, { 0x9d, 0xda, 0x00, 0xc0, 0x4f, 0xd7, 0xba, 0x7c } };

static UCHAR PhpCpuSwitchPropertiesBuffer[sizeof(EVENT_TRACE_PROPERTIES) + sizeof(PH_CPU_SWITCH_LOGGER_NAME)];
static TRACEHANDLE PhpCpuSwitchSessionHandle = 0;
static HANDLE PhpCpuSwitchThreadHandle = NULL;
static volatile BOOLEAN PhpCpuSwitchExiting = FALSE;
static volatile ULONG* PhpCpuCurrentThreadIds = NULL;
static volatile LONG* PhpCpuRecentThreadIds = NULL; // latest non-idle thread since the last read
static ULONG PhpCpuCount = 0;

static PEVENT_TRACE_PROPERTIES PhpInitializeCpuSwitchProperties(
    VOID
    )
{
    PEVENT_TRACE_PROPERTIES properties = (PEVENT_TRACE_PROPERTIES)PhpCpuSwitchPropertiesBuffer;

    memset(PhpCpuSwitchPropertiesBuffer, 0, sizeof(PhpCpuSwitchPropertiesBuffer));
    properties->Wnode.BufferSize = sizeof(PhpCpuSwitchPropertiesBuffer);
    properties->Wnode.Guid = PhpCpuSwitchSessionGuid;
    properties->Wnode.ClientContext = 1; // QPC timestamps
    properties->Wnode.Flags = WNODE_FLAG_TRACED_GUID;
    properties->BufferSize = 64; // KB
    properties->LogFileMode = EVENT_TRACE_REAL_TIME_MODE | EVENT_TRACE_SYSTEM_LOGGER_MODE;
    properties->FlushTimer = 1; // seconds
    properties->EnableFlags = EVENT_TRACE_FLAG_CSWITCH | EVENT_TRACE_FLAG_NO_SYSCONFIG;
    properties->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);

    return properties;
}

static VOID WINAPI PhpCpuSwitchEventCallback(
    _In_ PEVENT_RECORD EventRecord
    )
{
    USHORT processor;

    if (EventRecord->EventHeader.EventDescriptor.Opcode != PH_CSWITCH_OPCODE ||
        !IsEqualGUID(&EventRecord->EventHeader.ProviderId, &PhpThreadGuid) ||
        EventRecord->UserDataLength < sizeof(ULONG))
    {
        return;
    }

    processor = EventRecord->BufferContext.ProcessorIndex;

    // The event data starts with NewThreadId, OldThreadId.
    if (processor < PhpCpuCount && EventRecord->UserDataLength >= sizeof(ULONG) * 2)
    {
        ULONG newThreadId = ((PULONG)EventRecord->UserData)[0];
        ULONG oldThreadId = ((PULONG)EventRecord->UserData)[1];

        PhpCpuCurrentThreadIds[processor] = newThreadId;

        // The latest non-idle thread: the one switched to, or the one that left for idle.
        if (newThreadId)
            PhpCpuRecentThreadIds[processor] = newThreadId;
        else if (oldThreadId)
            PhpCpuRecentThreadIds[processor] = oldThreadId;
    }
}

static ULONG WINAPI PhpCpuSwitchBufferCallback(
    _In_ PEVENT_TRACE_LOGFILE Buffer
    )
{
    return !PhpCpuSwitchExiting;
}

_Function_class_(USER_THREAD_START_ROUTINE)
static NTSTATUS PhpCpuSwitchThreadStart(
    _In_ PVOID Parameter
    )
{
    EVENT_TRACE_LOGFILE logFile;
    TRACEHANDLE traceHandle;

    PhSetThreadName(NtCurrentThread(), L"CpuSwitchMonitorThread");

    memset(&logFile, 0, sizeof(EVENT_TRACE_LOGFILE));
    logFile.LoggerName = PH_CPU_SWITCH_LOGGER_NAME;
    logFile.ProcessTraceMode = PROCESS_TRACE_MODE_REAL_TIME | PROCESS_TRACE_MODE_EVENT_RECORD;
    logFile.BufferCallback = PhpCpuSwitchBufferCallback;
    logFile.EventRecordCallback = PhpCpuSwitchEventCallback;

    traceHandle = OpenTrace(&logFile);

    if (traceHandle != INVALID_PROCESSTRACE_HANDLE)
    {
        // Returns when the session stops.
        ProcessTrace(&traceHandle, 1, NULL, NULL);
        CloseTrace(traceHandle);
    }

    return STATUS_SUCCESS;
}

BOOLEAN PhStartCpuCurrentThreads(
    _In_ ULONG NumberOfProcessors
    )
{
    TRACEHANDLE sessionHandle = 0;
    ULONG status;

    if (PhpCpuSwitchThreadHandle || WindowsVersion < WINDOWS_8)
        return FALSE;

    status = StartTrace(&sessionHandle, PH_CPU_SWITCH_LOGGER_NAME, PhpInitializeCpuSwitchProperties());

    if (status == ERROR_ALREADY_EXISTS)
    {
        // Left over from an earlier run that did not stop it.
        ControlTrace(0, PH_CPU_SWITCH_LOGGER_NAME, PhpInitializeCpuSwitchProperties(), EVENT_TRACE_CONTROL_STOP);
        status = StartTrace(&sessionHandle, PH_CPU_SWITCH_LOGGER_NAME, PhpInitializeCpuSwitchProperties());
    }

    if (status != ERROR_SUCCESS)
        return FALSE;

    PhpCpuCount = NumberOfProcessors;
    PhpCpuCurrentThreadIds = PhAllocate(sizeof(ULONG) * NumberOfProcessors);
    memset((PVOID)PhpCpuCurrentThreadIds, 0xff, sizeof(ULONG) * NumberOfProcessors); // ULONG_MAX: not known yet
    PhpCpuRecentThreadIds = PhAllocate(sizeof(LONG) * NumberOfProcessors);
    memset((PVOID)PhpCpuRecentThreadIds, 0xff, sizeof(LONG) * NumberOfProcessors);
    PhpCpuSwitchSessionHandle = sessionHandle;
    PhpCpuSwitchExiting = FALSE;

    if (!NT_SUCCESS(PhCreateThreadEx(&PhpCpuSwitchThreadHandle, PhpCpuSwitchThreadStart, NULL)))
    {
        ControlTrace(sessionHandle, NULL, PhpInitializeCpuSwitchProperties(), EVENT_TRACE_CONTROL_STOP);
        PhpCpuSwitchSessionHandle = 0;
        PhFree((PVOID)PhpCpuCurrentThreadIds);
        PhpCpuCurrentThreadIds = NULL;
        PhFree((PVOID)PhpCpuRecentThreadIds);
        PhpCpuRecentThreadIds = NULL;
        PhpCpuCount = 0;
        return FALSE;
    }

    return TRUE;
}

VOID PhStopCpuCurrentThreads(
    VOID
    )
{
    LARGE_INTEGER timeout;

    if (!PhpCpuSwitchThreadHandle)
        return;

    PhpCpuSwitchExiting = TRUE;
    ControlTrace(PhpCpuSwitchSessionHandle, NULL, PhpInitializeCpuSwitchProperties(), EVENT_TRACE_CONTROL_STOP);
    PhpCpuSwitchSessionHandle = 0;

    // The thread still uses the array until ProcessTrace returns.
    if (NtWaitForSingleObject(PhpCpuSwitchThreadHandle, FALSE, PhTimeoutFromMilliseconds(&timeout, 5000)) == STATUS_WAIT_0)
    {
        PhpCpuCount = 0;
        PhFree((PVOID)PhpCpuCurrentThreadIds);
        PhpCpuCurrentThreadIds = NULL;
        PhFree((PVOID)PhpCpuRecentThreadIds);
        PhpCpuRecentThreadIds = NULL;
    }

    NtClose(PhpCpuSwitchThreadHandle);
    PhpCpuSwitchThreadHandle = NULL;
}

ULONG PhGetCpuCurrentThreadId(
    _In_ ULONG Processor
    )
{
    if (!PhpCpuCurrentThreadIds || Processor >= PhpCpuCount)
        return ULONG_MAX;

    return PhpCpuCurrentThreadIds[Processor];
}

ULONG PhGetCpuRecentThreadId(
    _In_ ULONG Processor
    )
{
    if (!PhpCpuRecentThreadIds || Processor >= PhpCpuCount)
        return ULONG_MAX;

    return (ULONG)_InterlockedExchange(&PhpCpuRecentThreadIds[Processor], -1);
}
