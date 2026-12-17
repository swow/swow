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

#include "swow.h"

#ifndef ZEND_FCC_INITIALIZED
SWOW_API const swow_fcall_info_cache swow_empty_fcall_info_cache = { 0 };
#endif // ZEND_FCC_INITIALIZED

/* PHP 8.1 compatibility {{{*/
#if PHP_VERSION_ID < 80100
SWOW_API zend_string* ZEND_FASTCALL zend_ulong_to_str(zend_ulong num)
{
    if (num <= 9) {
        return ZSTR_CHAR((zend_uchar) '0' + (zend_uchar) num);
    } else {
        char buf[MAX_LENGTH_OF_LONG + 1];
        char *res = zend_print_ulong_to_buf(buf + sizeof(buf) - 1, num);
        return zend_string_init(res, buf + sizeof(buf) - 1 - res, 0);
    }
}
#endif
/* }}} */

/* PHP 8.2 compatibility {{{*/

SWOW_API zend_op_array *swow_compile_string(zend_string *source_string, const char *filename)
{
    return swow_compile_string_ex(source_string, filename, ZEND_COMPILE_POSITION_AFTER_OPEN_TAG);
}

SWOW_API zend_op_array *swow_compile_string_ex(zend_string *source_string, const char *filename, zend_compile_position position)
{
#if PHP_VERSION_ID < 80200
    if (position != ZEND_COMPILE_POSITION_AFTER_OPEN_TAG) {
        zend_throw_error(NULL, "Compile position require PHP-8.2+");
        return NULL;
    }
    return zend_compile_string(source_string, filename);
#else
    return zend_compile_string(source_string, filename, position);
#endif
}

/* }}} */

/* PHP 8.3 compatibility {{{*/
#if PHP_VERSION_ID < 80300
const char *zend_zval_value_name(const zval *arg)
{
    ZVAL_DEREF(arg);

    if (Z_ISUNDEF_P(arg)) {
        return "null";
    }

    if (Z_TYPE_P(arg) == IS_OBJECT) {
        return ZSTR_VAL(Z_OBJCE_P(arg)->name);
    } else if (Z_TYPE_P(arg) == IS_FALSE) {
        return "false";
    } else if  (Z_TYPE_P(arg) == IS_TRUE) {
        return "true";
    }

    return zend_get_type_by_const(Z_TYPE_P(arg));
}

static zend_never_inline zend_long ZEND_FASTCALL zendi_try_get_long(const zval *op, zend_bool *failed) /* {{{ */
{
    *failed = 0;
try_again:
    switch (Z_TYPE_P(op)) {
        case IS_NULL:
        case IS_FALSE:
            return 0;
        case IS_TRUE:
            return 1;
        case IS_DOUBLE:
            return zend_dval_to_lval(Z_DVAL_P(op));
        case IS_STRING:
            {
                zend_uchar type;
                zend_long lval;
                double dval;
                bool trailing_data = false;

                /* For BC reasons we allow errors so that we can warn on leading numeric string */
                type = is_numeric_string_ex(Z_STRVAL_P(op), Z_STRLEN_P(op), &lval, &dval,
                    /* allow errors */ true, NULL, &trailing_data);
                if (type == 0) {
                    *failed = 1;
                    return 0;
                }
                if (UNEXPECTED(trailing_data)) {
                    zend_error(E_WARNING, "A non-numeric value encountered");
                    if (UNEXPECTED(EG(exception))) {
                        *failed = 1;
                    }
                }
                if (EXPECTED(type == IS_LONG)) {
                    return lval;
                } else {
                    /* Previously we used strtol here, not is_numeric_string,
                     * and strtol gives you LONG_MAX/_MIN on overflow.
                     * We use use saturating conversion to emulate strtol()'s
                     * behaviour.
                     */
                     return zend_dval_to_lval_cap(dval);
                }
            }
        case IS_OBJECT:
            {
                zval dst;
                if (Z_OBJ_HT_P(op)->cast_object(Z_OBJ_P(op), &dst, IS_LONG) == FAILURE
                        || EG(exception)) {
                    *failed = 1;
                    return 0;
                }
                ZEND_ASSERT(Z_TYPE(dst) == IS_LONG);
                return Z_LVAL(dst);
            }
        case IS_RESOURCE:
        case IS_ARRAY:
            *failed = 1;
            return 0;
        case IS_REFERENCE:
            op = Z_REFVAL_P(op);
            if (Z_TYPE_P(op) == IS_LONG) {
                return Z_LVAL_P(op);
            } else {
                goto try_again;
            }
        EMPTY_SWITCH_DEFAULT_CASE()
    }
}

zend_long ZEND_FASTCALL zval_try_get_long(const zval *op, bool *failed)
{
    if (EXPECTED(Z_TYPE_P(op) == IS_LONG)) {
        *failed = false;
        return Z_LVAL_P(op);
    }
    return zendi_try_get_long(op, failed);
}
#endif
/* }}} */

/* PHP 8.4 compatibility {{{*/
#if PHP_VERSION_ID < 80400
#endif // PHP_VERSION_ID < 80400
/* }}} */

/* PHP 8.5 compatibility {{{*/
#if PHP_VERSION_ID < 80500
#endif // PHP_VERSION_ID < 80500
/* }}} */

/* class */

SWOW_API zend_class_entry *swow_register_internal_class(
    const char *name, zend_class_entry *parent_ce, const zend_function_entry methods[],
    zend_object_handlers *handlers, const zend_object_handlers *parent_handlers,
    const cat_bool_t cloneable,const cat_bool_t serializable,
    const swow_object_create_t create_object, const swow_object_free_t free_object, const int offset
)
{
    zend_class_entry *ce, _ce;
    cat_bool_t is_final; /* ignore final flag */

    INIT_CLASS_ENTRY_EX(_ce, name, strlen(name), methods);
    if ((is_final = (parent_ce && !!(parent_ce->ce_flags & ZEND_ACC_FINAL)))) {
        parent_ce->ce_flags ^= ZEND_ACC_FINAL;
    }
    ce = zend_register_internal_class_ex(&_ce, parent_ce);
    if (is_final) {
        ce->ce_flags |= ZEND_ACC_FINAL;
        parent_ce->ce_flags |= ZEND_ACC_FINAL;
    }
    if (!serializable) {
#ifdef ZEND_ACC_NOT_SERIALIZABLE /* PHP_VERSION_ID >= 80100 */
        ce->ce_flags |= ZEND_ACC_NOT_SERIALIZABLE;
#else
        ce->serialize = zend_class_serialize_deny;
        ce->unserialize = zend_class_unserialize_deny;
#endif
    }
    if (create_object != NULL) {
        ce->create_object = create_object;
    } else if (parent_ce != NULL) {
        ce->create_object = parent_ce->create_object;
    }
    if (handlers) {
        ZEND_ASSERT((
            parent_handlers != NULL ||
            !cloneable ||
            free_object != NULL ||
            offset != 0
        ) &&  "Unused handlers");
        if (parent_handlers == NULL) {
            parent_handlers = zend_get_std_object_handlers();
        }
        memcpy(handlers, parent_handlers, sizeof(*parent_handlers));
        if (!cloneable) {
            handlers->clone_obj = NULL;
        }
        if (free_object != NULL) {
            handlers->free_obj = free_object;
        }
        if (offset != 0) {
            handlers->offset = offset;
            if (cloneable) {
                handlers->clone_obj = swow_custom_object_clone;
            }
        }
    } else {
        ZEND_ASSERT(parent_handlers == NULL);
        ZEND_ASSERT(create_object == swow_create_object_deny || cloneable);
        ZEND_ASSERT(free_object == NULL);
        ZEND_ASSERT(offset == 0);
    }

    return ce;
}

SWOW_API zend_class_entry *swow_register_internal_interface(
    const char *name,
    const zend_function_entry methods[],
    swow_interface_gets_implemented_t interface_gets_implemented
)
{
    zend_class_entry *ce, _ce;

    INIT_CLASS_ENTRY_EX(_ce, name, strlen(name), methods);
    ce = zend_register_internal_interface(&_ce);
    ce->interface_gets_implemented = interface_gets_implemented;

    return ce;
}

SWOW_API zend_object *swow_create_object_deny(zend_class_entry *ce)
{
    zend_object *object;

    object = zend_objects_new(ce);
    /* Initialize default properties */
    if (EXPECTED(ce->default_properties_count != 0)) {
        zval *p = object->properties_table;
        zval *end = p + ce->default_properties_count;
        do {
            ZVAL_UNDEF(p);
            p++;
        } while (p != end);
    }
    zend_throw_error(NULL, "The object of %s can not be created for security reasons", ZSTR_VAL(ce->name));

    return object;
}

SWOW_API zend_object *swow_custom_object_clone(zend_object *object)
{
    zend_object *old_object = object, *new_object;
    zend_class_entry *ce = old_object->ce;
    int offset = old_object->handlers->offset;

    new_object = swow_object_create(ce);
    memcpy((((char *) new_object) - offset), (((char *) old_object) - offset), offset);

    zend_objects_clone_members(new_object, old_object);

    return new_object;
}

/* object */

SWOW_API void swow_object_properties_clean(zend_object *object)
{
    zval *p, *end;

    if (object->properties) {
        HashTable *properties = object->properties;
        object->properties = NULL;
        if (EXPECTED(!(GC_FLAGS(properties) & IS_ARRAY_IMMUTABLE))) {
            if (EXPECTED(GC_DELREF(properties) == 0)
                    && EXPECTED(GC_TYPE(properties) != IS_NULL)) {
                zend_array_destroy(properties);
            }
        }
    }
    p = object->properties_table;
    if (EXPECTED(object->ce->default_properties_count)) {
        end = p + object->ce->default_properties_count;
        do {
            zend_property_info *prop_info = zend_get_property_info_for_slot(object, p);
            zval *deref = p;
            zend_object *guarded_obj = NULL;
            zval value;

            if (UNEXPECTED(Z_ISREF_P(deref)) && GC_REFCOUNT(Z_REF_P(deref)) == 1) {
                deref = Z_REFVAL_P(deref);
            }
            /* Run an owned object destructor while the slot still holds the object
             * so reads see it and writes cannot drop its last reference mid-call */
            if (Z_TYPE_P(deref) == IS_OBJECT) {
                zend_object *child = Z_OBJ_P(deref);
                if (GC_REFCOUNT(child) == 1 && !(OBJ_FLAGS(child) & IS_OBJ_DESTRUCTOR_CALLED)) {
                    GC_ADD_FLAGS(child, IS_OBJ_DESTRUCTOR_CALLED);
                    if (child->handlers->dtor_obj != zend_objects_destroy_object
                            || child->ce->destructor != NULL) {
                        guarded_obj = child;
                        GC_ADDREF(guarded_obj);
                        guarded_obj->handlers->dtor_obj(guarded_obj);
                    }
                }
            }

            ZVAL_COPY_VALUE(&value, p);
            if (prop_info != NULL && ZEND_TYPE_IS_SET(prop_info->type)) {
                ZVAL_UNDEF(p);
#ifdef IS_PROP_UNINIT
                Z_PROP_FLAG_P(p) = IS_PROP_UNINIT;
#endif
            } else {
                ZVAL_NULL(p);
#ifdef IS_PROP_UNINIT
                Z_PROP_FLAG_P(p) = 0;
#endif
            }

            if (Z_REFCOUNTED_P(&value)) {
                if (UNEXPECTED(Z_ISREF_P(&value)) &&
                        (ZEND_DEBUG || ZEND_REF_HAS_TYPE_SOURCES(Z_REF_P(&value)))) {
                    if (prop_info != NULL && ZEND_TYPE_IS_SET(prop_info->type)) {
                        ZEND_REF_DEL_TYPE_SOURCE(Z_REF_P(&value), prop_info);
                    }
                }
                i_zval_ptr_dtor(&value);
            }
            if (guarded_obj != NULL) {
                OBJ_RELEASE(guarded_obj);
            }
            p++;
        } while (p != end);
    }
}

/* callable */

// TODO: use zend_fcc* APIs

SWOW_API bool swow_fcall_storage_is_available(const swow_fcall_storage_t *fcall)
{
    return Z_TYPE(fcall->z_callable) != IS_UNDEF;
}

SWOW_API bool swow_fcall_storage_create(swow_fcall_storage_t *fcall, zval *z_callable)
{
#ifdef IS_CALLABLE_SUPPRESS_DEPRECATIONS
# define SWOW_FCALL_RECHECK_FLAGS IS_CALLABLE_SUPPRESS_DEPRECATIONS
#else
# define SWOW_FCALL_RECHECK_FLAGS 0
#endif
    if (Z_TYPE_P(z_callable) == IS_PTR) {
        swow_fcall_storage_t *source = (swow_fcall_storage_t *) Z_PTR_P(z_callable);
        *fcall = *source;
        Z_TRY_ADDREF(fcall->z_callable);
        if (UNEXPECTED(fcall->fcc.function_handler == NULL)) {
            /* Z_PARAM_FUNC frees EG(trampoline) and clears function_handler during parsing */
            char *error = NULL;
            bool is_callable = zend_is_callable_ex(&fcall->z_callable, NULL, SWOW_FCALL_RECHECK_FLAGS, NULL, &fcall->fcc, &error);
            if (UNEXPECTED(!is_callable || EG(exception) != NULL)) {
                cat_update_last_error(CAT_EMISUSE, "The argument passed in is not callable (%s)", error != NULL ? error : "unknown");
                if (error != NULL) {
                    efree(error);
                }
                if (is_callable) {
                    zend_release_fcall_info_cache(&fcall->fcc);
                }
                memset(&fcall->fcc, 0, sizeof(fcall->fcc));
                zval_ptr_dtor(&fcall->z_callable);
                ZVAL_UNDEF(&fcall->z_callable);
                return false;
            }
            if (error != NULL) {
                efree(error);
            }
            if (UNEXPECTED(fcall->fcc.function_handler == &EG(trampoline))) {
                zend_function *copy = (zend_function *) emalloc(sizeof(zend_function));
                memcpy(copy, fcall->fcc.function_handler, sizeof(zend_function));
                fcall->fcc.function_handler->common.function_name = NULL;
                fcall->fcc.function_handler = copy;
            }
        } else if (UNEXPECTED(fcall->fcc.function_handler == &EG(trampoline))) {
            zend_function *copy = (zend_function *) emalloc(sizeof(zend_function));
            memcpy(copy, fcall->fcc.function_handler, sizeof(zend_function));
            fcall->fcc.function_handler->common.function_name = NULL;
            fcall->fcc.function_handler = copy;
            source->fcc.function_handler = NULL;
        } else if (UNEXPECTED(fcall->fcc.function_handler->common.fn_flags & ZEND_ACC_CALL_VIA_TRAMPOLINE)) {
            zend_function *copy = (zend_function *) emalloc(sizeof(zend_function));
            memcpy(copy, fcall->fcc.function_handler, sizeof(zend_function));
            if (copy->common.function_name != NULL) {
                zend_string_addref(copy->common.function_name);
            }
            fcall->fcc.function_handler = copy;
        }
    } else {
        char *error = NULL;
        bool is_callable = zend_is_callable_ex(z_callable, NULL, 0, NULL, &fcall->fcc, &error);
        if (UNEXPECTED(!is_callable || EG(exception) != NULL)) {
            cat_update_last_error(CAT_EMISUSE, "The argument passed in is not callable (%s)", error != NULL ? error : "unknown");
            if (error != NULL) {
                efree(error);
            }
            if (is_callable) {
                zend_release_fcall_info_cache(&fcall->fcc);
            }
            memset(&fcall->fcc, 0, sizeof(fcall->fcc));
            ZVAL_UNDEF(&fcall->z_callable);
            return false;
        }
        ZEND_ASSERT(!error);
        if (UNEXPECTED(fcall->fcc.function_handler == &EG(trampoline))) {
            zend_function *copy = (zend_function *) emalloc(sizeof(zend_function));
            memcpy(copy, fcall->fcc.function_handler, sizeof(zend_function));
            fcall->fcc.function_handler->common.function_name = NULL;
            fcall->fcc.function_handler = copy;
        }
        ZVAL_COPY(&fcall->z_callable, z_callable);
    }
#undef SWOW_FCALL_RECHECK_FLAGS

    return true;
}

SWOW_API void swow_fcall_storage_release(swow_fcall_storage_t *fcall)
{
    zval z_callable;

    ZVAL_COPY_VALUE(&z_callable, &fcall->z_callable);
    ZVAL_UNDEF(&fcall->z_callable);
    zend_release_fcall_info_cache(&fcall->fcc);
    zval_ptr_dtor(&z_callable);
}

/* function caller */

SWOW_API zend_result swow_call_function_anyway(zend_fcall_info *fci, zend_fcall_info_cache *fci_cache)
{
    zend_object *exception = EG(exception);
    zend_execute_data *execute_data = EG(current_execute_data);
    /* the callback may bail out, so the saved location must survive the longjmp */
    const zend_op *volatile opline = execute_data != NULL ? execute_data->opline : NULL;
    const zend_op *opline_before_exception = EG(opline_before_exception);
#if PHP_VERSION_ID < 80600
    zend_object *prev_exception = EG(prev_exception);
    EG(prev_exception) = NULL;
#endif
    /* Autoload and catch use the executor's exception slots themselves. Keep the
     * outer state on this C stack so nested calls and coroutine switches cannot
     * restore or consume it while the callback is still running. PHP 8.6 removed
     * prev_exception, but zend_call_function() still skips pending exceptions. */
    EG(exception) = NULL;

    /* the callback may bail out, so these values must survive the longjmp */
    volatile zend_result ret = FAILURE;
    volatile bool bailout = false;
    zend_fcall_info_cache call_cache = empty_fcall_info_cache;
    const bool has_trampoline = fci_cache != NULL && fci_cache->function_handler != NULL &&
        UNEXPECTED((fci_cache->function_handler->common.fn_flags & ZEND_ACC_CALL_VIA_TRAMPOLINE) != 0);
    if (UNEXPECTED(has_trampoline)) {
        zend_function *copy = (zend_function *) emalloc(sizeof(zend_function));
        memcpy(copy, fci_cache->function_handler, sizeof(zend_function));
        if (copy->common.function_name != NULL) {
            zend_string_addref(copy->common.function_name);
        }
        call_cache = *fci_cache;
        call_cache.function_handler = copy;
    }
    zend_try {
        ret = zend_call_function(fci, UNEXPECTED(has_trampoline) ? &call_cache : fci_cache);
    } zend_catch {
        bailout = true;
    } zend_end_try();
    if (UNEXPECTED(!bailout && call_cache.function_handler != NULL)) {
        zend_release_fcall_info_cache(&call_cache);
    }

#if PHP_VERSION_ID < 80600
    /* Restore only the callback's own pending exception before returning the
     * outer slots to their owner. */
    zend_exception_restore();
#endif

    /* A callback may throw and catch an exception, changing the saved throw
     * location even when it returns normally. With an outer exception, retain
     * its frame location; otherwise preserve any newly propagated exception. */
    if (exception != NULL || EG(exception) == NULL) {
        EG(opline_before_exception) = opline_before_exception;
        if (exception != NULL && execute_data != NULL) {
            execute_data->opline = opline;
        }
    }

    if (exception != NULL) {
        if (EG(exception) != NULL) {
            /* An uncaught callback exception chains the outer exception;
             * a caught callback exception leaves the outer exception intact.
             * Zend consumes this reference, including duplicate/exit cases. */
            zend_exception_set_previous(EG(exception), exception);
        } else {
            EG(exception) = exception;
        }
    }
#if PHP_VERSION_ID < 80600
    EG(prev_exception) = prev_exception;
#endif

    if (bailout) {
        zend_bailout();
    }
    return ret;
}

/* var_dump */

SWOW_API void swow_var_dump_string(zend_string *string)
{
    swow_var_dump_string_ex(string, 0);
}

SWOW_API void swow_var_dump_string_ex(zend_string *string, int level)
{
    zval z_tmp;
    ZVAL_STR(&z_tmp, string);
    php_var_dump(&z_tmp, level);
}

SWOW_API void swow_var_dump_array(zend_array *array)
{
    swow_var_dump_array_ex(array, 0);
}

SWOW_API void swow_var_dump_array_ex(zend_array *array, int level)
{
    zval z_tmp;
    ZVAL_ARR(&z_tmp, array);
    php_var_dump(&z_tmp, level);
}

SWOW_API void swow_var_dump_object(zend_object *object)
{
    swow_var_dump_object_ex(object, 0);
}

SWOW_API void swow_var_dump_object_ex(zend_object *object, int level)
{
    zval z_tmp;
    ZVAL_OBJ(&z_tmp, object);
    php_var_dump(&z_tmp, level);
}

/* output globals */

#include "SAPI.h"

SWOW_API void swow_output_globals_init(void)
{
    SWOW_OUTPUT_GLOBALS_MODIFY_START() {
        php_output_activate();
    } SWOW_OUTPUT_GLOBALS_MODIFY_END();
}

SWOW_API void swow_output_globals_shutdown(void)
{
    SWOW_OUTPUT_GLOBALS_MODIFY_START() {
        bool no_headers = SG(request_info).no_headers;

        /* Do not send headers by SAPI */
        SG(request_info).no_headers = 1;
#ifdef SWOW_OUTPUT_GLOBALS_START_FILENAME
        if (output_start_filename != NULL) {
            zend_string_addref(output_start_filename);
        }
#endif

        if (OG(active)) {
            php_output_end_all();
        }
        php_output_deactivate();
        php_output_activate();

        SG(request_info).no_headers = no_headers;
    } SWOW_OUTPUT_GLOBALS_MODIFY_END();
}

/* file */

SWOW_API SWOW_MAY_THROW zend_string *swow_file_get_contents(zend_string *filename)
{
    zend_string *contents = NULL;

    SWOW_THROW_ON_ERROR_START() {
        php_stream *stream = php_stream_open_wrapper_ex(ZSTR_VAL(filename), "rb", REPORT_ERRORS, NULL, NULL);
        if (stream == NULL) {
            break;
        }
        contents = php_stream_copy_to_mem(stream, -1, 0);
        php_stream_close(stream);
    } SWOW_THROW_ON_ERROR_END();

    return contents;
}

/* wrapper init/shutdown */

void swow_wrapper_init(void)
{
    /* reserved */
}

void swow_wrapper_shutdown(void)
{
    /* reserved */
}
