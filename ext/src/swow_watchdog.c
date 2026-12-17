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

#include "swow_watchdog.h"

#include "swow_debug.h"    /* for trace functions */
#include "cat_time.h"      /* for time_wait() */

#include "zend_generators.h" /* for zend_generator_check_placeholder_frame() */

SWOW_API zend_class_entry *swow_watchdog_ce;

SWOW_API zend_class_entry *swow_watchdog_exception_ce;

static swow_interrupt_function_t original_zend_interrupt_function = NULL;

/* Capture the current execution location. This runs on the watched thread, so
 * walking the execute stack is safe here; the watchdog thread only reads the
 * resulting text. */
SWOW_API void swow_watchdog_capture_execute_location(swow_watchdog_t *s_watchdog)
{
    zend_execute_data *execute_data = EG(current_execute_data);
    const char *filename = NULL;
    uint32_t lineno = 0;
    const char *function_name = NULL;
    const char *class_name = NULL;
    char line[sizeof(s_watchdog->location)];
    int length;

    for (zend_execute_data *frame = execute_data; frame != NULL; frame = frame->prev_execute_data) {
        zend_function *func = frame->func;
        if (func == NULL || !ZEND_USER_CODE(func->common.type)) {
            continue;
        }
        const zend_op *opline = frame->opline;
        if (opline == NULL || func->op_array.filename == NULL) {
            continue;
        }
        filename = ZSTR_VAL(func->op_array.filename);
        lineno = opline->lineno;
        if (func->common.function_name != NULL) {
            function_name = ZSTR_VAL(func->common.function_name);
            if (func->common.scope != NULL && func->common.scope->name != NULL) {
                class_name = ZSTR_VAL(func->common.scope->name);
            }
        }
        break;
    }

    if (filename == NULL) {
        length = snprintf(line, sizeof(line), "unknown location");
    } else if (function_name == NULL) {
        length = snprintf(line, sizeof(line), "%s:%u", filename, lineno);
    } else if (class_name == NULL) {
        length = snprintf(line, sizeof(line), "%s() at %s:%u", function_name, filename, lineno);
    } else {
        length = snprintf(line, sizeof(line), "%s::%s() at %s:%u", class_name, function_name, filename, lineno);
    }
    if (length < 0) {
        return;
    }
    if ((size_t) length >= sizeof(line)) {
        length = (int) sizeof(line) - 1;
    }

    cat_coroutine_t *current_coroutine = CAT_COROUTINE_G(current);
    cat_atomic_bool_store(&s_watchdog->has_current_coroutine, current_coroutine != NULL);
    cat_atomic_uint64_store(&s_watchdog->current_coroutine_id, current_coroutine != NULL ? current_coroutine->id : 0);
    cat_atomic_uint32_store(&s_watchdog->coroutine_count, CAT_COROUTINE_G(count));
    uv_mutex_lock(&s_watchdog->location_mutex);
    memcpy(s_watchdog->location, line, (size_t) length);
    s_watchdog->location[length] = '\0';
    uv_mutex_unlock(&s_watchdog->location_mutex);
}

static cat_bool_t swow_watchdog_read_execute_location(swow_watchdog_t *s_watchdog, char *buffer, size_t size)
{
    uv_mutex_lock(&s_watchdog->location_mutex);
    memcpy(buffer, s_watchdog->location, size);
    uv_mutex_unlock(&s_watchdog->location_mutex);
    buffer[size - 1] = '\0';
    return buffer[0] != '\0';
}

SWOW_API void swow_watchdog_alert_standard(cat_watchdog_t *watchdog)
{
    swow_watchdog_t *s_watchdog = swow_watchdog_get_from_handle(watchdog);
    cat_bool_t vm_interrupted;

    // CPU starvation (and we should try to schedule the coroutine)

    vm_interrupted = cat_atomic_bool_exchange(&s_watchdog->vm_interrupted, cat_false);
    swow_atomic_bool_store(s_watchdog->vm_interrupt_ptr, 1);

    if (
        watchdog->alert_count > 1 &&
        vm_interrupted == 0 /* interrupt maybe failed */
    ) {
        if (
            watchdog->threshold > 0 && /* blocking time is greater than syscall threshold */
            ((cat_timeout_t) (watchdog->quantum * watchdog->alert_count)) > watchdog->threshold
        ) {
            /* Syscall blocking
             * CPU starvation is also possible,
             * the machine performance is too bad (such as mine),
             * VM has not interrupted yet */

            /* The watched thread captured its location; this thread only reads
             * the captured text, never the execute stack itself */
            char location[sizeof(s_watchdog->location)];
            cat_bool_t has_location = swow_watchdog_read_execute_location(
                s_watchdog,
                location,
                sizeof(location)
            );
            cat_bool_t has_current_coroutine = cat_atomic_bool_load(&s_watchdog->has_current_coroutine);
            cat_coroutine_id_t current_coroutine_id = cat_atomic_uint64_load(&s_watchdog->current_coroutine_id);
            cat_coroutine_count_t coroutine_count = cat_atomic_uint32_load(&s_watchdog->coroutine_count);

            /* Output standard warning first */
            cat_watchdog_alert_standard(watchdog);

            /* Output detailed location info for debugging */
            if (has_current_coroutine) {
                fprintf(stderr,
                    "         Coroutine: #" CAT_COROUTINE_ID_FMT " (total: " CAT_COROUTINE_COUNT_FMT ")\n",
                    current_coroutine_id, coroutine_count);
            }

            if (has_location && location[0] != '\0') {
                fprintf(stderr, "         Location: %s\n", location);
            } else {
                fprintf(stderr, "         Unable to read execute location (coroutine may be idle or in C extension)\n");
            }

            /* Set flag to trigger user callback when syscall returns and VM resumes */
            cat_atomic_bool_store(&s_watchdog->syscall_blocked, cat_true);
        }
    }
}

/* Check if execution context is safe for functions that access call stack (like debug_backtrace)
 * Returns true if safe, false if execution context is incomplete (e.g., just returned from FFI call) */
static cat_bool_t swow_watchdog_is_backtrace_safe(void)
{
    zend_execute_data *call = EG(current_execute_data);

    if (!call) {
        return cat_false;
    }

    /* Check a few frames to ensure func pointers are valid
     * This prevents assertion failure in zend_fetch_debug_backtrace when
     * returning from FFI calls where execute_data->func may be NULL */
    int check_depth = 0;
    while (call && check_depth < 3) {
        if (!call->func) {
            /* Check if this is a generator placeholder frame */
            zend_execute_data *checked = zend_generator_check_placeholder_frame(call);
            if (!checked->func) {
                /* Not a generator frame and func is still NULL - unsafe for backtrace */
                return cat_false;
            }
        }

        call = call->prev_execute_data;
        check_depth++;
    }

    return cat_true;
}

/* Call user alerter with blocking type parameter */
static void swow_watchdog_call_alerter(swow_watchdog_t *s_watchdog, const char *blocking_type, cat_bool_t is_delayed)
{
    if (!swow_fcall_storage_is_available(&s_watchdog->alerter)) {
        return;
    }

    /* Print hint for delayed syscall alerter callback */
    if (is_delayed) {
        fprintf(stderr, "Notice: <Watchdog> Alerter callback invoked at nearest safe execution point (not at exact blocking location)\n");
    }

    zend_fcall_info fci = empty_fcall_info;
    swow_fcall_storage_t local_alerter;
    swow_atomic_bool *vm_interrupt_ptr = s_watchdog->vm_interrupt_ptr;
    zval retval, z_type, z_alerter_ptr;

    ZVAL_UNDEF(&retval);
    /* Clone the callable storage and any trampoline handler locally because the
     * callback may fire multiple times or stop the watchdog mid-invocation */
    ZVAL_PTR(&z_alerter_ptr, &s_watchdog->alerter);
    if (UNEXPECTED(!swow_fcall_storage_create(&local_alerter, &z_alerter_ptr))) {
        return;
    }
    fci.size = sizeof(fci);
    fci.param_count = 1;
    fci.params = &z_type;
    fci.retval = &retval;

    ZVAL_STRING(&z_type, blocking_type);

    /* Save and clear vm_interrupt to prevent being triggered again in PHP alerter function */
    bool original_vm_interrupt = swow_atomic_bool_exchange(vm_interrupt_ptr, 0);

    (void) swow_call_function_anyway(&fci, &local_alerter.fcc);

    /* Restore original vm_interrupt value when it was set before the callback */
    if (original_vm_interrupt) {
        swow_atomic_bool_store(vm_interrupt_ptr, 1);
    }

    swow_fcall_storage_release(&local_alerter);
    zval_ptr_dtor(&retval);
    zval_ptr_dtor(&z_type);
}

static void swow_watchdog_interrupt_function(zend_execute_data *execute_data)
{
    if (cat_watchdog_is_running()) {
        swow_watchdog_t *s_watchdog = swow_watchdog_get_current();
        cat_watchdog_t *watchdog = &s_watchdog->watchdog;

        /* Check if syscall blocking was detected and VM just resumed */
        if (cat_atomic_bool_load(&s_watchdog->syscall_blocked)) {
            /* Syscall blocking detected, check if execution context is safe for alerter callback */
            if (swow_watchdog_is_backtrace_safe()) {
                /* Execution context is now safe, clear flag and call user alerter */
                cat_atomic_bool_store(&s_watchdog->syscall_blocked, cat_false);
                swow_watchdog_call_alerter(s_watchdog, SWOW_WATCHDOG_BLOCKING_TYPE_SYSCALL, cat_true);
                goto _end;
            } else {
                /* Execution context still incomplete (e.g., just returned from FFI),
                 * keep flag set and trigger another interrupt to retry later */
                swow_atomic_bool_store(s_watchdog->vm_interrupt_ptr, 1);
                goto _end;
            }
        }

        cat_atomic_bool_store(&s_watchdog->vm_interrupted, cat_true);
        swow_watchdog_capture_execute_location(s_watchdog);
        /* re-check if current switches still equal to last_switches  */
        if (CAT_COROUTINE_G(switches) == watchdog->last_switches) {
            /* CPU blocking detected */
            if (!swow_fcall_storage_is_available(&s_watchdog->alerter)) {
                /* No user alerter, use default delay scheduling */
                if (
                    !cat_time_wait(s_watchdog->delay) &&
                    cat_get_last_error_code() != CAT_ETIMEDOUT
                ) {
                    CAT_CORE_ERROR_WITH_LAST(WATCH_DOG, "Watchdog interrupt schedule failed");
                }
            } else {
                /* Call user alerter with CPU blocking type */
                swow_watchdog_call_alerter(s_watchdog, SWOW_WATCHDOG_BLOCKING_TYPE_CPU, cat_false);
            }
        }
    }

_end:
    if (original_zend_interrupt_function != NULL) {
        original_zend_interrupt_function(execute_data);
    }
}

SWOW_API cat_bool_t swow_watchdog_run(cat_timeout_t quantum, cat_timeout_t threshold, zval *z_alerter)
{
    swow_watchdog_t *s_watchdog;
    swow_fcall_storage_t alerter;
    cat_timeout_t delay = 0;
    cat_bool_t ret;

    ZVAL_UNDEF(&alerter.z_callable);
    alerter.fcc = empty_fcall_info_cache;

    if (z_alerter != NULL) {
        ZVAL_DEREF(z_alerter);
        switch (Z_TYPE_P(z_alerter)) {
            case IS_NULL:
            case IS_LONG:
            case IS_DOUBLE:
                delay = zval_get_long(z_alerter);
                break;
            default:
                if (!swow_fcall_storage_create(&alerter, z_alerter)) {
                    cat_update_last_error_with_previous("Watchdog alerter must be numeric or callable");
                    return cat_false;
                }
                break;
        }
    }

    s_watchdog = (swow_watchdog_t *) emalloc(sizeof(*s_watchdog));
    if (uv_mutex_init(&s_watchdog->location_mutex) != 0) {
        if (swow_fcall_storage_is_available(&alerter)) {
            swow_fcall_storage_release(&alerter);
        }
        efree(s_watchdog);
        cat_update_last_error_of_syscall("Watchdog location mutex init failed");
        return cat_false;
    }
    cat_atomic_bool_init(&s_watchdog->vm_interrupted, cat_false);
    s_watchdog->vm_interrupt_ptr = &EG(vm_interrupt);
    s_watchdog->location[0] = '\0';
    cat_atomic_bool_init(&s_watchdog->has_current_coroutine, cat_false);
    cat_atomic_uint64_init(&s_watchdog->current_coroutine_id, 0);
    cat_atomic_uint32_init(&s_watchdog->coroutine_count, 0);
    swow_watchdog_capture_execute_location(s_watchdog);
    cat_atomic_bool_init(&s_watchdog->syscall_blocked, cat_false);
    s_watchdog->delay = delay;
    s_watchdog->alerter = alerter;

    ret = cat_watchdog_run(&s_watchdog->watchdog, quantum, threshold, swow_watchdog_alert_standard);

    if (!ret) {
        if (swow_fcall_storage_is_available(&s_watchdog->alerter)) {
            swow_fcall_storage_release(&s_watchdog->alerter);
        }
        uv_mutex_destroy(&s_watchdog->location_mutex);
        efree(s_watchdog);
        return cat_false;
    }

    return cat_true;
}

SWOW_API cat_bool_t swow_watchdog_stop(void)
{
    swow_watchdog_t *s_watchdog = swow_watchdog_get_current();
    cat_bool_t ret;

    ret = cat_watchdog_stop();

    if (!ret) {
        return cat_false;
    }

    if (swow_fcall_storage_is_available(&s_watchdog->alerter)) {
        swow_fcall_storage_release(&s_watchdog->alerter);
    }
    uv_mutex_destroy(&s_watchdog->location_mutex);
    efree(s_watchdog);

    return cat_true;
}

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Swow_Watchdog_run, 0, 0, IS_VOID, 0)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, quantum, IS_LONG, 0, "0")
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, threshold, IS_LONG, 0, "0")
    ZEND_ARG_TYPE_MASK(0, alerter, MAY_BE_CALLABLE | MAY_BE_LONG | MAY_BE_DOUBLE | MAY_BE_NULL, "null")
ZEND_END_ARG_INFO()

static PHP_METHOD(Swow_Watchdog, run)
{
    zend_long quantum = 0;
    zend_long threshold = 0;
    zval *z_alerter = NULL;
    cat_bool_t ret;

    ZEND_PARSE_PARAMETERS_START(0, 3)
        Z_PARAM_OPTIONAL
        Z_PARAM_LONG(quantum)
        Z_PARAM_LONG(threshold)
        Z_PARAM_ZVAL(z_alerter)
    ZEND_PARSE_PARAMETERS_END();

    ret = swow_watchdog_run(quantum, threshold, z_alerter);

    if (UNEXPECTED(!ret)) {
        swow_throw_exception_with_last(swow_watchdog_exception_ce);
        RETURN_THROWS();
    }
}

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Swow_Watchdog_stop, 0, 0, IS_VOID, 0)
ZEND_END_ARG_INFO()

static PHP_METHOD(Swow_Watchdog, stop)
{
    cat_bool_t ret;

    ZEND_PARSE_PARAMETERS_NONE();

    ret = swow_watchdog_stop();

    if (UNEXPECTED(!ret)) {
        swow_throw_exception_with_last(swow_watchdog_exception_ce);
        RETURN_THROWS();
    }
}

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Swow_Watchdog_isRunning, 0, 0, _IS_BOOL, 0)
ZEND_END_ARG_INFO()

static PHP_METHOD(Swow_Watchdog, isRunning)
{
    ZEND_PARSE_PARAMETERS_NONE();

    RETURN_BOOL(cat_watchdog_is_running());
}

static const zend_function_entry swow_watchdog_methods[] = {
    PHP_ME(Swow_Watchdog, run,       arginfo_class_Swow_Watchdog_run,       ZEND_ACC_STATIC | ZEND_ACC_PUBLIC)
    PHP_ME(Swow_Watchdog, stop,      arginfo_class_Swow_Watchdog_stop,      ZEND_ACC_STATIC | ZEND_ACC_PUBLIC)
    PHP_ME(Swow_Watchdog, isRunning, arginfo_class_Swow_Watchdog_isRunning, ZEND_ACC_STATIC | ZEND_ACC_PUBLIC)
    PHP_FE_END
};

zend_result swow_watchdog_module_init(INIT_FUNC_ARGS)
{
    if (!cat_watchdog_module_init()) {
        return FAILURE;
    }

    swow_watchdog_ce = swow_register_internal_class(
        "Swow\\Watchdog", NULL, swow_watchdog_methods,
        NULL, NULL, cat_false, cat_false,
        swow_create_object_deny, NULL, 0
    );

    swow_watchdog_exception_ce = swow_register_internal_class(
        "Swow\\WatchdogException", swow_exception_ce, NULL, NULL, NULL, cat_true, cat_true, NULL, NULL, 0
    );

    original_zend_interrupt_function = zend_interrupt_function;
    zend_interrupt_function = swow_watchdog_interrupt_function;

    return SUCCESS;
}

zend_result swow_watchdog_module_shutdown(INIT_FUNC_ARGS)
{
    if (zend_interrupt_function == swow_watchdog_interrupt_function) {
        zend_interrupt_function = original_zend_interrupt_function;
    }

    if (!cat_watchdog_module_shutdown()) {
        return FAILURE;
    }

    return SUCCESS;
}

zend_result swow_watchdog_runtime_init(INIT_FUNC_ARGS)
{
    if (!cat_watchdog_runtime_init()) {
        return FAILURE;
    }

    return SUCCESS;
}

zend_result swow_watchdog_runtime_shutdown(INIT_FUNC_ARGS)
{
    if (cat_watchdog_is_running() && !swow_watchdog_stop()) {
        CAT_CORE_ERROR_WITH_LAST(WATCH_DOG, "Watchdog stop failed");
    }

    if (!cat_watchdog_runtime_shutdown()) {
        return FAILURE;
    }

    return SUCCESS;
}
