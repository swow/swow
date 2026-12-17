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

#include "swow_sync.h"

#if PHP_VERSION_ID < 80300
static int (*swow_orig_gc_collect_cycles)(void) = NULL;
# ifdef ZTS
static TSRM_TLS uint32_t swow_gc_collect_depth = 0;
# else
static uint32_t swow_gc_collect_depth = 0;
# endif

static int swow_sync_gc_collect_cycles(void)
{
    int ret;

    swow_gc_collect_depth++;
    zend_try {
        ret = swow_orig_gc_collect_cycles();
    } zend_catch {
        swow_gc_collect_depth--;
        zend_bailout();
    } zend_end_try();
    swow_gc_collect_depth--;

    return ret;
}
#endif

static zend_always_inline bool swow_sync_gc_is_active(void)
{
#if PHP_VERSION_ID >= 80300
    zend_gc_status gc_status;
    zend_gc_get_status(&gc_status);
    return gc_status.active;
#else
    return swow_gc_collect_depth > 0;
#endif
}

#include "cat_time.h"

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_Swow_Sync_waitAll, 0, 0, IS_VOID, 0)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, timeout, IS_LONG, 0, "-1")
ZEND_END_ARG_INFO()

static PHP_FUNCTION(Swow_Sync_waitAll)
{
    zend_long timeout = -1;
    cat_bool_t ret;

    ZEND_PARSE_PARAMETERS_START(0, 1)
        Z_PARAM_OPTIONAL
        Z_PARAM_LONG(timeout)
    ZEND_PARSE_PARAMETERS_END();

    ret = cat_coroutine_wait_all_ex(timeout);

    if (UNEXPECTED(!ret)) {
        swow_throw_exception_with_last(swow_sync_exception_ce);
        RETURN_THROWS();
    }
}

static const zend_function_entry swow_sync_functions[] = {
    PHP_FENTRY(Swow\\Sync\\waitAll, PHP_FN(Swow_Sync_waitAll), arginfo_Swow_Sync_waitAll, 0)
    PHP_FE_END
};

SWOW_API zend_class_entry *swow_sync_wait_reference_ce;
SWOW_API zend_object_handlers swow_sync_wait_reference_handlers;

SWOW_API zend_class_entry *swow_sync_wait_group_ce;
SWOW_API zend_object_handlers swow_sync_wait_group_handlers;

SWOW_API zend_class_entry *swow_sync_exception_ce;

static zend_object *swow_sync_wait_reference_create_object(zend_class_entry *ce)
{
    swow_sync_wait_reference_t *s_wr = swow_object_alloc(swow_sync_wait_reference_t, ce, swow_sync_wait_reference_handlers);

    s_wr->waiter = NULL;

    return &s_wr->std;
}

static void swow_sync_wait_reference_defer_wake(cat_event_loop_defer_task_t *task, cat_data_t *data)
{
    swow_coroutine_t *s_coroutine = (swow_coroutine_t *) data;

    if (s_coroutine->coroutine.state == CAT_COROUTINE_STATE_WAITING) {
        swow_coroutine_schedule(s_coroutine, SYNC, "WaitReference");
    } else {
        (void) cat_event_loop_defer_task_close(task);
    }
    swow_coroutine_close(s_coroutine);
}

static void swow_sync_wait_reference_wake(swow_sync_wait_reference_t *s_wr)
{
    swow_sync_wait_reference_waiter_t *waiter = s_wr->waiter;

    if (waiter == NULL) {
        return;
    }

    s_wr->waiter = NULL;
    waiter->s_wr = NULL;
    waiter->done = cat_true;

    if (UNEXPECTED(swow_sync_gc_is_active() || cat_coroutine_switch_denied())) {
        /* Defer coroutine resumption while GC runs or switches are denied */
        GC_ADDREF(&waiter->s_coroutine->std);
        waiter->defer_task = cat_event_loop_defer_task_create(
            swow_sync_wait_reference_defer_wake,
            waiter->s_coroutine
        );
        return;
    }

    swow_coroutine_schedule(waiter->s_coroutine, SYNC, "WaitReference");
}

static void swow_sync_wait_reference_dtor_object(zend_object *object)
{
    swow_sync_wait_reference_t *s_wr = swow_sync_wait_reference_get_from_object(object);

    zend_objects_destroy_object(object);

    /* Release any parked waiter even if a subclass omits parent::__destruct() */
    swow_sync_wait_reference_wake(s_wr);
}

static void swow_sync_wait_reference_free_object(zend_object *object)
{
    swow_sync_wait_reference_t *s_wr = swow_sync_wait_reference_get_from_object(object);

    if (UNEXPECTED(s_wr->waiter != NULL)) {
        s_wr->waiter->s_wr = NULL;
        s_wr->waiter = NULL;
    }
    zend_object_std_dtor(&s_wr->std);
}

static zend_object *swow_sync_wait_group_create_object(zend_class_entry *ce)
{
    swow_sync_wait_group_t *s_wg = swow_object_alloc(swow_sync_wait_group_t, ce, swow_sync_wait_group_handlers);

    (void) cat_sync_wait_group_create(&s_wg->wg);

    return &s_wg->std;
}

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Swow_Sync_WaitReference_wait, 0, 1, IS_VOID, 0)
    ZEND_ARG_OBJ_INFO(1, ref, Swow\\Sync\\WaitReference, 0)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, timeout, IS_LONG, 0, "-1")
ZEND_END_ARG_INFO()

static PHP_METHOD(Swow_Sync_WaitReference, wait)
{
    swow_sync_wait_reference_t *s_wr;
    zval *zwr = ZEND_CALL_ARG(execute_data, 1);
    zend_object *wr;
    zend_long timeout = -1;
    cat_bool_t ret;

    ZEND_PARSE_PARAMETERS_START(1, 2)
        Z_PARAM_OBJ_OF_CLASS_EX(wr, swow_sync_wait_reference_ce, 0, 1)
        Z_PARAM_OPTIONAL
        Z_PARAM_LONG(timeout)
    ZEND_PARSE_PARAMETERS_END();

    s_wr = swow_sync_wait_reference_get_from_object(wr);
    if (UNEXPECTED(s_wr->waiter != NULL)) {
        zend_throw_error(NULL, "WaitReference can not be reused before previous wait has returned");
        RETURN_THROWS();
    }

    /* check the refcount (if we should do wait) */
    ret = GC_REFCOUNT(wr) != 1;

    /* eq to unset() */
    ZEND_TRY_ASSIGN_REF_NULL(zwr);

    if (UNEXPECTED(!Z_ISNULL_P(Z_REFVAL_P(zwr)))) {
        // assign failed
        RETURN_THROWS();
    }

    /* if object has been released, just return */
    if (UNEXPECTED(!ret)) {
        return;
    }

    swow_sync_wait_reference_waiter_t waiter = {
        .s_wr = s_wr,
        .s_coroutine = swow_coroutine_get_current(),
        .defer_task = NULL,
        .done = cat_false,
    };
    s_wr->waiter = &waiter;
    /* A signal ends the wait so that the handler is not held back, and the
     * caller cannot wait again: the reference was released above. Stay in the
     * wait instead, and take the interrupt out of the timeout it shares */
    CAT_TIME_WAIT_START() {
        do {
            ret = cat_time_wait_ex(timeout, CAT_TIME_FLAG_INTERRUPTIBLE);
        } while (!ret && cat_get_last_error_code() == CAT_EINTR);
    } CAT_TIME_WAIT_END(timeout);
    if (waiter.s_wr != NULL) {
        waiter.s_wr->waiter = NULL;
        waiter.s_wr = NULL;
    }
    if (waiter.defer_task != NULL) {
        if (!cat_event_loop_defer_task_close(waiter.defer_task)) {
            swow_coroutine_close(waiter.s_coroutine);
        }
        waiter.defer_task = NULL;
    }

    if (UNEXPECTED(!waiter.done)) {
        if (UNEXPECTED(!ret)) {
            swow_throw_exception_with_last_as_reason(swow_sync_exception_ce, "WaitReference waiting for completion failed");
        } else {
            swow_throw_exception(swow_sync_exception_ce, CAT_ECANCELED, "WaitReference waiting has been canceled");
        }
        RETURN_THROWS();
    }
    if (UNEXPECTED(EG(exception) != NULL)) {
        RETURN_THROWS();
    }
}

#define getThisWR() (swow_sync_wait_reference_get_from_object(Z_OBJ_P(ZEND_THIS)))

ZEND_BEGIN_ARG_INFO_EX(arginfo_class_Swow_Sync_WaitReference___destruct, 0, 0, 0)
ZEND_END_ARG_INFO()

static PHP_METHOD(Swow_Sync_WaitReference, __destruct)
{
    swow_sync_wait_reference_wake(getThisWR());
}

static const zend_function_entry swow_sync_wait_reference_methods[] = {
    PHP_ME(Swow_Sync_WaitReference, wait,       arginfo_class_Swow_Sync_WaitReference_wait,       ZEND_ACC_PUBLIC | ZEND_ACC_STATIC)
    PHP_ME(Swow_Sync_WaitReference, __destruct, arginfo_class_Swow_Sync_WaitReference___destruct, ZEND_ACC_PUBLIC)
    PHP_FE_END
};

#define getThisWG() (swow_sync_wait_group_get_from_object(Z_OBJ_P(ZEND_THIS)))

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Swow_Sync_WaitGroup_add, 0, 0, IS_VOID, 0)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, delta, IS_LONG, 0, "1")
ZEND_END_ARG_INFO()

static PHP_METHOD(Swow_Sync_WaitGroup, add)
{
    swow_sync_wait_group_t *s_wg = getThisWG();
    zend_long delta = 1;
    cat_bool_t ret;

    ZEND_PARSE_PARAMETERS_START(0, 1)
        Z_PARAM_OPTIONAL
        Z_PARAM_LONG(delta)
    ZEND_PARSE_PARAMETERS_END();

    ret = cat_sync_wait_group_add(&s_wg->wg, delta);

    if (UNEXPECTED(!ret)) {
        swow_throw_exception_with_last(swow_sync_exception_ce);
        RETURN_THROWS();
    }
}

#define arginfo_class_Swow_Sync_WaitGroup_wait arginfo_Swow_Sync_waitAll

static PHP_METHOD(Swow_Sync_WaitGroup, wait)
{
    swow_sync_wait_group_t *s_wg = getThisWG();
    zend_long timeout = -1;
    cat_bool_t ret;

    ZEND_PARSE_PARAMETERS_START(0, 1)
        Z_PARAM_OPTIONAL
        Z_PARAM_LONG(timeout)
    ZEND_PARSE_PARAMETERS_END();

    ret = cat_sync_wait_group_wait(&s_wg->wg, timeout);

    if (UNEXPECTED(!ret)) {
        swow_throw_exception_with_last(swow_sync_exception_ce);
        RETURN_THROWS();
    }
}

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Swow_Sync_WaitGroup_done, 0, 0, IS_VOID, 0)
ZEND_END_ARG_INFO()

static PHP_METHOD(Swow_Sync_WaitGroup, done)
{
    swow_sync_wait_group_t *s_wg = getThisWG();
    cat_bool_t ret;

    ZEND_PARSE_PARAMETERS_NONE();

    ret = cat_sync_wait_group_done(&s_wg->wg);

    if (UNEXPECTED(!ret)) {
        swow_throw_exception_with_last(swow_sync_exception_ce);
        RETURN_THROWS();
    }
}

static const zend_function_entry swow_sync_wait_group_methods[] = {
    PHP_ME(Swow_Sync_WaitGroup, add,  arginfo_class_Swow_Sync_WaitGroup_add,  ZEND_ACC_PUBLIC)
    PHP_ME(Swow_Sync_WaitGroup, wait, arginfo_class_Swow_Sync_WaitGroup_wait, ZEND_ACC_PUBLIC)
    PHP_ME(Swow_Sync_WaitGroup, done, arginfo_class_Swow_Sync_WaitGroup_done, ZEND_ACC_PUBLIC)
    PHP_FE_END
};

zend_result swow_sync_module_init(INIT_FUNC_ARGS)
{
    if (zend_register_functions(NULL, swow_sync_functions, NULL, type) != SUCCESS) {
        return FAILURE;
    }

    swow_sync_wait_reference_ce = swow_register_internal_class(
        "Swow\\Sync\\WaitReference", NULL, swow_sync_wait_reference_methods,
        &swow_sync_wait_reference_handlers, NULL,
        cat_false, cat_false,
        swow_sync_wait_reference_create_object, swow_sync_wait_reference_free_object,
        offsetof(swow_sync_wait_reference_t, std)
    );
    swow_sync_wait_reference_handlers.dtor_obj = swow_sync_wait_reference_dtor_object;
    swow_sync_wait_group_ce = swow_register_internal_class(
        "Swow\\Sync\\WaitGroup", NULL, swow_sync_wait_group_methods,
        &swow_sync_wait_group_handlers, NULL,
        cat_false, cat_false,
        swow_sync_wait_group_create_object, NULL,
        offsetof(swow_sync_wait_group_t, std)
    );

    swow_sync_exception_ce = swow_register_internal_class(
        "Swow\\SyncException", swow_exception_ce, NULL, NULL, NULL, cat_true, cat_true, NULL, NULL, 0
    );

#if PHP_VERSION_ID < 80300
    if (gc_collect_cycles != swow_sync_gc_collect_cycles) {
        swow_orig_gc_collect_cycles = gc_collect_cycles;
        gc_collect_cycles = swow_sync_gc_collect_cycles;
    }
#endif

    return SUCCESS;
}

zend_result swow_sync_module_shutdown(SHUTDOWN_FUNC_ARGS)
{
#if PHP_VERSION_ID < 80300
    if (gc_collect_cycles == swow_sync_gc_collect_cycles && swow_orig_gc_collect_cycles != NULL) {
        gc_collect_cycles = swow_orig_gc_collect_cycles;
        swow_orig_gc_collect_cycles = NULL;
    }
#endif
    return SUCCESS;
}
