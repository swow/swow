/*
   +----------------------------------------------------------------------+
   | Copyright © The PHP Group and Contributors.                          |
   +----------------------------------------------------------------------+
   | This source file is subject to the Modified BSD License that is      |
   | bundled with this package in the file LICENSE, and is available      |
   | through the World Wide Web at <https://www.php.net/license/>.        |
   |                                                                      |
   | SPDX-License-Identifier: BSD-3-Clause                                |
   +----------------------------------------------------------------------+
   | Authors: Derick Rethans <derick@derickrethans.nl>                    |
   |          Tim Düsterhus <timwolla@php.net>                            |
   +----------------------------------------------------------------------+
 */
/*
 * The MIT License (MIT)
 *
 * Copyright (c) 2015-2026 Derick Rethans
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#include "swow_time_duration.h"

#if PHP_VERSION_ID < 80600

SWOW_API CAT_GLOBALS_DECLARE(swow_time_duration);
#define DATEG(v) SWOW_TIME_DURATION_G(v)

#include "Zend/zend_exceptions.h"

// from ext/date/lib/timelib_private.h @ 389d4a71e44843e18f7d6627567cbd940eaeb306

#define NSECS_PER_SEC 1000000000
#define MAX_DURATION_SECONDS UINT64_C(9223372035)

// from ext/date/lib/timelib.h @ 2270f786022bf4b4563d6560ec9e8b6aac7ed5c2

#define TIMELIB_ERROR_NO_ERROR 0x00
#define TIMELIB_ERROR_SECONDS_OUT_OF_RANGE 0x0A
#define TIMELIB_ERROR_NANOSECONDS_OUT_OF_RANGE 0x0B
#define TIMELIB_ERROR_DIVISION_BY_ZERO 0x0C
#define TIMELIB_ERROR_OVERFLOW 0x0D

// from ext/date/lib/duration.h @ 1d397fcd57f09f69b515e275723c5d7f269148f8

typedef struct _timelib_duration {
    uint64_t seconds;
    uint32_t nanoseconds;
    bool negative;
} timelib_duration;

// from ext/date/lib/duration.c @ 389d4a71e44843e18f7d6627567cbd940eaeb306

static int timelib_duration_ctor_static(
    timelib_duration *duration,
    uint64_t          seconds,
    uint32_t          nanoseconds,
    bool              negative
) {
    if (seconds > MAX_DURATION_SECONDS) {
        return TIMELIB_ERROR_SECONDS_OUT_OF_RANGE;
    }
    if (nanoseconds >= NSECS_PER_SEC) {
        return TIMELIB_ERROR_NANOSECONDS_OUT_OF_RANGE;
    }

    duration->seconds = seconds;
    duration->nanoseconds = nanoseconds;

    if (seconds != 0 || nanoseconds != 0) {
        duration->negative = negative;
    } else {
        duration->negative = false;
    }

    return TIMELIB_ERROR_NO_ERROR;
}

/*
 * timelib_duration_ctor is not used
 * timelib_duration_create_from_iso8601string is not ported, since it is huge and not useful for duration
 */

static int timelib_duration_add_abs_internal(
    timelib_duration       *new_duration,
    const timelib_duration *original,
    const timelib_duration *additional
) {
    uint64_t seconds = original->seconds + additional->seconds;
    uint32_t nanoseconds = original->nanoseconds + additional->nanoseconds;

    if (nanoseconds >= NSECS_PER_SEC) {
        seconds++;
        nanoseconds -= NSECS_PER_SEC;
    }

    return timelib_duration_ctor_static(new_duration, seconds, nanoseconds, original->negative);
}

static int timelib_duration_sub_abs_internal(
    timelib_duration       *new_duration,
    const timelib_duration *original,
    const timelib_duration *minus
) {
    uint64_t seconds = original->seconds - minus->seconds;
    int32_t nanoseconds = (int32_t) original->nanoseconds - (int32_t) minus->nanoseconds;

    if (nanoseconds < 0) {
        seconds--;
        nanoseconds += NSECS_PER_SEC;
    }

    return timelib_duration_ctor_static(new_duration, seconds, nanoseconds, original->negative);
}

static int timelib_duration_null_abs_internal(timelib_duration *new_duration)
{
    new_duration->negative = false;
    new_duration->seconds = 0;
    new_duration->nanoseconds = 0;

    return TIMELIB_ERROR_NO_ERROR;
}

static int timelib_duration_abs_compare(const timelib_duration *one, const timelib_duration *two);

static int timelib_duration_add_static(
    timelib_duration       *new_duration,
    const timelib_duration *original,
    const timelib_duration *additional
) {
    int c = 0;

    /* ++ / -- */
    if (original->negative == additional->negative) {
        return timelib_duration_add_abs_internal(new_duration, original, additional);
    }

    /* +- / -+ */
    c = timelib_duration_abs_compare(original, additional);

    switch (c) {
        case -1:
            /* additional has the larger value */
            return timelib_duration_sub_abs_internal(new_duration, additional, original);
        case 0:
            return timelib_duration_null_abs_internal(new_duration);
        case 1:
            /* original has the larger value */
            return timelib_duration_sub_abs_internal(new_duration, original, additional);
    }

    /* Should not be reachable due to semantics of timelib_duration_abs_compare() */
    return TIMELIB_ERROR_NO_ERROR;
}

/* timelib_duration_add is not used */

static int timelib_duration_negate_static(timelib_duration *new_duration, const timelib_duration *original);

static int timelib_duration_sub_static(
    timelib_duration       *new_duration,
    const timelib_duration *original,
    const timelib_duration *minus
) {
    int c = 0;

    /* +- / -+ */
    if (original->negative != minus->negative) {
        return timelib_duration_add_abs_internal(new_duration, original, minus);
    }

    /* ++ / -- */
    c = timelib_duration_abs_compare(original, minus);

    switch (c) {
        case -1: {
            /* minus has the larger value */
            timelib_duration tmp_duration;
            int result = timelib_duration_sub_abs_internal(&tmp_duration, minus, original);

            if (result != TIMELIB_ERROR_NO_ERROR) {
                return result;
            }

            return timelib_duration_negate_static(new_duration, &tmp_duration);
        }
        case 0:
            return timelib_duration_null_abs_internal(new_duration);
        case 1:
            /* original has the larger value */
            return timelib_duration_sub_abs_internal(new_duration, original, minus);
    }

    /* Should not be reachable due to semantics of comparisons above */
    return TIMELIB_ERROR_NO_ERROR;
}

/* timelib_duration_sub is not used */

static int timelib_duration_mul_static(
    timelib_duration       *new_duration,
    const timelib_duration *original,
    uint64_t                factor
) {
    uint64_t seconds, extra_seconds, nanoseconds;

    if (factor == 0) {
        return timelib_duration_null_abs_internal(new_duration);
    }

    if (original->seconds > UINT64_MAX / factor) {
        return TIMELIB_ERROR_OVERFLOW;
    }

    seconds = original->seconds * factor;

    /* Calculate the number of whole seconds in the nanoseconds product.
     *
     * extra_seconds is guaranteed to be smaller than factor, because
     * original->nanoseconds is smaller than NSECS_PER_SEC. */
    extra_seconds = original->nanoseconds * (factor / NSECS_PER_SEC);

    /* This cannot overflow either, because NSECS_PER_SEC * NSECS_PER_SEC fits uint64_t.
     *
     * (nanoseconds * factor) % NSECS_PER_SEC is mathematically equivalent
     * to (nanoseconds * (factor % NSECS_PER_SEC)) % NSECS_PER_SEC. */
    nanoseconds = original->nanoseconds * (factor % NSECS_PER_SEC);
    extra_seconds += nanoseconds / NSECS_PER_SEC;
    nanoseconds %= NSECS_PER_SEC;

    if (UINT64_MAX - extra_seconds < seconds) {
        return TIMELIB_ERROR_OVERFLOW;
    }

    seconds += extra_seconds;

    return timelib_duration_ctor_static(new_duration, seconds, nanoseconds, original->negative);
}

/* timelib_duration_mul is not used */

static int timelib_duration_div_static(
    timelib_duration       *new_duration,
    const timelib_duration *original,
    uint64_t                divisor
) {
    uint64_t seconds;
    uint64_t nanoseconds;

    if (divisor < 1) {
        return TIMELIB_ERROR_DIVISION_BY_ZERO;
    }

    seconds = original->seconds / divisor;
    nanoseconds = original->nanoseconds + ((original->seconds % divisor) * NSECS_PER_SEC);
    nanoseconds /= divisor;

    return timelib_duration_ctor_static(new_duration, seconds, nanoseconds, original->negative);
}

/* timelib_duration_div is not used */

static int timelib_duration_negate_static(timelib_duration *new_duration, const timelib_duration *original)
{
    return timelib_duration_ctor_static(new_duration, original->seconds, original->nanoseconds, !original->negative);
}

/* timelib_duration_negate is not used */

static int timelib_duration_abs_compare(const timelib_duration *one, const timelib_duration *two)
{
    if (one->seconds < two->seconds) {
        return -1;
    }
    if (one->seconds > two->seconds) {
        return 1;
    }

    if (one->nanoseconds < two->nanoseconds) {
        return -1;
    }
    if (one->nanoseconds > two->nanoseconds) {
        return 1;
    }

    return 0;
}

static int timelib_duration_compare(const timelib_duration *one, const timelib_duration *two)
{
    if (one->negative && !two->negative) {
        return -1;
    }
    if (!one->negative && two->negative) {
        return 1;
    }

    if (one->negative && two->negative) {
        return timelib_duration_abs_compare(two, one);
    }

    return timelib_duration_abs_compare(one, two);
}


// from ext/date/time_duration.h @ 1d397fcd57f09f69b515e275723c5d7f269148f8

typedef struct php_date_time_duration {
    timelib_duration  duration;
    zend_object       std;
} php_date_time_duration;

# define php_date_time_duration_from_obj(obj) ZEND_CONTAINER_OF(obj, php_date_time_duration, std)

# define Z_DATE_TIME_DURATION_P(zv)  php_date_time_duration_from_obj(Z_OBJ_P((zv)))

# define Z_PARAM_DATE_TIME_DURATION(d) { \
		zend_object *__##d; \
		Z_PARAM_OBJ_OF_CLASS(__##d, php_date_ce_time_duration); \
		d = php_date_time_duration_from_obj(__##d); \
	}

// form ext/date/php_time.c @ 5f9eb6db8abd71c5226bf1142fe0752f6405719d

static zend_class_entry *php_date_ce_time_duration;
static zend_class_entry *php_date_ce_time_timeexception;

static zend_object_handlers time_duration_object_handlers;

// from ext/date/time_arginfo.h @ 00cc4fe03fbfe0e5ea5f3086c1efccbdb94a77e5

ZEND_BEGIN_ARG_INFO_EX(arginfo_class_Time_Duration___construct, 0, 0, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Time_Duration___unserialize, 0, 1, IS_VOID, 0)
    ZEND_ARG_TYPE_INFO(0, data, IS_ARRAY, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_OBJ_INFO_EX(arginfo_class_Time_Duration_fromSeconds, 0, 1, Time\\Duration, 0)
    ZEND_ARG_TYPE_INFO(0, seconds, IS_LONG, 0)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, nanoseconds, IS_LONG, 0, "0")
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_OBJ_INFO_EX(arginfo_class_Time_Duration_fromNanoseconds, 0, 1, Time\\Duration, 0)
    ZEND_ARG_TYPE_INFO(0, nanoseconds, IS_LONG, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_OBJ_INFO_EX(arginfo_class_Time_Duration_fromMicroseconds, 0, 1, Time\\Duration, 0)
    ZEND_ARG_TYPE_INFO(0, microseconds, IS_LONG, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_OBJ_INFO_EX(arginfo_class_Time_Duration_fromMilliseconds, 0, 1, Time\\Duration, 0)
    ZEND_ARG_TYPE_INFO(0, milliseconds, IS_LONG, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_OBJ_INFO_EX(arginfo_class_Time_Duration_fromMinutes, 0, 1, Time\\Duration, 0)
    ZEND_ARG_TYPE_INFO(0, minutes, IS_LONG, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_OBJ_INFO_EX(arginfo_class_Time_Duration_fromHours, 0, 1, Time\\Duration, 0)
    ZEND_ARG_TYPE_INFO(0, hours, IS_LONG, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_OBJ_INFO_EX(arginfo_class_Time_Duration_fromIso8601DurationString, 0, 1, Time\\Duration, 0)
    ZEND_ARG_TYPE_INFO(0, specification, IS_STRING, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_OBJ_INFO_EX(arginfo_class_Time_Duration_negate, 0, 0, Time\\Duration, 0)
ZEND_END_ARG_INFO()

#define arginfo_class_Time_Duration_absolute arginfo_class_Time_Duration_negate

ZEND_BEGIN_ARG_WITH_RETURN_OBJ_INFO_EX(arginfo_class_Time_Duration_add, 0, 1, Time\\Duration, 0)
    ZEND_ARG_OBJ_INFO(0, duration, Time\\Duration, 0)
ZEND_END_ARG_INFO()

#define arginfo_class_Time_Duration_sub arginfo_class_Time_Duration_add

ZEND_BEGIN_ARG_WITH_RETURN_OBJ_INFO_EX(arginfo_class_Time_Duration_multiplyBy, 0, 1, Time\\Duration, 0)
    ZEND_ARG_TYPE_INFO(0, factor, IS_LONG, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_OBJ_INFO_EX(arginfo_class_Time_Duration_divideBy, 0, 1, Time\\Duration, 0)
    ZEND_ARG_TYPE_INFO(0, divisor, IS_LONG, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Time_Duration_compare, 0, 2, IS_LONG, 0)
    ZEND_ARG_OBJ_INFO(0, a, Time\\Duration, 0)
    ZEND_ARG_OBJ_INFO(0, b, Time\\Duration, 0)
ZEND_END_ARG_INFO()


// from ext/date/time_duration.c @ 5a37f6d6c1dc79f5baa94b152001a9806f436395

#define NANOS_IN_SEC 1000000000
#define NANOS_IN_MICRO 1000
#define MICROS_IN_SEC 1000000
#define NANOS_IN_MILLI 1000000
#define MILLIS_IN_SEC 1000

static_assert(NANOS_IN_MICRO * MICROS_IN_SEC == NANOS_IN_SEC, "");
static_assert(NANOS_IN_MILLI * MILLIS_IN_SEC == NANOS_IN_SEC, "");

#define Z_PARAM_ULONG(l) { \
        zend_long __##l; \
        Z_PARAM_LONG(__##l); \
        if (__##l < 0) { \
            zend_argument_value_error(_i, "must be greater than or equal to 0"); \
            RETURN_THROWS(); \
            break; \
        } \
        l = __##l; \
    }

ZEND_COLD static void throw_out_of_range_exception(void)
{
#if SIZEOF_ZEND_LONG != 4
    zend_throw_exception(php_date_ce_time_timeexception, "The maximum representable range is 9_223_372_035 seconds (roughly 292 years)", 0);
#else
    zend_throw_exception(php_date_ce_time_timeexception, "The maximum representable range is 2_147_483_647 seconds (roughly 68 years)", 0);
#endif
}

ZEND_COLD static void throw_timelib_error(int error)
{
    switch (error) {
        case TIMELIB_ERROR_SECONDS_OUT_OF_RANGE:
            throw_out_of_range_exception();
            break;
        case TIMELIB_ERROR_DIVISION_BY_ZERO:
            zend_throw_exception_ex(zend_ce_division_by_zero_error, 0, "Division by zero");
            break;
        /* we donot implement this now */
        /*
        case TIMELIB_ERROR_ISO8601_DURATION_PARSE_FAILURE:
        case TIMELIB_ERROR_DURATION_MISSING_PERIOD:
        case TIMELIB_ERROR_DURATION_ONLY_PERIOD_ALLOWED:
        case TIMELIB_ERROR_DURATION_DAYS_FOUND:
            zend_throw_exception(php_date_ce_time_timeexception, timelib_get_error_message(error), 0);
            break;
        */
        /* expand to avoid call to timelib_get_error_message */
        /*
        default:
            zend_throw_exception_ex(php_date_ce_time_timeexception, 0, "Failed to create a Time\\Duration: %s", timelib_get_error_message(error));
            break;
        */
        case TIMELIB_ERROR_NANOSECONDS_OUT_OF_RANGE:
            zend_throw_exception_ex(php_date_ce_time_timeexception, 0,
                "Failed to create a Time\\Duration: %s", "Nanoseconds value out of range");
            break;
        case TIMELIB_ERROR_OVERFLOW:
            zend_throw_exception_ex(php_date_ce_time_timeexception, 0,
                "Failed to create a Time\\Duration: %s", "Integer Overflow");
            break;
        default:
            zend_throw_exception(php_date_ce_time_timeexception,
                "Failed to create a Time\\Duration: Unknown error code", 0);
            break;
    }
}

static inline php_date_time_duration *create_duration_shell(zval *target)
{
    object_init_ex(target, php_date_ce_time_duration);

    return Z_DATE_TIME_DURATION_P(target);
}

static inline bool duration_representable(const timelib_duration *duration)
{
    return
        /* Check if the duration would overflow the $seconds property. */
        duration->seconds <= ((uint64_t)ZEND_LONG_MAX)
        /* This constraint is an explicit part of PHP's API: It is the maximum $seconds
         * value that allows storing the entire duration as a single int64_t counting
         * nanoseconds, which might be desirable in the future when userland `int` is
         * consistently 64 bits.
         *
         * While it is currently also enforced by timelib, this might change
         * in a future version of timelib, thus we also enforce it manually. */
        && duration->seconds <= UINT64_C(9223372035);
}

static inline zend_result sync_properties(php_date_time_duration *object)
{
    if (!duration_representable(&object->duration)) {
        throw_out_of_range_exception();
        return FAILURE;
    }

    ZEND_ASSERT(Z_ISUNDEF_P(OBJ_PROP_NUM(&object->std, 0)));
    ZEND_ASSERT(Z_ISUNDEF_P(OBJ_PROP_NUM(&object->std, 1)));
    ZEND_ASSERT(Z_ISUNDEF_P(OBJ_PROP_NUM(&object->std, 2)));

    ZVAL_LONG(OBJ_PROP_NUM(&object->std, 0), object->duration.seconds);
#ifndef IS_PROP_REINITABLE
#define IS_PROP_REINITABLE 0
#endif
    Z_PROP_FLAG_P(OBJ_PROP_NUM(&object->std, 0)) &= ~(IS_PROP_UNINIT|IS_PROP_REINITABLE);
    ZVAL_LONG(OBJ_PROP_NUM(&object->std, 1), object->duration.nanoseconds);
    Z_PROP_FLAG_P(OBJ_PROP_NUM(&object->std, 1)) &= ~(IS_PROP_UNINIT|IS_PROP_REINITABLE);
    ZVAL_BOOL(OBJ_PROP_NUM(&object->std, 2), object->duration.negative);
    Z_PROP_FLAG_P(OBJ_PROP_NUM(&object->std, 2)) &= ~(IS_PROP_UNINIT|IS_PROP_REINITABLE);
#undef IS_PROP_REINITABLE

    return SUCCESS;
}

static zend_result php_date_time_duration_create(zval *target, zend_ulong seconds, zend_ulong nanoseconds)
{
    ZEND_ASSERT(nanoseconds < NANOS_IN_SEC);

    if (EXPECTED(DATEG(duration_cache))) {
        php_date_time_duration *cached = php_date_time_duration_from_obj(DATEG(duration_cache));
        ZEND_ASSERT(!cached->duration.negative);

        if (cached->duration.seconds == seconds && cached->duration.nanoseconds == nanoseconds) {
            ZVAL_OBJ_COPY(target, &cached->std);
            return SUCCESS;
        }
    }

    php_date_time_duration *obj = create_duration_shell(target);

    int error = timelib_duration_ctor_static(&obj->duration, seconds, nanoseconds, /* negative */ false);
    if (error != TIMELIB_ERROR_NO_ERROR) {
        throw_timelib_error(error);
        return FAILURE;
    }

    if (sync_properties(obj) == FAILURE) {
        return FAILURE;
    }

    /* PHP keeps running user code after the module shutdown handlers of this
     * request, for example a session save handler, and the object store is gone
     * by then. Such a caller still gets an object, it just does not become the
     * cache: nothing would own it on the next request. The globals of a worker
     * thread are already detached at that point, which the availability check
     * covers. */
    if (!cat_globals_available() || SWOW_G(runtime_state) != SWOW_RUNTIME_STATE_RUNNING) {
        return SUCCESS;
    }

    /* Publish the new object before dropping the old reference: destroying a
     * cache-only object can run user code that re-enters this factory. */
    GC_ADDREF(&obj->std);
    if (DATEG(duration_cache)) {
        zend_object *previous = DATEG(duration_cache);

        DATEG(duration_cache) = &obj->std;
        zend_object_release(previous);
    } else {
        DATEG(duration_cache) = &obj->std;
    }

    return SUCCESS;
}

PHP_METHOD(Time_Duration, __construct)
{
    zend_throw_error(NULL, "Cannot directly construct Time\\Duration, use Time\\Duration::from*() methods instead");
}

PHP_METHOD(Time_Duration, __unserialize)
{
    php_date_time_duration *duration = Z_DATE_TIME_DURATION_P(ZEND_THIS);

    HashTable *data;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_ARRAY_HT(data);
    ZEND_PARSE_PARAMETERS_END();

    /* Before PHP 8.6 the loader neither refuses a second initialization nor
     * applies the declared types, so it could change a live value. The slots
     * must still be empty, as in the core */
    if (UNEXPECTED(!Z_ISUNDEF_P(OBJ_PROP_NUM(&duration->std, 0))
        || !Z_ISUNDEF_P(OBJ_PROP_NUM(&duration->std, 1))
        || !Z_ISUNDEF_P(OBJ_PROP_NUM(&duration->std, 2)))) {
        goto fail;
    }

    object_properties_load(&duration->std, data);
    if (EG(exception)) {
        goto fail;
    }

    if (UNEXPECTED(zend_hash_num_elements(data) != 3)) {
        goto fail;
    }

    zval *seconds = OBJ_PROP_NUM(&duration->std, 0);
    zval *nanoseconds = OBJ_PROP_NUM(&duration->std, 1);
    zval *negative = OBJ_PROP_NUM(&duration->std, 2);
    if (Z_ISUNDEF_P(seconds) || Z_ISUNDEF_P(nanoseconds) || Z_ISUNDEF_P(negative)) {
        goto fail;
    }

    if (UNEXPECTED(seconds == NULL || nanoseconds == NULL || negative == NULL)
        || UNEXPECTED(Z_TYPE_P(seconds) != IS_LONG || Z_TYPE_P(nanoseconds) != IS_LONG)
        || UNEXPECTED(Z_TYPE_P(negative) != IS_TRUE && Z_TYPE_P(negative) != IS_FALSE)) {
        goto fail;
    }

    /* Verify that both properties are non-negative, since the timelib_duration_ctor_static() takes
     * unsigned. */
    if (Z_LVAL_P(seconds) < 0 || Z_LVAL_P(nanoseconds) < 0) {
        goto fail;
    }

    /* timelib_duration_ctor_static() takes a uint32_t for nanoseconds, so larger values would
     * implicitly wrap around instead of being rejected. */
    if (Z_LVAL_P(nanoseconds) >= NANOS_IN_SEC) {
        goto fail;
    }

    int error = timelib_duration_ctor_static(&duration->duration, Z_LVAL_P(seconds), Z_LVAL_P(nanoseconds), Z_TYPE_P(negative) == IS_TRUE);
    if (error != TIMELIB_ERROR_NO_ERROR) {
        throw_timelib_error(error);
        goto fail;
    }

    if (!duration_representable(&duration->duration)) {
        throw_out_of_range_exception();
        goto fail;
    }

    if ((Z_TYPE_P(negative) == IS_TRUE) != duration->duration.negative) {
        goto fail;
    }

    return;

 fail:

    /* If an exception is already active (e.g. for unrepresentable durations) it will be wrapped for
     * uniform exceptions thrown from unserialization handlers, but to still provide additional
     * context for a human reader. */
    zend_throw_exception_ex(NULL, 0, "Invalid serialization data for %s object", ZSTR_VAL(duration->std.ce->name));
    RETURN_THROWS();
}

PHP_METHOD(Time_Duration, fromSeconds)
{
    zend_ulong seconds;
    zend_ulong nanoseconds = 0;

    ZEND_PARSE_PARAMETERS_START(1, 2)
        Z_PARAM_ULONG(seconds);
        Z_PARAM_OPTIONAL;
        Z_PARAM_ULONG(nanoseconds);
    ZEND_PARSE_PARAMETERS_END();

    if (nanoseconds >= NANOS_IN_SEC) {
        zend_argument_value_error(2, "must be less than 1_000_000_000");
        RETURN_THROWS();
    }

    if (php_date_time_duration_create(return_value, seconds, nanoseconds) == FAILURE) {
        RETURN_THROWS();
    }
}

PHP_METHOD(Time_Duration, fromNanoseconds)
{
    zend_ulong nanoseconds;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_ULONG(nanoseconds);
    ZEND_PARSE_PARAMETERS_END();

    zend_ulong seconds = nanoseconds / NANOS_IN_SEC;
    nanoseconds %= NANOS_IN_SEC;

    if (php_date_time_duration_create(return_value, seconds, nanoseconds) == FAILURE) {
        RETURN_THROWS();
    }
}

PHP_METHOD(Time_Duration, fromMicroseconds)
{
    zend_ulong microseconds;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_ULONG(microseconds);
    ZEND_PARSE_PARAMETERS_END();

    zend_ulong seconds = microseconds / MICROS_IN_SEC;
    zend_ulong nanoseconds = (microseconds % MICROS_IN_SEC) * NANOS_IN_MICRO;

    if (php_date_time_duration_create(return_value, seconds, nanoseconds) == FAILURE) {
        RETURN_THROWS();
    }
}

PHP_METHOD(Time_Duration, fromMilliseconds)
{
    zend_ulong milliseconds;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_ULONG(milliseconds);
    ZEND_PARSE_PARAMETERS_END();

    zend_ulong seconds = milliseconds / MILLIS_IN_SEC;
    zend_ulong nanoseconds = (milliseconds % MILLIS_IN_SEC) * NANOS_IN_MILLI;

    if (php_date_time_duration_create(return_value, seconds, nanoseconds) == FAILURE) {
        RETURN_THROWS();
    }
}

PHP_METHOD(Time_Duration, fromMinutes)
{
    zend_ulong minutes;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_ULONG(minutes);
    ZEND_PARSE_PARAMETERS_END();

    if (minutes > (ZEND_ULONG_MAX / 60)) {
        throw_out_of_range_exception();
        RETURN_THROWS();
    }

    if (php_date_time_duration_create(return_value, minutes * 60, /* nanoseconds */ 0) == FAILURE) {
        RETURN_THROWS();
    }
}

PHP_METHOD(Time_Duration, fromHours)
{
    zend_ulong hours;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_ULONG(hours);
    ZEND_PARSE_PARAMETERS_END();

    if (hours > (ZEND_ULONG_MAX / 3600)) {
        throw_out_of_range_exception();
        RETURN_THROWS();
    }

    if (php_date_time_duration_create(return_value, hours * 3600, /* nanoseconds */ 0) == FAILURE) {
        RETURN_THROWS();
    }
}

PHP_METHOD(Time_Duration, fromIso8601DurationString)
{
    zend_string *specification;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_STR(specification);
    ZEND_PARSE_PARAMETERS_END();

    zend_throw_exception(php_date_ce_time_timeexception,
        "Time\\Duration::fromIso8601DurationString() is not available on this PHP version", 0);

    RETURN_THROWS();
}

PHP_METHOD(Time_Duration, negate)
{
    const php_date_time_duration *original = Z_DATE_TIME_DURATION_P(ZEND_THIS);

    ZEND_PARSE_PARAMETERS_NONE();

    php_date_time_duration *new = create_duration_shell(return_value);

    int error = timelib_duration_negate_static(&new->duration, &original->duration);
    if (error != TIMELIB_ERROR_NO_ERROR) {
        throw_timelib_error(error);
        RETURN_THROWS();
    }

    if (sync_properties(new) == FAILURE) {
        RETURN_THROWS();
    }
}

PHP_METHOD(Time_Duration, absolute)
{
    const php_date_time_duration *original = Z_DATE_TIME_DURATION_P(ZEND_THIS);

    ZEND_PARSE_PARAMETERS_NONE();

    if (!original->duration.negative) {
        RETURN_COPY(ZEND_THIS);
    }

    if (php_date_time_duration_create(return_value, original->duration.seconds, original->duration.nanoseconds) == FAILURE) {
        RETURN_THROWS();
    }
}

PHP_METHOD(Time_Duration, add)
{
    const php_date_time_duration *original = Z_DATE_TIME_DURATION_P(ZEND_THIS);

    const php_date_time_duration *additional;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_DATE_TIME_DURATION(additional);
    ZEND_PARSE_PARAMETERS_END();

    php_date_time_duration *new = create_duration_shell(return_value);

    int error = timelib_duration_add_static(&new->duration, &original->duration, &additional->duration);
    if (error != TIMELIB_ERROR_NO_ERROR) {
        throw_timelib_error(error);
        RETURN_THROWS();
    }

    if (sync_properties(new) == FAILURE) {
        RETURN_THROWS();
    }
}

PHP_METHOD(Time_Duration, sub)
{
    const php_date_time_duration *original = Z_DATE_TIME_DURATION_P(ZEND_THIS);

    const php_date_time_duration *minus;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_DATE_TIME_DURATION(minus);
    ZEND_PARSE_PARAMETERS_END();

    php_date_time_duration *new = create_duration_shell(return_value);

    int error = timelib_duration_sub_static(&new->duration, &original->duration, &minus->duration);
    if (error != TIMELIB_ERROR_NO_ERROR) {
        throw_timelib_error(error);
        RETURN_THROWS();
    }

    if (sync_properties(new) == FAILURE) {
        RETURN_THROWS();
    }
}

PHP_METHOD(Time_Duration, multiplyBy)
{
    const php_date_time_duration *original = Z_DATE_TIME_DURATION_P(ZEND_THIS);

    zend_ulong factor;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_ULONG(factor);
    ZEND_PARSE_PARAMETERS_END();

    php_date_time_duration *new = create_duration_shell(return_value);

    int error = timelib_duration_mul_static(&new->duration, &original->duration, factor);
    if (error != TIMELIB_ERROR_NO_ERROR) {
        throw_timelib_error(error);
        RETURN_THROWS();
    }

    if (sync_properties(new) == FAILURE) {
        RETURN_THROWS();
    }
}

PHP_METHOD(Time_Duration, divideBy)
{
    const php_date_time_duration *original = Z_DATE_TIME_DURATION_P(ZEND_THIS);

    zend_ulong divisor;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_ULONG(divisor);
    ZEND_PARSE_PARAMETERS_END();

    php_date_time_duration *new = create_duration_shell(return_value);

    int error = timelib_duration_div_static(&new->duration, &original->duration, divisor);
    if (error != TIMELIB_ERROR_NO_ERROR) {
        throw_timelib_error(error);
        RETURN_THROWS();
    }

    if (sync_properties(new) == FAILURE) {
        RETURN_THROWS();
    }
}

PHP_METHOD(Time_Duration, compare)
{
    const php_date_time_duration *a;
    const php_date_time_duration *b;

    ZEND_PARSE_PARAMETERS_START(2, 2)
        Z_PARAM_DATE_TIME_DURATION(a);
        Z_PARAM_DATE_TIME_DURATION(b);
    ZEND_PARSE_PARAMETERS_END();

    RETURN_LONG(timelib_duration_compare(&a->duration, &b->duration));
}

// form ext/date/php_time.c @ 5f9eb6db8abd71c5226bf1142fe0752f6405719d

/* Before PHP 8.6 a class without this handler makes unserialize() of the C:
 * format build an instance with uninitialized properties, which the core
 * refuses. Refusing it here keeps the class in one shape. */
static int time_duration_object_unserialize(
    zval *object, zend_class_entry *ce, const unsigned char *buf, size_t buf_len, zend_unserialize_data *data)
{
    (void) object;
    (void) ce;
    (void) buf;
    (void) buf_len;
    (void) data;

    return FAILURE;
}

static zend_object *time_duration_object_create(zend_class_entry *ce)
{
    php_date_time_duration *obj = zend_object_alloc(sizeof(*obj), ce);

    zend_object_std_init(&obj->std, ce);
    object_properties_init(&obj->std, ce);

    timelib_duration_ctor_static(&obj->duration, /* seconds */ 0, /* nanoseconds */ 0, /* negative */ false);
#if PHP_VERSION_ID < 80300
    obj->std.handlers = &time_duration_object_handlers;
#endif

    return &obj->std;
}

static zend_object *time_duration_object_clone(zend_object *object)
{
    const php_date_time_duration *obj = php_date_time_duration_from_obj(object);

    php_date_time_duration *new_obj = php_date_time_duration_from_obj(object->ce->create_object(object->ce));

    new_obj->duration = obj->duration;
    zend_objects_clone_members(&new_obj->std, (zend_object *)&obj->std);

    return &new_obj->std;
}


static int time_duration_object_compare(zval *a, zval *b)
{
    ZEND_COMPARE_OBJECTS_FALLBACK(a, b);

    return timelib_duration_compare(&Z_DATE_TIME_DURATION_P(a)->duration, &Z_DATE_TIME_DURATION_P(b)->duration);
}

// from ext/date/time_duration_arginfo.h @ 00cc4fe03fbfe0e5ea5f3086c1efccbdb94a77e5

static const zend_function_entry class_Time_Duration_methods[] = {
    ZEND_ME(Time_Duration, __construct, arginfo_class_Time_Duration___construct, ZEND_ACC_PRIVATE)
    ZEND_ME(Time_Duration, __unserialize, arginfo_class_Time_Duration___unserialize, ZEND_ACC_PUBLIC)
    ZEND_ME(Time_Duration, fromSeconds, arginfo_class_Time_Duration_fromSeconds, ZEND_ACC_PUBLIC|ZEND_ACC_STATIC)
    ZEND_ME(Time_Duration, fromNanoseconds, arginfo_class_Time_Duration_fromNanoseconds, ZEND_ACC_PUBLIC|ZEND_ACC_STATIC)
    ZEND_ME(Time_Duration, fromMicroseconds, arginfo_class_Time_Duration_fromMicroseconds, ZEND_ACC_PUBLIC|ZEND_ACC_STATIC)
    ZEND_ME(Time_Duration, fromMilliseconds, arginfo_class_Time_Duration_fromMilliseconds, ZEND_ACC_PUBLIC|ZEND_ACC_STATIC)
    ZEND_ME(Time_Duration, fromMinutes, arginfo_class_Time_Duration_fromMinutes, ZEND_ACC_PUBLIC|ZEND_ACC_STATIC)
    ZEND_ME(Time_Duration, fromHours, arginfo_class_Time_Duration_fromHours, ZEND_ACC_PUBLIC|ZEND_ACC_STATIC)
    ZEND_ME(Time_Duration, fromIso8601DurationString, arginfo_class_Time_Duration_fromIso8601DurationString, ZEND_ACC_PUBLIC|ZEND_ACC_STATIC)
    ZEND_ME(Time_Duration, negate, arginfo_class_Time_Duration_negate, ZEND_ACC_PUBLIC)
    ZEND_ME(Time_Duration, absolute, arginfo_class_Time_Duration_absolute, ZEND_ACC_PUBLIC)
    ZEND_ME(Time_Duration, add, arginfo_class_Time_Duration_add, ZEND_ACC_PUBLIC)
    ZEND_ME(Time_Duration, sub, arginfo_class_Time_Duration_sub, ZEND_ACC_PUBLIC)
    ZEND_ME(Time_Duration, multiplyBy, arginfo_class_Time_Duration_multiplyBy, ZEND_ACC_PUBLIC)
    ZEND_ME(Time_Duration, divideBy, arginfo_class_Time_Duration_divideBy, ZEND_ACC_PUBLIC)
    ZEND_ME(Time_Duration, compare, arginfo_class_Time_Duration_compare, ZEND_ACC_PUBLIC|ZEND_ACC_STATIC)
    ZEND_FE_END
};

static void swow_duration_declare_readonly_property(zend_class_entry *ce, const char *name, uint32_t type_mask)
{
    zval default_value;
    zend_string *name_str = zend_string_init(name, strlen(name), 1);

    ZVAL_UNDEF(&default_value);
    zend_declare_typed_property(
        ce, name_str, &default_value, ZEND_ACC_PUBLIC |
#ifdef ZEND_ACC_READONLY
        ZEND_ACC_READONLY
#else
        0
#endif
        , NULL, (zend_type) ZEND_TYPE_INIT_MASK(type_mask)
    );

    zend_string_release(name_str);
}

zend_result swow_time_duration_module_init(INIT_FUNC_ARGS)
{
    zend_class_entry _ce;

    CAT_GLOBALS_REGISTER(swow_time_duration);

    INIT_CLASS_ENTRY(_ce, "Time\\TimeException", NULL);
    php_date_ce_time_timeexception = zend_register_internal_class_ex(&_ce, zend_ce_exception);
    if (UNEXPECTED(php_date_ce_time_timeexception == NULL)) {
        return FAILURE;
    }
    php_date_ce_time_timeexception->ce_flags |= ZEND_ACC_NO_DYNAMIC_PROPERTIES;

    INIT_CLASS_ENTRY(_ce, "Time\\Duration", class_Time_Duration_methods);
    php_date_ce_time_duration = zend_register_internal_class_ex(&_ce, NULL);
    if (UNEXPECTED(php_date_ce_time_duration == NULL)) {
        return FAILURE;
    }
    php_date_ce_time_duration->ce_flags |= ZEND_ACC_FINAL | ZEND_ACC_NO_DYNAMIC_PROPERTIES;
#ifdef ZEND_ACC_READONLY_CLASS
    php_date_ce_time_duration->ce_flags |= ZEND_ACC_READONLY_CLASS;
#endif
    php_date_ce_time_duration->create_object = time_duration_object_create;

    memcpy(&time_duration_object_handlers, zend_get_std_object_handlers(), sizeof(zend_object_handlers));
    time_duration_object_handlers.offset = (int) offsetof(php_date_time_duration, std);
    time_duration_object_handlers.clone_obj = time_duration_object_clone;
    time_duration_object_handlers.compare = time_duration_object_compare;
#if PHP_VERSION_ID >= 80300
    php_date_ce_time_duration->default_object_handlers = &time_duration_object_handlers;
#endif
    php_date_ce_time_duration->unserialize = time_duration_object_unserialize;

    swow_duration_declare_readonly_property(php_date_ce_time_duration, "seconds", MAY_BE_LONG);
    swow_duration_declare_readonly_property(php_date_ce_time_duration, "nanoseconds", MAY_BE_LONG);
    swow_duration_declare_readonly_property(php_date_ce_time_duration, "negative", MAY_BE_BOOL);

    return SUCCESS;
}

zend_result swow_time_duration_module_shutdown(SHUTDOWN_FUNC_ARGS)
{
    CAT_GLOBALS_UNREGISTER(swow_time_duration);

    return SUCCESS;
}

zend_result swow_time_duration_runtime_init(INIT_FUNC_ARGS)
{
    /* TSRM leaves the storage of a thread created after MINIT uninitialized, so
     * the slot has to start empty in every request */
    DATEG(duration_cache) = NULL;

    return SUCCESS;
}

zend_result swow_time_duration_runtime_shutdown(SHUTDOWN_FUNC_ARGS)
{
    /* The cached object belongs to this request, which the executor frees right
     * after the module shutdown handlers, so the reference goes now. */
    if (DATEG(duration_cache)) {
        zend_object_release(DATEG(duration_cache));
        DATEG(duration_cache) = NULL;
    }

    return SUCCESS;
}

#else /* PHP_VERSION_ID < 80600 */

/* PHP 8.6 ships the class, so there is nothing to register */
zend_result swow_time_duration_module_init(INIT_FUNC_ARGS)
{
    return SUCCESS;
}

zend_result swow_time_duration_module_shutdown(SHUTDOWN_FUNC_ARGS)
{
    return SUCCESS;
}

zend_result swow_time_duration_runtime_init(INIT_FUNC_ARGS)
{
    return SUCCESS;
}

zend_result swow_time_duration_runtime_shutdown(SHUTDOWN_FUNC_ARGS)
{
    return SUCCESS;
}

#endif /* PHP_VERSION_ID < 80600 */
