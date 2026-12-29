// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file no_crash_dialogs.cpp
 * @brief Linked into every host test: a failing assert() or abort() must exit, not block
 *
 * With the Windows debug CRT, abort() opens a modal "abort() has been called" dialog, so a
 * failing assert() hangs ctest forever instead of failing the test. Elsewhere this is empty.
 */

#if defined(_WIN32)
#include <crtdbg.h>
#include <cstdlib>

namespace
{

struct NoCrashDialogs
{
    NoCrashDialogs()
    {
        (void)_set_abort_behavior(0U, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
        (void)_CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
        (void)_CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
        (void)_CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
        (void)_CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
    }
};

const NoCrashDialogs s_no_crash_dialogs;

} // namespace
#endif
