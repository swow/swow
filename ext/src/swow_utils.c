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

#include "swow_utils.h"

SWOW_API zend_class_entry *swow_utils_handler_ce;
SWOW_API zend_object_handlers swow_utils_handler_handlers;

static zend_object *swow_utils_handler_create_object(zend_class_entry *ce)
{
    swow_utils_handler_t *handler = swow_object_alloc(swow_utils_handler_t, ce, swow_utils_handler_handlers);

    cat_queue_init(&handler->node);
    ZVAL_UNDEF(&handler->fcall.z_callable);
    handler->fcall.fcc = empty_fcall_info_cache;

    return &handler->std;
}

static void swow_utils_handler_free_object(zend_object *object)
{
    swow_utils_handler_t *handler = swow_utils_handler_get_from_object(object);

    cat_queue_remove(&handler->node);
    if (swow_fcall_storage_is_available(&handler->fcall)) {
        swow_fcall_storage_release(&handler->fcall);
    }

    zend_object_std_dtor(&handler->std);
}

SWOW_API swow_utils_handler_t *swow_utils_handler_create(zval *z_callable)
{
    swow_utils_handler_t *handler = swow_utils_handler_get_from_object(
        swow_utils_handler_create_object(swow_utils_handler_ce)
    );

    if (!swow_fcall_storage_create(&handler->fcall, z_callable)) {
        cat_update_last_error_with_previous("Util handler create failed");
        zend_object_release(&handler->std);
        return NULL;
    }

    return handler;
}

SWOW_API void swow_utils_handler_push_back_to(swow_utils_handler_t *handler, cat_queue_t *queue)
{
    cat_queue_push_back(queue, &handler->node);
}

SWOW_API void swow_utils_handler_remove(swow_utils_handler_t *handler)
{
    if (cat_queue_empty(&handler->node)) {
        return;
    }
    cat_queue_remove(&handler->node);
    cat_queue_init(&handler->node);
    zend_object_release(&handler->std);
}

SWOW_API void swow_utils_handlers_release(cat_queue_t *handlers)
{
    swow_utils_handler_t *handler;
    while ((handler = cat_queue_front_data(handlers, swow_utils_handler_t, node))) {
        swow_utils_handler_remove(handler);
    }
}

#define getThisUtilHandler() (swow_utils_handler_get_from_object(Z_OBJ_P(ZEND_THIS)))

ZEND_BEGIN_ARG_INFO_EX(arginfo_class_Swow_Utils_Handler___construct, 0, 0, 0)
ZEND_END_ARG_INFO()

static PHP_METHOD(Swow_Utils_Handler, __construct)
{
    /* the handler object comes from the API that registers one */
    zend_throw_error(NULL, "%s can not be constructed directly", ZEND_THIS_NAME);
    RETURN_THROWS();
}

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Swow_Utils_Handler_remove, 0, 0, IS_VOID, 0)
ZEND_END_ARG_INFO()

static PHP_METHOD(Swow_Utils_Handler, remove)
{
    swow_utils_handler_remove(getThisUtilHandler());
}

static const zend_function_entry swow_utils_handler_methods[] = {
    PHP_ME(Swow_Utils_Handler, __construct, arginfo_class_Swow_Utils_Handler___construct, ZEND_ACC_PROTECTED)
    PHP_ME(Swow_Utils_Handler, remove,      arginfo_class_Swow_Utils_Handler_remove,      ZEND_ACC_PUBLIC   )
    PHP_FE_END
};


enum {
    SWOW_NPROC_AVAILABLE = 0,
    SWOW_NPROC_CURRENT_NUMA = 1, // TODO
    SWOW_NPROC_ALL = 2, // TODO
};

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_Swow_nproc, 0, 0, IS_LONG, 0)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, kind, IS_LONG, 0, "SWOW\\NPROC_AVAILABLE")
ZEND_END_ARG_INFO()

static PHP_FUNCTION(swow_nproc)
{
    zend_long kind = SWOW_NPROC_AVAILABLE;
    ZEND_PARSE_PARAMETERS_START(0, 1)
        Z_PARAM_OPTIONAL
        Z_PARAM_LONG(kind)
    ZEND_PARSE_PARAMETERS_END();

    if (kind == SWOW_NPROC_AVAILABLE) {
        RETURN_LONG(uv_available_parallelism());
    } else {
        swow_throw_exception(
            swow_exception_ce,
            EINVAL,
            "Invalid nproc kind: %ld",
            (long) kind
        );
        RETURN_THROWS();
    }
}

static const zend_function_entry swow_utils_functions[] = {
    ZEND_NS_FENTRY("Swow", nproc, PHP_FN(swow_nproc), arginfo_Swow_nproc, 0)
    PHP_FE_END
};

static HashTable *swow_utils_handler_get_gc(zend_object *object, zval **gc_data, int *gc_count)
{
    swow_utils_handler_t *handler = swow_utils_handler_get_from_object(object);

    if (!swow_fcall_storage_is_available(&handler->fcall)) {
        *gc_data = NULL;
        *gc_count = 0;
    } else {
        *gc_data = &handler->fcall.z_callable;
        *gc_count = 1;
    }

    return zend_std_get_properties(object);
}

zend_result swow_util_module_init(INIT_FUNC_ARGS)
{
    swow_utils_handler_ce = swow_register_internal_class(
        "Swow\\Utils\\Handler", NULL, swow_utils_handler_methods,
        &swow_utils_handler_handlers, NULL,
        cat_false, cat_false,
        swow_utils_handler_create_object,
        swow_utils_handler_free_object,
        offsetof(swow_utils_handler_t, std)
    );
    swow_utils_handler_ce->ce_flags |= ZEND_ACC_FINAL;
    swow_utils_handler_handlers.get_gc = swow_utils_handler_get_gc;

    zend_register_long_constant(CAT_STRL("Swow\\NPROC_AVAILABLE"), SWOW_NPROC_AVAILABLE, CONST_PERSISTENT, module_number);
    if (zend_register_functions(NULL, swow_utils_functions, NULL, type) != SUCCESS) {
        return FAILURE;
    }

    return SUCCESS;
}
