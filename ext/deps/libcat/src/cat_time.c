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

#include "cat_time.h"
#include "cat_coroutine.h"
#include "cat_event.h"
#include "cat_interrupt.h"

#ifndef CAT_OS_WIN
#include "../deps/libuv/src/unix/internal.h"
#include <unistd.h>
#else
#include "../deps/libuv/src/win/internal.h"
#include <windows.h>
#endif

CAT_API cat_nsec_t cat_time_nsec(void)
{
    return uv_hrtime();
}

CAT_API cat_msec_t cat_time_msec(void)
{
#ifndef CAT_OS_WIN
    return uv__hrtime(UV_CLOCK_FAST) / (1000 * 1000);
#else
    uv__once_init();
    return uv__hrtime(1000);
#endif
}

CAT_API cat_msec_t cat_time_msec_cached(void)
{
    return CAT_EVENT_G(loop).time;
}

CAT_API cat_nsec_t cat_time_nsec2(void)
{
    uv_timeval64_t tv;
    (void) uv_gettimeofday(&tv);
    return ((cat_nsec_t) (tv.tv_sec * 1000000)) + ((cat_nsec_t) (tv.tv_usec));
}

CAT_API cat_msec_t cat_time_msec2(void)
{
    uv_timeval64_t tv;
    (void) uv_gettimeofday(&tv);
    return ((cat_msec_t) (tv.tv_sec * 1000)) + ((cat_msec_t) (tv.tv_usec / 1000.00));
}

CAT_API double cat_microtime(void)
{
    uv_timeval64_t tv;
    (void) uv_gettimeofday(&tv);
    return (double) (tv.tv_sec + tv.tv_usec / 1000000.00);
}

CAT_API char *cat_time_format_msec(cat_msec_t msec)
{
#define DAY    (24ULL * HOUR)
#define HOUR   (60ULL * MINUTE)
#define MINUTE (60ULL * SECOND)
#define SECOND 1000ULL
    cat_msec_t rmsec = msec;
    uint64_t day, hour, minute, second;

    day = (uint64_t) (msec / DAY);
    rmsec -= (day * DAY);
    hour = (uint64_t) (rmsec / HOUR);
    rmsec -= (hour * HOUR);
    minute = (uint64_t) (rmsec / MINUTE);
    rmsec -= (minute * MINUTE);
    second = (uint64_t) (rmsec / SECOND);
    rmsec -= (second * SECOND);

    if (day > 0) {
        return cat_sprintf("%" PRIu64 "d%" PRIu64 "h%" PRIu64 "m%" PRIu64 "s%" PRIu64 "ms", day, hour, minute, second, (uint64_t) rmsec);
    } else if (hour > 0) {
        return cat_sprintf("%" PRIu64 "h%" PRIu64 "m%" PRIu64 "s%" PRIu64 "ms", hour, minute, second, (uint64_t) rmsec);
    } else if (minute > 0) {
        return cat_sprintf("%" PRIu64 "m%" PRIu64 "s%" PRIu64 "ms", minute, second, (uint64_t) rmsec);
    } else if (second > 0) {
        return cat_sprintf("%" PRIu64 "s%" PRIu64 "ms", second, (uint64_t) rmsec);
    } else {
        return cat_sprintf("%" PRIu64 "ms", (uint64_t) rmsec);
    }
#undef DAY
#undef HOUR
#undef MINUTE
#undef SECOND
}

typedef struct cat_timer_s {
    union {
        cat_coroutine_t *coroutine;
        uv_handle_t handle;
        uv_timer_t timer;
    };
    cat_interrupt_waiter_t interrupt;
    /* an interrupt resumed the coroutine before the timer fired */
    cat_bool_t interrupted;
} cat_timer_t;

static void cat_timer_callback(uv_timer_t* handle)
{
    cat_timer_t *timer = (cat_timer_t *) handle;
    cat_coroutine_t *coroutine = timer->coroutine;

    timer->coroutine = NULL;
    cat_coroutine_schedule(coroutine, TIME, "Timer");
}

static void cat_timer_close_callback(uv_handle_t *handle)
{
    cat_timer_t *timer = cat_container_of(handle, cat_timer_t, handle);
    cat_free(timer);
}

/* Runs in the poll phase. The coroutine resumes inside this call and closes the
 * timer, so this callback must not close or free it: cat_timer_wait() does the
 * only uv_close(). The coroutine pointer stays set, because a NULL one means
 * that the timer fired */
static void cat_timer_wake(cat_interrupt_waiter_t *waiter)
{
    cat_timer_t *timer = cat_container_of(waiter, cat_timer_t, interrupt);
    cat_coroutine_t *coroutine = timer->coroutine;

    if (coroutine == NULL) {
        /* the timer already fired; the timeout result wins */
        return;
    }

    /*
     * The poll phase runs before the timer phase, and it refreshes the loop time
     * when it returns. A deadline can thus pass while the poll blocks, and this
     * callback then runs before the timer phase reports the deadline. The
     * timeout wins in that case as well, so leave the timer armed and let
     * cat_timer_callback() resume the coroutine with the timeout result.
     *
     * libuv holds back a timer that started in the current round, so the wait
     * and a poll that blocks past its deadline never share a round here. No
     * test reaches this branch. The guard keeps the rule correct if that
     * changes.
     */
    if (timer->timer.timeout <= CAT_EVENT_G(loop).time) {
        return;
    }

    timer->interrupted = cat_true;
    cat_coroutine_schedule(coroutine, TIME, "Timer interrupted");
}

static cat_timer_t *cat_timer_wait(cat_msec_t msec, cat_time_flags_t flags)
{
    cat_timer_t *timer;
    cat_bool_t interruptible = (flags & CAT_TIME_FLAG_INTERRUPTIBLE) != 0;
    cat_bool_t ret;

    timer = (cat_timer_t *) cat_malloc(sizeof(*timer));;
#if CAT_ALLOC_HANDLE_ERRORS
    if (unlikely(timer == NULL)) {
        cat_update_last_error_of_syscall("Malloc for timer failed");
        return NULL;
    }
#endif

    (void) uv_timer_init(&CAT_EVENT_G(loop), &timer->timer);
    /* uv_timer_start computes the deadline from loop->time, which the scheduler only
     * refreshes while it runs. Without this, the first timer armed after the loop went
     * idle gets a stale base and fires immediately */
    uv_update_time(&CAT_EVENT_G(loop));
    (void) uv_timer_start(&timer->timer, cat_timer_callback, msec, 0);
    if (flags & CAT_TIME_FLAG_UNREFED) {
        /* the waiter of this timer has another way to be woken, so the timer
         * must not keep the loop alive on its own */
        uv_unref((uv_handle_t *) &timer->timer);
    }

    timer->coroutine = CAT_COROUTINE_G(current);
    timer->interrupted = cat_false;
    timer->interrupt.wake = cat_timer_wake;

    if (interruptible) {
        cat_interrupt_waiter_register(&timer->interrupt);
    }

    ret = cat_coroutine_yield(NULL, NULL);

    if (interruptible) {
        /* A waiter covers one wait only: a registration left in the queue would
         * let a later signal schedule a coroutine that no longer waits */
        cat_interrupt_waiter_unregister(&timer->interrupt);
    }

    uv_close(&timer->handle, cat_timer_close_callback);

    if (unlikely(!ret)) {
        cat_update_last_error_with_previous("Time sleep failed");
        return NULL;
    }

    return timer;
}

/* CAT_TIMEOUT_FOREVER has no timer, so this waiter owns the coroutine pointer.
 * The wake clears it, which makes a second wake in the same round do nothing */
typedef struct cat_time_forever_s {
    cat_interrupt_waiter_t waiter;
    cat_coroutine_t *coroutine;
} cat_time_forever_t;

static void cat_time_forever_wake(cat_interrupt_waiter_t *waiter)
{
    cat_time_forever_t *wait = cat_container_of(waiter, cat_time_forever_t, waiter);
    cat_coroutine_t *coroutine = wait->coroutine;

    if (coroutine == NULL) {
        return;
    }

    wait->coroutine = NULL;
    cat_coroutine_schedule(coroutine, TIME, "Time wait interrupted");
}

static cat_always_inline cat_bool_t cat_time_is_interruptible(cat_time_flags_t flags)
{
    return (flags & CAT_TIME_FLAG_INTERRUPTIBLE) != 0;
}

/* The waiter lives on the suspended stack of the waiting coroutine. Returns the
 * yield result and reports the interrupt through the out parameter */
static cat_always_inline cat_bool_t cat_time_wait_forever(cat_time_flags_t flags,
    cat_bool_t *interrupted)
{
    cat_time_forever_t wait = {
        .waiter = {
            .wake = cat_time_forever_wake,
        },
    };
    cat_bool_t ret;

    *interrupted = cat_false;

    if (!cat_time_is_interruptible(flags)) {
        return cat_coroutine_yield(NULL, NULL);
    }

    wait.coroutine = CAT_COROUTINE_G(current);
    cat_interrupt_waiter_register(&wait.waiter);
    ret = cat_coroutine_yield(NULL, NULL);
    cat_interrupt_waiter_unregister(&wait.waiter);
    *interrupted = cat_interrupt_waiter_is_interrupted(&wait.waiter);

    return ret;
}

static void cat_time_wait_0_callback(cat_event_loop_defer_task_t *task, cat_data_t *data)
{
    cat_coroutine_t *coroutine = (cat_coroutine_t *) data;
    (void) task;
    cat_coroutine_schedule(coroutine, TIME, "Time wait 0");
}

static cat_ret_t cat_time_delay_0(void)
{
    cat_event_loop_defer_task_t *task = cat_event_loop_defer_task_create(
        cat_time_wait_0_callback,
        CAT_COROUTINE_G(current)
    );
    cat_bool_t ret = cat_coroutine_yield(NULL, NULL);
    if (unlikely(!ret)) {
        cat_event_loop_defer_task_close(task);
        return CAT_RET_ERROR;
    }
    return cat_event_loop_defer_task_close(task) ? CAT_RET_OK : CAT_RET_NONE;
}

static cat_always_inline cat_bool_t cat_time_wait_impl(cat_timeout_t timeout, cat_time_flags_t flags)
{
    if (timeout < 0) {
        cat_bool_t interrupted;
        cat_bool_t ret = cat_time_wait_forever(flags, &interrupted);
        if (unlikely(interrupted)) {
            cat_update_last_error(CAT_EINTR, "Time wait interrupted");
            return cat_false;
        }
        return ret;
    } else if (timeout == 0) {
        cat_ret_t ret = cat_time_delay_0();
        if (ret == CAT_RET_ERROR) {
            return cat_false;
        }
        if (ret == CAT_RET_OK) {
            cat_update_last_error(CAT_ETIMEDOUT, "Timed out for 0 ms");
            return cat_false;
        }
        return cat_true;
    } else {
        cat_timer_t *timer = cat_timer_wait(timeout, flags);
        if (unlikely(timer == NULL)) {
            return cat_false;
        }
        if (unlikely(timer->interrupted)) {
            cat_update_last_error(CAT_EINTR, "Time wait interrupted");
            return cat_false;
        }
        if (unlikely(timer->coroutine == NULL)) {
            cat_update_last_error(CAT_ETIMEDOUT, "Timed out for " CAT_TIMEOUT_FMT " ms", timeout);
            return cat_false;
        }
    }

    return cat_true;
}

CAT_API cat_bool_t cat_time_wait_ex(cat_timeout_t timeout, cat_time_flags_t flags)
{
    CAT_LOG_DEBUG(TIME, "time_wait(" CAT_TIMEOUT_FMT ") = " CAT_LOG_UNFINISHED_STR, timeout);

    cat_bool_t ret = cat_time_wait_impl(timeout, flags);

    CAT_LOG_DEBUG(TIME, "time_wait(" CAT_TIMEOUT_FMT ") = " CAT_LOG_BOOL_RET_FMT, timeout, CAT_LOG_BOOL_RET_C(ret));

    return ret;
}

CAT_API cat_bool_t cat_time_wait(cat_timeout_t timeout)
{
    return cat_time_wait_ex(timeout, CAT_TIME_FLAG_NONE);
}

static cat_always_inline cat_ret_t cat_time_delay_impl(cat_timeout_t timeout, cat_time_flags_t flags)
{
    if (timeout < 0) {
        cat_bool_t interrupted;
        (void) cat_time_wait_forever(flags, &interrupted);
        if (unlikely(interrupted)) {
            cat_update_last_error(CAT_EINTR, "Time delay interrupted");
            return CAT_RET_ERROR;
        }
    } else if (timeout == 0) {
        return cat_time_delay_0();
    } else {
        cat_timer_t *timer = cat_timer_wait(timeout, flags);
        if (unlikely(timer == NULL)) {
            return CAT_RET_ERROR;
        }
        if (unlikely(timer->interrupted)) {
            cat_update_last_error(CAT_EINTR, "Time delay interrupted");
            return CAT_RET_ERROR;
        }
        if (timer->coroutine == NULL) {
            return CAT_RET_OK;
        }
    }

    return CAT_RET_NONE;
}

CAT_API cat_ret_t cat_time_delay_ex(cat_timeout_t timeout, cat_time_flags_t flags)
{
    CAT_LOG_DEBUG(TIME, "time_delay(" CAT_TIMEOUT_FMT ") = " CAT_LOG_UNFINISHED_STR, timeout);

    cat_ret_t ret = cat_time_delay_impl(timeout, flags);

    CAT_LOG_DEBUG(TIME, "time_delay(" CAT_TIMEOUT_FMT ") = " CAT_LOG_RET_RET_FMT, timeout, CAT_LOG_RET_RET_C(ret));

    return ret;
}

CAT_API cat_ret_t cat_time_delay(cat_timeout_t timeout)
{
    return cat_time_delay_ex(timeout, CAT_TIME_FLAG_NONE);
}

static cat_always_inline cat_msec_t cat_time_msleep_impl(cat_msec_t msec, cat_time_flags_t flags)
{
    if (msec == 0) {
        (void) cat_time_delay_0();
        // even if error, the number of seconds left to sleep is always 0...
    } else {
        cat_timer_t *timer;

        timer = cat_timer_wait(msec, flags);

        if (unlikely(timer == NULL)) {
            return msec;
        }

        if (unlikely(timer->interrupted)) {
            cat_update_last_error(CAT_EINTR, "Time sleep interrupted");
            if (unlikely(timer->timer.timeout <= CAT_EVENT_G(loop).time)) {
                /* blocking IO lead it to be negative or 0
                * we can not know the real reserve time */
                return msec;
            }
            return timer->timer.timeout - CAT_EVENT_G(loop).time;
        }

        if (unlikely(timer->coroutine != NULL)) {
            cat_update_last_error(CAT_ECANCELED, "Time waiter has been canceled");
            if (unlikely(timer->timer.timeout <= CAT_EVENT_G(loop).time)) {
                /* blocking IO lead it to be negative or 0
                * we can not know the real reserve time */
                return msec;
            }
            return timer->timer.timeout - CAT_EVENT_G(loop).time;
        }
    }

    return 0;
}

CAT_API unsigned int cat_time_sleep(unsigned int seconds)
{
    CAT_LOG_DEBUG(TIME, "time_sleep(%u) = " CAT_LOG_UNFINISHED_STR, seconds);

    unsigned int ret = (unsigned int) cat_time_msleep_impl(((cat_msec_t) seconds) * 1000, CAT_TIME_FLAG_NONE) / 1000;

    CAT_LOG_DEBUG(TIME, "time_sleep(%u) = %u" CAT_LOG_STRERRNO_FMT, seconds, ret,
        CAT_LOG_STRERRNO_C(ret == 0, cat_get_last_error_code()));

    return ret;
}

CAT_API cat_msec_t cat_time_msleep_ex(cat_msec_t msec, cat_time_flags_t flags)
{
    CAT_LOG_DEBUG(TIME, "time_msleep(" CAT_MSEC_FMT ") = " CAT_LOG_UNFINISHED_STR, msec);

    cat_msec_t ret = cat_time_msleep_impl(msec, flags);

    CAT_LOG_DEBUG(TIME, "time_msleep(" CAT_MSEC_FMT ") = " CAT_MSEC_FMT, msec, ret);

    return ret;
}

CAT_API cat_msec_t cat_time_msleep(cat_msec_t millisecond)
{
    return cat_time_msleep_ex(millisecond, CAT_TIME_FLAG_NONE);
}

CAT_API int cat_time_usleep(cat_usec_t microseconds)
{
    CAT_LOG_DEBUG(TIME, "time_usleep(" CAT_USEC_FMT ") = " CAT_LOG_UNFINISHED_STR, microseconds);

    /* Round positive fractions up to the timer tick; only zero is a pure yield. */
    cat_msec_t msec = microseconds / 1000 + (microseconds % 1000 != 0);
    int ret = cat_time_msleep_impl(msec, CAT_TIME_FLAG_NONE) == 0 ? 0 : -1;

    CAT_LOG_DEBUG(TIME, "time_usleep(" CAT_USEC_FMT ") = " CAT_LOG_INT_RET_FMT, microseconds, CAT_LOG_INT_RET_C(ret));

    return ret;
}

static cat_always_inline int cat_time_nanosleep_impl(const struct cat_timespec *req, struct cat_timespec *rem)
{
    if (unlikely(req->tv_sec < 0 || req->tv_nsec < 0 || req->tv_nsec > 999999999)) {
        cat_update_last_error(CAT_EINVAL, "The value in the tv_nsec field was not in the range 0 to 999999999 or tv_sec was negative");
        return -1;
    } else {
        cat_msec_t msec = (cat_msec_t) req->tv_sec * 1000 + req->tv_nsec / (1000 * 1000) +
            (req->tv_nsec % (1000 * 1000) != 0);
        cat_msec_t rmsec = cat_time_msleep_impl(msec, CAT_TIME_FLAG_NONE);
        if (rmsec > 0 && rem) {
            rem->tv_sec = (rmsec - (rmsec % 1000)) / 1000;
            rem->tv_nsec = (rmsec % 1000) * 1000 * 1000;
        }
        return rmsec == 0 ? 0 : -1;
    }
}

CAT_API int cat_time_nanosleep(const struct cat_timespec *req, struct cat_timespec *rem)
{
    CAT_LOG_DEBUG(TIME, "time_nanosleep({ tv_sec: %jd, tv_nsec: %jd }) = " CAT_LOG_UNFINISHED_STR,
        ((intmax_t) req->tv_sec), ((intmax_t) req->tv_nsec));

    int ret = cat_time_nanosleep_impl(req, rem);

    CAT_LOG_DEBUG(TIME, "time_nanosleep({ tv_sec: %jd, tv_nsec: %jd }) = " CAT_LOG_INT_RET_FMT,
        ((intmax_t) req->tv_sec), ((intmax_t) req->tv_nsec), CAT_LOG_INT_RET_C(ret));

    return ret;
}

CAT_API cat_timeout_t cat_time_tv2to(const struct timeval *tv)
{
    cat_timeout_t timeout;

    if (tv == NULL) {
        timeout = CAT_TIMEOUT_FOREVER;
    } else {
        int64_t sec = (int64_t) tv->tv_sec;
        int64_t usec_ms = (int64_t) tv->tv_usec / 1000;
        int64_t max_sec = usec_ms >= 0 ? (INT64_MAX - usec_ms) / 1000 : INT64_MAX / 1000;
        int64_t min_sec = usec_ms <= 0 ? (INT64_MIN - usec_ms) / 1000 : INT64_MIN / 1000;

        if (unlikely(sec > max_sec)) {
            timeout = INT64_MAX;
        } else if (unlikely(sec < min_sec)) {
            timeout = CAT_TIMEOUT_FOREVER;
        } else {
            int64_t msec = sec * 1000 + usec_ms;
            timeout = unlikely(msec < 0) ? CAT_TIMEOUT_FOREVER : (cat_timeout_t) msec;
        }
    }

    return timeout;
}

/* A timer whose expiry goes to a callback, for callers that must decide
 * themselves whether to resume anybody. */
struct cat_time_timeout_s {
    uv_timer_t handle;
    cat_time_timeout_callback_t callback;
    cat_data_t *data;
};

static void cat_time_timeout_free(uv_handle_t *handle)
{
    cat_time_timeout_t *timer = cat_container_of(handle, cat_time_timeout_t, handle);

    cat_free(timer);
}

static void cat_time_timeout_callback(uv_timer_t *handle)
{
    cat_time_timeout_t *timer = cat_container_of(handle, cat_time_timeout_t, handle);
    cat_time_timeout_callback_t callback = timer->callback;

    /* Drop the callback first, so that a timer cannot report twice even if the
     * callback does not return */
    timer->callback = NULL;

    if (callback != NULL) {
        callback(timer, timer->data);
    }
}

CAT_API cat_time_timeout_t *cat_time_timeout_init(cat_time_timeout_callback_t callback,
                                                       cat_data_t *data, cat_timeout_t after)
{
    cat_time_timeout_t *timer;

    if (after < 0) {
        return NULL;
    }

    timer = (cat_time_timeout_t *) cat_malloc(sizeof(*timer));
#if CAT_ALLOC_HANDLE_ERRORS
    if (unlikely(timer == NULL)) {
        cat_update_last_error_of_syscall("Malloc for timeout failed");
        return NULL;
    }
#endif

    timer->callback = callback;
    timer->data = data;

    (void) uv_timer_init(&CAT_EVENT_G(loop), &timer->handle);
    /* uv_timer_start computes the deadline from loop->time, which the scheduler
     * only refreshes while it runs */
    uv_update_time(&CAT_EVENT_G(loop));
    (void) uv_timer_start(&timer->handle, cat_time_timeout_callback, (uint64_t) after, 0);

    return timer;
}

CAT_API void cat_time_timeout_close(cat_time_timeout_t *timer)
{
    if (timer == NULL) {
        return;
    }

    timer->callback = NULL;
    /* the header promises that a second close through the same pointer is
     * harmless, and uv_close rejects a handle that is already closing */
    if (uv_is_closing((uv_handle_t *) &timer->handle)) {
        return;
    }
    uv_close((uv_handle_t *) &timer->handle, cat_time_timeout_free);
}

CAT_API void cat_time_timeout_set_ref(cat_time_timeout_t *timer, cat_bool_t refed)
{
    if (timer == NULL || uv_is_closing((uv_handle_t *) &timer->handle)) {
        return;
    }

    if (refed) {
        uv_ref((uv_handle_t *) &timer->handle);
    } else {
        uv_unref((uv_handle_t *) &timer->handle);
    }
}
