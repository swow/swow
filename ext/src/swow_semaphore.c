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
  | Author: Yun Dou <dixyes@gmail.com>                                       |
  +--------------------------------------------------------------------------+
 */

#include "swow_semaphore.h"

#include "swow_shared_object.h"
#include "swow_sync.h"

#include <limits.h>

#ifdef ZTS

struct swow_semaphore_s {
    swow_shared_object_t object;
    cat_sem_t sem;
};

typedef struct swow_semaphore_object_s {
    swow_semaphore_t *semaphore;
    uint32_t pending;
    zend_object std;
} swow_semaphore_object_t;

SWOW_API zend_class_entry *swow_semaphore_ce;
SWOW_API zend_object_handlers swow_semaphore_handlers;

/* the tag of a shared semaphore, so a serialized handle of another class is
 * rejected */
static const char swow_semaphore_type[] = "Swow\\Semaphore";

static cat_always_inline swow_semaphore_object_t *swow_semaphore_get_from_object(zend_object *object)
{
    return cat_container_of(object, swow_semaphore_object_t, std);
}

static cat_bool_t swow_semaphore_free(swow_shared_object_t *object)
{
    swow_semaphore_t *semaphore = (swow_semaphore_t *) object;

    if (cat_thread_wait_is_parked(&semaphore->sem.wait)) {
        php_error_docref(NULL, E_WARNING, "Semaphore is waited on and was not destroyed");
        return cat_false;
    }

    cat_sem_destroy(&semaphore->sem);

    return cat_true;
}

static zend_object *swow_semaphore_create_object(zend_class_entry *ce)
{
    swow_semaphore_object_t *s_semaphore =
        swow_object_alloc(swow_semaphore_object_t, ce, swow_semaphore_handlers);

    s_semaphore->semaphore = NULL;
    s_semaphore->pending = 0;

    return &s_semaphore->std;
}

static void swow_semaphore_free_object(zend_object *object)
{
    swow_semaphore_object_t *s_semaphore = swow_semaphore_get_from_object(object);

    if (s_semaphore->semaphore != NULL) {
        swow_shared_object_release(&s_semaphore->semaphore->object);
        s_semaphore->semaphore = NULL;
        s_semaphore->pending = 0;
    }

    zend_object_std_dtor(&s_semaphore->std);
}

/* public C interface */

SWOW_API swow_semaphore_t *swow_semaphore_get(zend_object *object)
{
    if (unlikely(object == NULL || !instanceof_function(object->ce, swow_semaphore_ce))) {
        cat_update_last_error(CAT_EINVAL, "The object is not a Swow\\Semaphore instance");
        return NULL;
    }

    return swow_semaphore_get_from_object(object)->semaphore;
}

SWOW_API cat_bool_t swow_semaphore_acquire(swow_semaphore_t *semaphore,
                                           cat_timeout_t timeout)
{
    return cat_sem_acquire(&semaphore->sem, timeout);
}

SWOW_API cat_bool_t swow_semaphore_tryacquire(swow_semaphore_t *semaphore)
{
    return cat_sem_try_acquire(&semaphore->sem);
}

static cat_bool_t swow_semaphore_release_count(swow_semaphore_t *semaphore, zend_long count)
{
    zend_long value;

    /* uv_sem_post aborts the process when the count passes SEM_VALUE_MAX, which
     * is INT_MAX, so a release that would pass it is rejected here */
    value = (zend_long) cat_sem_get_value(&semaphore->sem);
    if (unlikely(count > (zend_long) (INT_MAX - value))) {
        cat_update_last_error(CAT_EINVAL, "The release count passes the semaphore limit");
        return cat_false;
    }

    cat_sem_release(&semaphore->sem, (size_t) count);

    return cat_true;
}

SWOW_API cat_bool_t swow_semaphore_release(swow_semaphore_t *semaphore, int32_t count)
{
    if (unlikely(count < 0)) {
        cat_update_last_error(CAT_EINVAL,
                              "The release count must be greater than or equal to 0");
        return cat_false;
    }

    return swow_semaphore_release_count(semaphore, count);
}

ZEND_BEGIN_ARG_INFO_EX(arginfo_class_Swow_Semaphore___construct, 0, 0, 0)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, value, IS_LONG, 0, "0")
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Swow_Semaphore_acquire, 0, 0, _IS_BOOL, 0)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, timeout, IS_LONG, 0, "-1")
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Swow_Semaphore_release, 0, 0, IS_VOID, 0)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, count, IS_LONG, 0, "1")
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Swow_Semaphore_tryAcquire, 0, 0, _IS_BOOL, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Swow_Semaphore_getValue, 0, 0, IS_LONG, 0)
ZEND_END_ARG_INFO()

#define arginfo_class_Swow_Semaphore_getWaiterCount arginfo_class_Swow_Semaphore_getValue

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Swow_Semaphore___serialize, 0, 0, IS_ARRAY, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Swow_Semaphore___unserialize, 0, 1, IS_VOID, 0)
    ZEND_ARG_TYPE_INFO(0, data, IS_ARRAY, 0)
ZEND_END_ARG_INFO()

static PHP_METHOD(Swow_Semaphore, __construct)
{
    swow_semaphore_object_t *s_semaphore = swow_semaphore_get_from_object(Z_OBJ_P(ZEND_THIS));
    zend_long value = 0;
    swow_semaphore_t *semaphore;

    ZEND_PARSE_PARAMETERS_START(0, 1)
        Z_PARAM_OPTIONAL
        Z_PARAM_LONG(value)
    ZEND_PARSE_PARAMETERS_END();

    if (unlikely(value < 0 || (zend_ulong) value > UINT_MAX)) {
        zend_value_error("The initial value must be between 0 and %u", UINT_MAX);
        RETURN_THROWS();
    }

    if (unlikely(s_semaphore->semaphore != NULL)) {
        zend_throw_exception(swow_sync_exception_ce, "Semaphore has already been constructed", 0);
        RETURN_THROWS();
    }

    semaphore = (swow_semaphore_t *) swow_shared_object_create(sizeof(*semaphore),
                                                              swow_semaphore_type, NULL);
    if (unlikely(semaphore == NULL)) {
        swow_throw_exception_with_last(swow_sync_exception_ce);
        RETURN_THROWS();
    }

    if (unlikely(!cat_sem_init(&semaphore->sem, (unsigned int) value))) {
        swow_shared_object_release(&semaphore->object);
        swow_throw_exception_with_last(swow_sync_exception_ce);
        RETURN_THROWS();
    }

    semaphore->object.free = swow_semaphore_free;
    s_semaphore->semaphore = semaphore;
}

static PHP_METHOD(Swow_Semaphore, acquire)
{
    swow_semaphore_object_t *s_semaphore = swow_semaphore_get_from_object(Z_OBJ_P(ZEND_THIS));
    zend_long timeout = -1;

    ZEND_PARSE_PARAMETERS_START(0, 1)
        Z_PARAM_OPTIONAL
        Z_PARAM_LONG(timeout)
    ZEND_PARSE_PARAMETERS_END();

    if (unlikely(s_semaphore->semaphore == NULL)) {
        zend_throw_exception(swow_sync_exception_ce, "Semaphore has not been constructed", 0);
        RETURN_THROWS();
    }

    {
        swow_semaphore_t *semaphore = s_semaphore->semaphore;
        cat_bool_t ok;

        swow_shared_object_addref(&semaphore->object);
        s_semaphore->pending++;
        ok = swow_semaphore_acquire(semaphore, (cat_timeout_t) timeout);
        s_semaphore->pending--;
        swow_shared_object_release(&semaphore->object);

        if (!ok) {
            cat_errno_t code = cat_get_last_error_code();

            if (code == CAT_ETIMEDOUT || code == CAT_EBUSY) {
                RETURN_FALSE;
            }

            swow_throw_exception_with_last(swow_sync_exception_ce);
            RETURN_THROWS();
        }
    }

    RETURN_TRUE;
}

static PHP_METHOD(Swow_Semaphore, tryAcquire)
{
    swow_semaphore_object_t *s_semaphore = swow_semaphore_get_from_object(Z_OBJ_P(ZEND_THIS));

    ZEND_PARSE_PARAMETERS_NONE();

    if (unlikely(s_semaphore->semaphore == NULL)) {
        zend_throw_exception(swow_sync_exception_ce, "Semaphore has not been constructed", 0);
        RETURN_THROWS();
    }

    if (!swow_semaphore_tryacquire(s_semaphore->semaphore)) {
        cat_errno_t code = cat_get_last_error_code();

        if (code == CAT_EBUSY) {
            RETURN_FALSE;
        }

        swow_throw_exception_with_last(swow_sync_exception_ce);
        RETURN_THROWS();
    }

    RETURN_TRUE;
}

static PHP_METHOD(Swow_Semaphore, getValue)
{
    swow_semaphore_object_t *s_semaphore = swow_semaphore_get_from_object(Z_OBJ_P(ZEND_THIS));

    ZEND_PARSE_PARAMETERS_NONE();

    if (unlikely(s_semaphore->semaphore == NULL)) {
        RETURN_LONG(0);
    }

    RETURN_LONG((zend_long) cat_sem_get_value(&s_semaphore->semaphore->sem));
}

static PHP_METHOD(Swow_Semaphore, getWaiterCount)
{
    swow_semaphore_object_t *s_semaphore = swow_semaphore_get_from_object(Z_OBJ_P(ZEND_THIS));

    ZEND_PARSE_PARAMETERS_NONE();

    if (unlikely(s_semaphore->semaphore == NULL)) {
        RETURN_LONG(0);
    }

    RETURN_LONG((zend_long) cat_sem_get_waiter_count(&s_semaphore->semaphore->sem));
}

static PHP_METHOD(Swow_Semaphore, release)
{
    swow_semaphore_object_t *s_semaphore = swow_semaphore_get_from_object(Z_OBJ_P(ZEND_THIS));
    zend_long count = 1;

    ZEND_PARSE_PARAMETERS_START(0, 1)
        Z_PARAM_OPTIONAL
        Z_PARAM_LONG(count)
    ZEND_PARSE_PARAMETERS_END();

    if (unlikely(count < 0)) {
        zend_value_error("The release count must be greater than or equal to 0");
        RETURN_THROWS();
    }

    if (unlikely(s_semaphore->semaphore == NULL)) {
        zend_throw_exception(swow_sync_exception_ce, "Semaphore has not been constructed", 0);
        RETURN_THROWS();
    }

    {
        swow_semaphore_t *semaphore = s_semaphore->semaphore;
        cat_bool_t ok;

        swow_shared_object_addref(&semaphore->object);
        s_semaphore->pending++;
        ok = swow_semaphore_release_count(semaphore, count);
        s_semaphore->pending--;
        swow_shared_object_release(&semaphore->object);

        if (unlikely(!ok)) {
            zend_value_error("%s", cat_get_last_error_message());
            RETURN_THROWS();
        }
    }
}

static PHP_METHOD(Swow_Semaphore, __serialize)
{
    swow_semaphore_object_t *s_semaphore = swow_semaphore_get_from_object(Z_OBJ_P(ZEND_THIS));

    ZEND_PARSE_PARAMETERS_NONE();

    if (unlikely(s_semaphore->semaphore == NULL)) {
        zend_throw_exception(swow_sync_exception_ce, "Semaphore has not been constructed", 0);
        RETURN_THROWS();
    }

    swow_shared_object_serialize(return_value, &s_semaphore->semaphore->object);
}

static PHP_METHOD(Swow_Semaphore, __unserialize)
{
    swow_semaphore_object_t *s_semaphore = swow_semaphore_get_from_object(Z_OBJ_P(ZEND_THIS));
    zval *z_data;
    swow_shared_object_t *object;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_ARRAY(z_data)
    ZEND_PARSE_PARAMETERS_END();

    if (unlikely(s_semaphore->pending > 0)) {
        zend_throw_exception(swow_sync_exception_ce,
                             "Cannot unserialize Semaphore while an acquire is in progress", 0);
        RETURN_THROWS();
    }

    if (unlikely(!swow_shared_object_unserialize(Z_ARRVAL_P(z_data), swow_semaphore_type,
                                                 &object))) {
        swow_throw_exception_with_last(swow_sync_exception_ce);
        RETURN_THROWS();
    }

    if (s_semaphore->semaphore != NULL) {
        swow_shared_object_release(&s_semaphore->semaphore->object);
    }
    s_semaphore->semaphore = (swow_semaphore_t *) object;
}

static const zend_function_entry swow_semaphore_methods[] = {
    PHP_ME(Swow_Semaphore, __construct,   arginfo_class_Swow_Semaphore___construct,   ZEND_ACC_PUBLIC)
    PHP_ME(Swow_Semaphore, acquire,       arginfo_class_Swow_Semaphore_acquire,       ZEND_ACC_PUBLIC)
    PHP_ME(Swow_Semaphore, tryAcquire,    arginfo_class_Swow_Semaphore_tryAcquire,   ZEND_ACC_PUBLIC)
    PHP_ME(Swow_Semaphore, getValue,      arginfo_class_Swow_Semaphore_getValue,     ZEND_ACC_PUBLIC)
    PHP_ME(Swow_Semaphore, getWaiterCount, arginfo_class_Swow_Semaphore_getWaiterCount, ZEND_ACC_PUBLIC)
    PHP_ME(Swow_Semaphore, release,       arginfo_class_Swow_Semaphore_release,       ZEND_ACC_PUBLIC)
    PHP_ME(Swow_Semaphore, __serialize,   arginfo_class_Swow_Semaphore___serialize,   ZEND_ACC_PUBLIC)
    PHP_ME(Swow_Semaphore, __unserialize, arginfo_class_Swow_Semaphore___unserialize, ZEND_ACC_PUBLIC)
    PHP_FE_END
};

zend_result swow_semaphore_module_init(INIT_FUNC_ARGS)
{
    swow_semaphore_ce = swow_register_internal_class(
        "Swow\\Semaphore", NULL, swow_semaphore_methods,
        &swow_semaphore_handlers, NULL,
        cat_false, cat_true,
        swow_semaphore_create_object, swow_semaphore_free_object,
        offsetof(swow_semaphore_object_t, std)
    );

    return SUCCESS;
}

zend_result swow_semaphore_module_shutdown(SHUTDOWN_FUNC_ARGS)
{
    return SUCCESS;
}

#endif /* ZTS */
