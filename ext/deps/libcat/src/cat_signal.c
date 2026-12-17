/*
  +--------------------------------------------------------------------------+
  | libcat                                                                   |
  +--------------------------------------------------------------------------+
  | Licensed under the Apache License, Version 2.0 (the "License");          |
  | you may not use this file except in compliance with the License.         |
  | You may obtain a copy of the License at                                  |
  | http://www.apache.org/licenses/LICENSE-2.0                               |
  | Unless required by applicable law or agreed to in writing, software      |
  | distributed under the License is distributed on an "AS IS" BASIS,        |
  | WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied. |
  | See the License for the specific language governing permissions and      |
  | limitations under the License. See accompanying LICENSE file.            |
  +--------------------------------------------------------------------------+
  | Author: Twosee <twosee@php.net>                                          |
  +--------------------------------------------------------------------------+
 */

#include "cat_signal.h"
#include "cat_coroutine.h"
#include "cat_event.h"
#include "cat_time.h"

CAT_API cat_bool_t cat_kill(int pid, int signum)
{
    int error;

    error = uv_kill(pid, signum);

    if (unlikely(error != 0)) {
        cat_update_last_error_with_reason(error, "Kill(%d, %d) failed", pid, signum);
        return cat_false;
    }

    return cat_true;
}

#ifndef CAT_OS_WIN

CAT_API cat_bool_t cat_kill_ex(cat_pid_t pid, int signum)
{
    return cat_kill((int) pid, signum);
}

#else

static cat_bool_t cat_kill_check_running(cat_pid_t pid)
{
    HANDLE handle;
    DWORD code = 0;
    cat_bool_t alive;

    handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD) pid);
    if (unlikely(handle == NULL)) {
        DWORD error = GetLastError();
        cat_update_last_error_with_reason(
            error == ERROR_INVALID_PARAMETER ? CAT_ESRCH : cat_translate_sys_error((int) error),
            "OpenProcess(%d) failed with %lu", (int) pid, (unsigned long) error);
        return cat_false;
    }

    alive = GetExitCodeProcess(handle, &code) && code == STILL_ACTIVE;
    CloseHandle(handle);

    if (unlikely(!alive)) {
        cat_update_last_error(CAT_ESRCH, "Process %d is not running", (int) pid);
        return cat_false;
    }

    return cat_true;
}

static cat_bool_t cat_kill_terminate(cat_pid_t pid)
{
    HANDLE handle;
    cat_bool_t ret;

    handle = OpenProcess(PROCESS_TERMINATE, FALSE, (DWORD) pid);
    if (unlikely(handle == NULL)) {
        DWORD error = GetLastError();
        cat_update_last_error_with_reason(
            error == ERROR_INVALID_PARAMETER ? CAT_ESRCH : cat_translate_sys_error((int) error),
            "OpenProcess(%d) failed with %lu", (int) pid, (unsigned long) error);
        return cat_false;
    }

    ret = TerminateProcess(handle, 1) != 0;
    if (unlikely(!ret)) {
        cat_update_last_error_with_reason(
            cat_translate_sys_error((int) GetLastError()),
            "TerminateProcess(%d) failed", (int) pid);
    }
    CloseHandle(handle);

    return ret;
}

static cat_bool_t cat_kill_send_console_event(cat_pid_t pid, DWORD event)
{
    if (unlikely(!GenerateConsoleCtrlEvent(event, (DWORD) pid))) {
        DWORD error = GetLastError();
        cat_update_last_error_with_reason(
            error == ERROR_INVALID_HANDLE ? CAT_ENOTSUP : cat_translate_sys_error((int) error),
            "Console control event to process group %d failed with %lu",
            (int) pid, (unsigned long) error);
        return cat_false;
    }

    return cat_true;
}

CAT_API cat_bool_t cat_kill_ex(cat_pid_t pid, int signum)
{
    switch (signum) {
        case 0:
            return cat_kill_check_running(pid);
        case CAT_SIGKILL:
            CAT_FALLTHROUGH;
        case CAT_SIGINT:
            return cat_kill_terminate(pid);
        case CAT_SIGBREAK:
            return cat_kill_send_console_event(pid, CTRL_BREAK_EVENT);
        default:
            cat_update_last_error(CAT_ENOSYS,
                "Signal %d is not supported on Windows", signum);
            return cat_false;
    }
}

#endif

typedef union {
    cat_coroutine_t *coroutine;
    uv_handle_t handle;
    uv_signal_t signal;
} cat_signal_t;

static void cat_signal_callback(uv_signal_t* handle, int signum)
{
    (void) signum;
    cat_signal_t *signal = (cat_signal_t *) handle;
    cat_coroutine_t *coroutine = signal->coroutine;

    /* the handle stays armed until the waiter closes it, so a second delivery
     * can arrive after the first one already took the coroutine */
    if (unlikely(coroutine == NULL)) {
        return;
    }

    signal->coroutine = NULL;

    cat_coroutine_schedule(coroutine, SIGNAL, "Signal");
}

static void cat_signal_close_callback(uv_handle_t *handle)
{
    cat_signal_t *signal = cat_container_of(handle, cat_signal_t, handle);
    cat_free(signal);
}

CAT_API cat_bool_t cat_signal_wait(int signum, cat_timeout_t timeout)
{
    cat_signal_t *signal;
    cat_bool_t ret;
    int error;

    signal = (cat_signal_t *) cat_malloc(sizeof(*signal));
#if CAT_ALLOC_HANDLE_ERRORS
    if (unlikely(signal == NULL)) {
        cat_update_last_error_of_syscall("Malloc for signal failed");
        return cat_false;
    }
#endif
    error = uv_signal_init(&CAT_EVENT_G(loop), &signal->signal);
    if (unlikely(error != 0)) {
        cat_free(signal);
        cat_update_last_error_with_reason(error, "Signal(%d) init failed", signum);
        return cat_false;
    }
    /* A one shot start lets the kernel drop the handler to SIG_DFL after the
     * first delivery, and a second signal then ends the process. The handle is
     * closed as soon as the waiter resumes, so a persistent start is safe. */
    error = uv_signal_start(&signal->signal, cat_signal_callback, signum);
    if (unlikely(error != 0)) {
        cat_update_last_error_with_reason(error, "Signal(%d) start failed", signum);
        uv_close(&signal->handle, cat_signal_close_callback);
        return cat_false;
    }
    signal->coroutine = CAT_COROUTINE_G(current);
    ret = cat_time_wait(timeout);
    uv_close(&signal->handle, cat_signal_close_callback);
    if (unlikely(!ret)) {
        cat_update_last_error_with_previous("Signal(%d) wait failed", signum);
        return cat_false;
    }
    if (signal->coroutine != NULL) {
        cat_update_last_error(CAT_ECANCELED, "Signal(%d) has been canceled", signum);
        return cat_false;
    }

    return cat_true;
}
