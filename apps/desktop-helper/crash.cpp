#include "crash.h"

#include <crtdbg.h>

#include <cstdlib>
#include <initializer_list>

#include <windows.h>

namespace sentinel::desktop {
namespace {

/** Runs for an exception that nothing catches, whether of C++ or of Windows, before any dialog could show. */
LONG WINAPI endProcess(EXCEPTION_POINTERS* exception) {
    TerminateProcess(GetCurrentProcess(), exception->ExceptionRecord->ExceptionCode);
    return EXCEPTION_EXECUTE_HANDLER;
}

}  // namespace

void endSilentlyOnCrash() {
    SetUnhandledExceptionFilter(endProcess);
    // `abort`, as from an exception that leaves a thread, otherwise shows a message box in a Debug build.
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    // So does a failed check of the Debug runtime. A Release build has none, and these do nothing there.
    for ([[maybe_unused]] const int report : {_CRT_WARN, _CRT_ERROR, _CRT_ASSERT}) {
        _CrtSetReportMode(report, _CRTDBG_MODE_FILE);
        _CrtSetReportFile(report, _CRTDBG_FILE_STDERR);
    }
}

}  // namespace sentinel::desktop
