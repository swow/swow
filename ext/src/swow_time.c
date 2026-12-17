/*
  +--------------------------------------------------------------------------+
  | Swow                                                                     |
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

#include "swow_time.h"

#include "swow_hook.h"

#ifdef PHP_WIN32
# include "win32/time.h"
#endif // PHP_WIN32

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_swow_sleep, 0, 1, IS_LONG, 0)
    ZEND_ARG_TYPE_INFO(0, seconds, IS_LONG, 0)
ZEND_END_ARG_INFO()

/* {{{ proto void sleep(int seconds): int
   Delay for a given number of seconds */
static PHP_FUNCTION(swow_sleep)
{
    zend_long seconds;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_LONG(seconds)
    ZEND_PARSE_PARAMETERS_END();

    if (UNEXPECTED(seconds < 0)) {
        zend_argument_value_error(1, "must be greater than or equal to 0");
        RETURN_THROWS();
    }

    /* An interrupt ends the sleep early and reports the seconds left, as the native sleep()
     * does. The C libraries round the rest of nanosleep() differently, and PHP returns what
     * its C library returns:
     *
     * | C library            | 0.9 s left | 0.4 s left |
     * | glibc (nearest)      | 1          | 0          |
     * | macOS and BSD (up)   | 1          | 1          |
     * | others, musl (down)  | 0          | 0          |
     */
    cat_msec_t left = cat_time_msleep_ex((uint64_t) seconds * 1000, CAT_TIME_FLAG_INTERRUPTIBLE);
#if defined(__GLIBC__)
    left += 500;
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__) || defined(__DragonFly__)
    left += 999;
#endif
    RETURN_LONG((zend_long) (left / 1000));
}
/* }}} */

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_swow_msleep, 0, 1, IS_LONG, 0)
    ZEND_ARG_TYPE_INFO(0, milli_seconds, IS_LONG, 0)
ZEND_END_ARG_INFO()

/* {{{ proto void msleep(int milliseconds): int
   Delay for a given number of micro seconds */
static PHP_FUNCTION(swow_msleep)
{
    zend_long milli_seconds;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_LONG(milli_seconds)
    ZEND_PARSE_PARAMETERS_END();

    if (milli_seconds < 0) {
        zend_argument_value_error(1, "must be greater than or equal to 0");
        RETURN_THROWS();
    }

    /* an interrupt ends the sleep early and reports the milliseconds left, as
     * sleep() reports the seconds left */
    RETURN_LONG(cat_time_msleep_ex((uint64_t) milli_seconds, CAT_TIME_FLAG_INTERRUPTIBLE));
}
/* }}} */

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_swow_usleep, ZEND_RETURN_VALUE, 1, IS_VOID, 0)
    ZEND_ARG_TYPE_INFO(0, micro_seconds, IS_LONG, 0)
ZEND_END_ARG_INFO()

/* {{{ proto void usleep(int micro_seconds): void
   Delay for a given number of micro seconds */
static PHP_FUNCTION(swow_usleep)
{
    zend_long micro_seconds;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_LONG(micro_seconds)
    ZEND_PARSE_PARAMETERS_END();

    if (micro_seconds < 0) {
        zend_argument_value_error(1, "must be greater than or equal to 0");
        RETURN_THROWS();
    }

    /* an interrupt ends the sleep early; usleep() reports nothing either way */
    cat_msec_t msec = (cat_msec_t) micro_seconds / 1000 + (micro_seconds % 1000 != 0);
    (void) cat_time_msleep_ex(msec, CAT_TIME_FLAG_INTERRUPTIBLE);
}
/* }}} */

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_MASK_EX(arginfo_swow_nanosleep, ZEND_RETURN_VALUE, 2, MAY_BE_ARRAY|MAY_BE_BOOL)
    ZEND_ARG_TYPE_INFO(0, seconds, IS_LONG, 0)
    ZEND_ARG_TYPE_INFO(0, nanoseconds, IS_LONG, 0)
ZEND_END_ARG_INFO()

/* {{{ proto mixed time_nanosleep(int seconds, int nanoseconds): bool|array
   Delay for a number of seconds and nano seconds */
static PHP_FUNCTION(swow_nanosleep)
{
    zend_long tv_sec, tv_nsec;

    ZEND_PARSE_PARAMETERS_START(2, 2)
        Z_PARAM_LONG(tv_sec)
        Z_PARAM_LONG(tv_nsec)
    ZEND_PARSE_PARAMETERS_END();

    if (tv_sec < 0) {
        zend_argument_value_error(1, "must be greater than or equal to 0");
        RETURN_THROWS();
    }
    if (tv_nsec < 0 || tv_nsec > 999999999) {
        zend_argument_value_error(2, "must be between 0 and 999999999");
        RETURN_THROWS();
    }

    /* Round the request up to the timer tick, as cat_time_nanosleep() does, and
     * report the rest the way nanosleep(2) reports it */
    cat_msec_t msec = (cat_msec_t) tv_sec * 1000 + (cat_msec_t) tv_nsec / (1000 * 1000) +
        (tv_nsec % (1000 * 1000) != 0);
    cat_msec_t left = cat_time_msleep_ex(msec, CAT_TIME_FLAG_INTERRUPTIBLE);

    if (left == 0) {
        RETURN_TRUE;
    }
    array_init(return_value);
    add_assoc_long_ex(return_value, ZEND_STRL("seconds"), (zend_long) (left / 1000));
    add_assoc_long_ex(return_value, ZEND_STRL("nanoseconds"), (zend_long) (left % 1000) * 1000 * 1000);
}
/* }}} */

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_swow_sleep_until, ZEND_RETURN_VALUE, 1, _IS_BOOL, 0)
    ZEND_ARG_TYPE_INFO(0, timestamp, IS_DOUBLE, 0)
ZEND_END_ARG_INFO()

/* {{{ proto bool time_sleep_until(float timestamp): bool
   Make the script sleep until the specified time */
static PHP_FUNCTION(swow_sleep_until)
{
    double target_secs;
    struct timeval tm;
    struct cat_timespec php_req, php_rem;
    uint64_t current_ns, target_ns, diff_ns;
    const uint64_t ns_per_sec = 1000000000;

    const double top_target_sec = (double) (UINT64_MAX / ns_per_sec);

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_DOUBLE(target_secs)
    ZEND_PARSE_PARAMETERS_END();

    if (gettimeofday((struct timeval *) &tm, NULL) != 0) {
        RETURN_FALSE;
    }

    if (UNEXPECTED(!(target_secs >= 0 && target_secs <= top_target_sec))) {
#if PHP_VERSION_ID >= 80200
        zend_argument_value_error(1, "must be between 0 and %" PRIu64, (uint64_t) top_target_sec);
        RETURN_THROWS();
#else
        php_error_docref(NULL, E_WARNING, "Argument #1 ($timestamp) must be between 0 and %" PRIu64, (uint64_t) top_target_sec);
        RETURN_FALSE;
#endif
    }

    target_ns = (uint64_t) (target_secs * ns_per_sec);
    current_ns = ((uint64_t) tm.tv_sec) * ns_per_sec + ((uint64_t) tm.tv_usec) * 1000;
    if (target_ns < current_ns) {
        php_error_docref(NULL, E_WARNING, "Argument #1 ($timestamp) must be greater than or equal to the current time");
        RETURN_FALSE;
    }

    diff_ns = target_ns - current_ns;
    php_req.tv_sec = (time_t) (diff_ns / ns_per_sec);
    php_req.tv_nsec = (long) (diff_ns % ns_per_sec);

    RETURN_BOOL(cat_time_nanosleep((const struct cat_timespec *)&php_req, &php_rem) == 0);
}
/* }}} */

static const zend_function_entry swow_time_functions[] = {
    PHP_FENTRY(sleep,            PHP_FN(swow_sleep),       arginfo_swow_sleep,       0)
    PHP_FENTRY(msleep,           PHP_FN(swow_msleep),      arginfo_swow_msleep,      0)
    PHP_FENTRY(usleep,           PHP_FN(swow_usleep),      arginfo_swow_usleep,      0)
    PHP_FENTRY(time_nanosleep,   PHP_FN(swow_nanosleep),   arginfo_swow_nanosleep,   0)
    PHP_FENTRY(time_sleep_until, PHP_FN(swow_sleep_until), arginfo_swow_sleep_until, 0)
    PHP_FE_END
};

zend_result swow_time_module_init(INIT_FUNC_ARGS)
{
    if (!swow_hook_internal_functions(swow_time_functions)) {
        return FAILURE;
    }

    return SUCCESS;
}
