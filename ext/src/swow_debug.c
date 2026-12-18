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

#include "swow_debug.h"

#include "swow_coroutine.h"

#include "zend_generators.h"

SWOW_API zend_long swow_debug_backtrace_depth(zend_execute_data *call, zend_long limit)
{
    zend_long depth;
    swow_debug_backtrace_resolve_ex(call, ZEND_LONG_MAX, limit, &depth);
    return depth;
}

SWOW_API zend_execute_data *swow_debug_backtrace_resolve(zend_execute_data *call, zend_long level)
{
    if (level < 0) {
        level = swow_debug_backtrace_depth(call, 0) + level;
    }

    return swow_debug_backtrace_resolve_ex(call, level, 0, NULL);
}

#if PHP_VERSION_ID < 80100
static inline bool swow_debug_skip_internal_handler(zend_execute_data *skip) /* {{{ */
{
    return !(skip->func && ZEND_USER_CODE(skip->func->common.type))
            && skip->prev_execute_data
            && skip->prev_execute_data->func
            && ZEND_USER_CODE(skip->prev_execute_data->func->common.type)
            && skip->prev_execute_data->opline->opcode != ZEND_DO_FCALL
            && skip->prev_execute_data->opline->opcode != ZEND_DO_ICALL
            && skip->prev_execute_data->opline->opcode != ZEND_DO_UCALL
            && skip->prev_execute_data->opline->opcode != ZEND_DO_FCALL_BY_NAME
            && skip->prev_execute_data->opline->opcode != ZEND_INCLUDE_OR_EVAL;
}

SWOW_API zend_execute_data *swow_debug_backtrace_resolve_ex(zend_execute_data *execute_data, zend_long level, zend_long limit, zend_long *depth)
{
    zend_execute_data *prev = execute_data, *skip, *call = NULL;
    zend_long count = 0;
    zend_string *filename, *function_name;

    if (depth) {
        *depth = 0;
    }
    if (!prev) {
        return NULL;
    }

    if (!prev->func || !ZEND_USER_CODE(prev->func->common.type)) {
        call = prev;
        prev = prev->prev_execute_data;
    }
    if (prev) {
        /* skip "new Exception()" */
        if (prev->func && ZEND_USER_CODE(prev->func->common.type) && (prev->opline->opcode == ZEND_NEW)) {
            call = prev;
            prev = prev->prev_execute_data;
        }
        if (!call) {
            call = prev;
            prev = prev->prev_execute_data;
        }
    }
    while (level > 0 && (limit <= 0 || count < limit)) {
        prev = zend_generator_check_placeholder_frame(prev);
        skip = prev;
        /* skip internal handler */
        if (swow_debug_skip_internal_handler(skip)) {
            skip = skip->prev_execute_data;
        }
        if (skip->func && ZEND_USER_CODE(skip->func->common.type)) {
            filename = skip->func->op_array.filename;
        } else {
            filename = NULL;
        }
        if (call && call->func) {
            function_name = call->func->common.function_name;
        } else {
            function_name = NULL;
        }
        if (!function_name) {
            uint32_t include_kind = 0;
            if (prev->func && ZEND_USER_CODE(prev->func->common.type) && prev->opline->opcode == ZEND_INCLUDE_OR_EVAL) {
                include_kind = prev->opline->extended_value;
            }
            switch (include_kind) {
                case ZEND_EVAL:
                case ZEND_INCLUDE:
                case ZEND_REQUIRE:
                case ZEND_INCLUDE_ONCE:
                case ZEND_REQUIRE_ONCE:
                    break;
                default:
                    if (!filename) {
                        /* Skip dummy frame unless it is needed to preserve filename/lineno info. */
                        goto _skip_frame;
                    }
            }
        }
        count++;
        level--;
_skip_frame:
        if (!skip->prev_execute_data) {
            break;
        }
        call = skip;
        prev = skip->prev_execute_data;
    }

    if (depth) {
        *depth = count;
    }
    return call;
}
#else
SWOW_API zend_execute_data *swow_debug_backtrace_resolve_ex(zend_execute_data *call, zend_long level, zend_long limit, zend_long *depth)
{
    zend_function *func;
    zend_string *filename;
    zend_long count = 0;
    bool fake_frame = 0;

    if (depth) {
        *depth = 0;
    }
    if (!call) {
        return NULL;
    }

    while (level > 0 && (limit <= 0 || count < limit)) {
        zend_execute_data *prev = call->prev_execute_data;
        if (!prev) {
            /* add frame for a handler call without {main} code */
            if (EXPECTED((ZEND_CALL_INFO(call) & ZEND_CALL_TOP_FUNCTION) == 0)) {
                break;
            }
        } else if (UNEXPECTED((ZEND_CALL_INFO(call) & ZEND_CALL_GENERATOR) != 0)) {
            prev = zend_generator_check_placeholder_frame(prev);
        }
        if (swow_debug_is_user_call(prev)) {
            filename = prev->func->op_array.filename;
        } else {
            filename = NULL;
        }
        func = call->func;
        if (fake_frame || !func->common.function_name) {
            uint32_t include_kind = 0;
            if (swow_debug_is_user_call(prev) && prev->opline->opcode == ZEND_INCLUDE_OR_EVAL) {
                include_kind = prev->opline->extended_value;
            }
            switch (include_kind) {
                case ZEND_EVAL:
                case ZEND_INCLUDE:
                case ZEND_REQUIRE:
                case ZEND_INCLUDE_ONCE:
                case ZEND_REQUIRE_ONCE:
                    break;
                default:
                    if (!filename) {
                        /* Skip dummy frame unless it is needed to preserve filename/lineno info. */
                        goto _skip_frame;
                    }
            }
        }
        count++;
        level--;
_skip_frame:
        if (!prev) {
            break;
        }
        if (UNEXPECTED(ZEND_CALL_INFO(call) == ZEND_CALL_TOP_FUNCTION) && !fake_frame &&
            swow_debug_is_user_call(prev) && prev->opline->opcode == ZEND_INCLUDE_OR_EVAL) {
            fake_frame = 1;
        } else {
            fake_frame = 0;
            call = prev;
        }
    }

    if (depth) {
        *depth = count;
    }
    return call;
}
#endif

#define TRACE_APPEND_KEY(key) do {                                          \
        tmp = zend_hash_find(ht, key);                                      \
        if (tmp) {                                                          \
            if (Z_TYPE_P(tmp) != IS_STRING) {                               \
                zend_error(E_WARNING, "Value for %s is no string",          \
                    ZSTR_VAL(key));                                         \
                smart_str_appends(str, "[unknown]");                        \
            } else {                                                        \
                smart_str_appends(str, Z_STRVAL_P(tmp));                    \
            }                                                               \
        } \
    } while (0)

static void swow_debug_build_trace_args(zval *arg, smart_str *str) /* {{{ */
{
    /* the trivial way would be to do
     * convert_to_string_ex(arg);
     * append it and kill the now tmp arg.
     * but that could cause some E_NOTICE and also damn long lines.
     */

    ZVAL_DEREF(arg);
    switch (Z_TYPE_P(arg)) {
        case IS_NULL:
            smart_str_appends(str, "NULL, ");
            break;
        case IS_STRING:
            smart_str_appendc(str, '\'');
            smart_str_append_escaped(str, Z_STRVAL_P(arg), MIN(Z_STRLEN_P(arg), 15));
            if (Z_STRLEN_P(arg) > 15) {
                smart_str_appends(str, "...', ");
            } else {
                smart_str_appends(str, "', ");
            }
            break;
        case IS_FALSE:
            smart_str_appends(str, "false, ");
            break;
        case IS_TRUE:
            smart_str_appends(str, "true, ");
            break;
        case IS_RESOURCE:
            smart_str_appends(str, "Resource id #");
            smart_str_append_long(str, Z_RES_HANDLE_P(arg));
            smart_str_appends(str, ", ");
            break;
        case IS_LONG:
            smart_str_append_long(str, Z_LVAL_P(arg));
            smart_str_appends(str, ", ");
            break;
        case IS_DOUBLE: {
            smart_str_append_printf(str, "%.*G", (int) EG(precision), Z_DVAL_P(arg));
            smart_str_appends(str, ", ");
            break;
        }
        case IS_ARRAY:
            smart_str_appends(str, "Array, ");
            break;
        case IS_OBJECT: {
            zend_string *class_name = Z_OBJ_HANDLER_P(arg, get_class_name)(Z_OBJ_P(arg));
            smart_str_appends(str, "Object(");
            smart_str_appends(str, ZSTR_VAL(class_name));
            smart_str_appends(str, "), ");
            zend_string_release(class_name);
            break;
        }
    }
}

static void swow_debug_build_trace_string(smart_str *str, HashTable *ht, uint32_t num, bool trim) /* {{{ */
{
    zval *file, *tmp;

    if (!trim) {
        smart_str_appendc(str, '#');
        smart_str_append_long(str, num);
        smart_str_appendc(str, ' ');
    }

    file = zend_hash_find_ex(ht, ZSTR_KNOWN(ZEND_STR_FILE), 1);
    if (file) {
        if (Z_TYPE_P(file) != IS_STRING) {
            zend_error(E_WARNING, "Function name is no string");
            smart_str_appends(str, "[unknown function]");
        } else {
            zend_long line;
            tmp = zend_hash_find_ex(ht, ZSTR_KNOWN(ZEND_STR_LINE), 1);
            if (tmp) {
                if (Z_TYPE_P(tmp) == IS_LONG) {
                    line = Z_LVAL_P(tmp);
                } else {
                    zend_error(E_WARNING, "Line is no long");
                    line = 0;
                }
            } else {
                line = 0;
            }
            smart_str_append(str, Z_STR_P(file));
            smart_str_appendc(str, '(');
            smart_str_append_long(str, line);
            smart_str_appends(str, "): ");
        }
    } else {
        smart_str_appends(str, "[internal function]: ");
    }
    TRACE_APPEND_KEY(ZSTR_KNOWN(ZEND_STR_CLASS));
    TRACE_APPEND_KEY(ZSTR_KNOWN(ZEND_STR_TYPE));
    TRACE_APPEND_KEY(ZSTR_KNOWN(ZEND_STR_FUNCTION));
    smart_str_appendc(str, '(');
    tmp = zend_hash_find_ex(ht, ZSTR_KNOWN(ZEND_STR_ARGS), 1);
    if (tmp) {
        if (Z_TYPE_P(tmp) == IS_ARRAY) {
            size_t last_len = ZSTR_LEN(str->s);
            zval *arg;

            ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(tmp), arg) {
                swow_debug_build_trace_args(arg, str);
            } ZEND_HASH_FOREACH_END();

            if (last_len != ZSTR_LEN(str->s)) {
                ZSTR_LEN(str->s) -= 2; /* remove last ', ' */
            }
        } else {
            zend_error(E_WARNING, "args element is no array");
        }
    }
    if (trim) {
        smart_str_appendc(str, ')');
    } else {
        smart_str_appends(str, ")\n");
    }
}

#undef TRACE_APPEND_KEY

SWOW_API smart_str *swow_debug_build_trace_as_smart_str(smart_str *str, HashTable *trace)
{
    zend_ulong index;
    zval *z_frame;
    uint32_t num = 0;

    ZEND_HASH_FOREACH_NUM_KEY_VAL(trace, index, z_frame) {
        if (Z_TYPE_P(z_frame) != IS_ARRAY) {
            zend_error(E_WARNING, "Expected array for frame " ZEND_ULONG_FMT, index);
            continue;
        }
        swow_debug_build_trace_string(str, Z_ARRVAL_P(z_frame), num++, 0);
    } ZEND_HASH_FOREACH_END();

    smart_str_appendc(str, '#');
    smart_str_append_long(str, num);
    smart_str_appends(str, " {main}");

    return str;
}

SWOW_API zend_string *swow_debug_build_trace_as_string(HashTable *trace)
{
    smart_str str = { 0 };

    swow_debug_build_trace_as_smart_str(&str, trace);

    smart_str_0(&str);

    return str.s;
}

SWOW_API HashTable *swow_debug_get_trace(zend_long options, zend_long limit)
{
    zval retval;
    zend_fetch_debug_backtrace(&retval, 0, options, limit > 0 ? limit : 0);
    return Z_ARRVAL(retval);
}

SWOW_API smart_str *swow_debug_get_trace_as_smart_str(smart_str *str, zend_long options, zend_long limit)
{
    HashTable *trace;

    trace = swow_debug_get_trace(options, limit);

    str = swow_debug_build_trace_as_smart_str(str, trace);

    zend_array_destroy(trace);

    return str;
}

SWOW_API zend_string *swow_debug_get_trace_as_string(zend_long options, zend_long limit)
{
    smart_str str = { 0 };

    swow_debug_get_trace_as_smart_str(&str, options, limit);
    smart_str_0(&str);

    return str.s;
}

SWOW_API HashTable *swow_debug_get_trace_as_list(zend_long options, zend_long limit)
{
    HashTable *trace, *list;
    zend_ulong index;
    zval *z_frame, z_line;

    trace = swow_debug_get_trace(options, limit);
    list = zend_new_array(zend_hash_num_elements(trace));

    ZEND_HASH_FOREACH_NUM_KEY_VAL(trace, index, z_frame) {
        smart_str str = {0};
        if (Z_TYPE_P(z_frame) != IS_ARRAY) {
            zend_error(E_WARNING, "Expected array for frame " ZEND_ULONG_FMT, index);
            continue;
        }
        swow_debug_build_trace_string(&str, Z_ARRVAL_P(z_frame), 0, 1);
        smart_str_0(&str);
        ZVAL_STR(&z_line, str.s);
        zend_hash_next_index_insert(list, &z_line);
    } ZEND_HASH_FOREACH_END();
    zend_array_destroy(trace);

    ZVAL_STRING(&z_line, "{main}");
    zend_hash_next_index_insert(list, &z_line);

    return list;
}

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_Swow_Debug_buildTraceAsString, 0, 1, IS_STRING, 0)
    ZEND_ARG_TYPE_INFO(0, trace, IS_ARRAY, 0)
ZEND_END_ARG_INFO()

static PHP_FUNCTION(Swow_Debug_buildTraceAsString)
{
    HashTable *trace;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_ARRAY_HT(trace)
    ZEND_PARSE_PARAMETERS_END();

    RETURN_STR(swow_debug_build_trace_as_string(trace));
}

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_Swow_Debug_block, 0, 1, IS_VOID, 0)
    ZEND_ARG_TYPE_INFO(0, timeout, IS_LONG, 0)
ZEND_END_ARG_INFO()

static PHP_FUNCTION(Swow_Debug_block)
{
    zend_long timeout;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_LONG(timeout)
    ZEND_PARSE_PARAMETERS_END();

    if (timeout <= 0) {
        zend_throw_error(NULL, "Timeout must be positive");
        RETURN_THROWS();
    }

    /* Use native sleep to block the thread (not hooked by Swow coroutine scheduler)
     * This simulates a real syscall blocking scenario for testing watchdog functionality */
#ifdef PHP_WIN32
    while (timeout > 0) {
        DWORD slice = (zend_ulong) timeout > (zend_ulong) MAXDWORD ? MAXDWORD : (DWORD) timeout;
        Sleep(slice);
        timeout -= (zend_long) slice;
    }
#else
    struct timespec ts = {
        .tv_sec = (time_t) (timeout / 1000),
        .tv_nsec = (long) ((timeout % 1000) * 1000000),
    };
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {
        /* retry interrupted sleep */
    }
#endif
}

static swow_interrupt_function_t original_zend_interrupt_function = NULL;
static void swow_debug_ext_stmt_interrupt_function(zend_execute_data *execute_data);

ZEND_BEGIN_ARG_WITH_RETURN_OBJ_INFO_EX(arginfo_Swow_Debug_registerExtendedStatementHandler, 0, 1, Swow\\\125tils\\Handler, 0)
    ZEND_ARG_TYPE_INFO(0, handler, IS_CALLABLE, 0)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, force, _IS_BOOL, 0, "false")
ZEND_END_ARG_INFO()

static PHP_FUNCTION(Swow_Debug_registerExtendedStatementHandler)
{
    swow_utils_handler_t *handler;
    swow_fcall_storage_t fcall;
    zval z_fcall;
    bool force = false;

    ZEND_PARSE_PARAMETERS_START(1, 2)
        SWOW_PARAM_FCALL(fcall)
        Z_PARAM_OPTIONAL
        Z_PARAM_BOOL(force)
    ZEND_PARSE_PARAMETERS_END();

    if (!(CG(compiler_options) & ZEND_COMPILE_EXTENDED_INFO)) {
        if (force) {
            if (!swow_debug_sampler_start()) {
                RETURN_THROWS();
            }
        } else {
            zend_throw_error(NULL, "Please re-run your program with \"-e\" option");
            RETURN_THROWS();
        }
    }

    ZVAL_PTR(&z_fcall, &fcall);
    handler = swow_utils_handler_create(&z_fcall);
    if (UNEXPECTED(handler == NULL)) {
        if (!EG(exception)) {
            swow_throw_exception_with_last(swow_exception_ce);
        }
        RETURN_THROWS();
    }

    swow_utils_handler_push_back_to(handler, &SWOW_DEBUG_G(extended_statement_handlers));

    RETURN_OBJ_COPY(&handler->std);
}

static const zend_function_entry swow_debug_functions[] = {
    PHP_FENTRY(Swow\\Debug\\buildTraceAsString, PHP_FN(Swow_Debug_buildTraceAsString), arginfo_Swow_Debug_buildTraceAsString, 0)
    PHP_FENTRY(Swow\\Debug\\block, PHP_FN(Swow_Debug_block), arginfo_Swow_Debug_block, 0)
    /* for breakpoint debugging  */
    PHP_FENTRY(Swow\\Debug\\registerExtendedStatementHandler, PHP_FN(Swow_Debug_registerExtendedStatementHandler), arginfo_Swow_Debug_registerExtendedStatementHandler, 0)
    PHP_FE_END
};

SWOW_API CAT_GLOBALS_DECLARE(swow_debug);

static bool is_zend_compile_extended_info_checked = false;
static bool is_zend_ext_stmt_handler_hooked = false;
static user_opcode_handler_t original_zend_ext_stmt_handler = NULL;

static bool swow_debug_call_extended_statement_handlers(void)
{
    swow_coroutine_t *s_coroutine = swow_coroutine_get_current();

    if (cat_queue_empty(&SWOW_DEBUG_G(extended_statement_handlers))) {
        return false;
    }
    if (EG(exception) != NULL) {
        return false;
    }
    if (s_coroutine->coroutine.flags & SWOW_COROUTINE_FLAG_DEBUGGING) {
        return false;
    }

    zend_fcall_info fci;
    zval retval;

    fci.size = sizeof(fci);
    ZVAL_UNDEF(&fci.function_name);
    fci.object = NULL;
    fci.param_count = 0;
    fci.named_params = NULL;
    fci.retval = &retval;

    s_coroutine->coroutine.flags |= SWOW_COROUTINE_FLAG_DEBUGGING;

    /* Copy the current handler pointers and retain each object so a callback
     * can remove itself or another handler without freeing the active node */
    swow_utils_handler_t *stack_handlers[8];
    swow_utils_handler_t **handlers = stack_handlers;
    size_t count = 0;
    size_t capacity = CAT_ARRAY_SIZE(stack_handlers);

    CAT_QUEUE_FOREACH_DATA_START(&SWOW_DEBUG_G(extended_statement_handlers), swow_utils_handler_t, node, handler) {
        if (UNEXPECTED(count == capacity)) {
            capacity *= 2;
            if (handlers == stack_handlers) {
                handlers = (swow_utils_handler_t **) safe_emalloc(capacity, sizeof(*handlers), 0);
                memcpy(handlers, stack_handlers, count * sizeof(*handlers));
            } else {
                handlers = (swow_utils_handler_t **) safe_erealloc(handlers, capacity, sizeof(*handlers), 0);
            }
        }
        GC_ADDREF(&handler->std);
        handlers[count++] = handler;
    } CAT_QUEUE_FOREACH_DATA_END();

    volatile bool bailout = false;
    ZVAL_UNDEF(&retval);
    zend_try {
        for (size_t i = 0; i < count; i++) {
            swow_utils_handler_t *handler = handlers[i];
            if (cat_queue_empty(&handler->node)) {
                continue;
            }
            ZVAL_UNDEF(&retval);
            (void) swow_call_function_anyway(&fci, &handler->fcall.fcc);
            zval tmp_retval;
            ZVAL_COPY_VALUE(&tmp_retval, &retval);
            ZVAL_UNDEF(&retval);
            zval_ptr_dtor(&tmp_retval);
            if (EG(exception) != NULL) {
                break;
            }
        }
    } zend_catch {
        bailout = true;
    } zend_end_try();
    zval_ptr_dtor(&retval);

    for (size_t i = 0; i < count; i++) {
        zend_object_release(&handlers[i]->std);
    }
    if (UNEXPECTED(handlers != stack_handlers)) {
        efree(handlers);
    }

    s_coroutine->coroutine.flags ^= SWOW_COROUTINE_FLAG_DEBUGGING;

    if (UNEXPECTED(bailout)) {
        zend_bailout();
    }

    return true;
}

static int swow_debug_ext_stmt_handler(zend_execute_data *execute_data)
{
    (void) swow_debug_call_extended_statement_handlers();

    if (original_zend_ext_stmt_handler != NULL) {
        return original_zend_ext_stmt_handler(execute_data);
    }

    return ZEND_USER_OPCODE_DISPATCH;
}

static void swow_debug_ext_stmt_interrupt_function(zend_execute_data *execute_data)
{
    bool rearm_sampler = false;

    if (SWOW_G(runtime_state) == SWOW_RUNTIME_STATE_RUNNING && SWOW_DEBUG_G(sampler) != NULL &&
        !(swow_coroutine_get_current()->coroutine.flags & SWOW_COROUTINE_FLAG_DEBUGGING)) {
        /* Re-arming vm_interrupt here can re-enter the VM without executing an
         * opcode. Pause sampling while callbacks run, then wait a full interval. */
#if PHP_VERSION_ID < 80400
        const zend_op *interrupted_opline = (EG(exception) == NULL &&
            execute_data != NULL &&
            execute_data->func != NULL &&
            ZEND_USER_CODE(execute_data->func->common.type))
            ? execute_data->opline
            : NULL;
#endif
        swow_debug_sampler_set_armed(false);
        (void) swow_debug_call_extended_statement_handlers();
#if PHP_VERSION_ID < 80400
        if (UNEXPECTED(EG(exception) != NULL) &&
            interrupted_opline != NULL &&
            (uintptr_t) interrupted_opline > (uintptr_t) execute_data->func->op_array.opcodes &&
            (uintptr_t) interrupted_opline < (uintptr_t) (execute_data->func->op_array.opcodes + execute_data->func->op_array.last)) {
            const zend_op_array *op_array = &execute_data->func->op_array;
            const zend_op *prev_op = interrupted_opline - 1;
            if ((prev_op->opcode == ZEND_DO_ICALL ||
                 prev_op->opcode == ZEND_DO_UCALL ||
                 prev_op->opcode == ZEND_DO_FCALL ||
                 prev_op->opcode == ZEND_DO_FCALL_BY_NAME) &&
                (prev_op->result_type & (IS_TMP_VAR | IS_VAR))) {
                uint32_t op_num = (uint32_t) (interrupted_opline - op_array->opcodes);
                uint32_t var_num = prev_op->result.var;
                bool has_live_range = false;
                for (int i = 0; i < op_array->last_live_range; i++) {
                    const zend_live_range *range = &op_array->live_range[i];
                    if ((range->var & ~ZEND_LIVE_MASK) == var_num &&
                        range->start <= op_num && op_num < range->end) {
                        has_live_range = true;
                        break;
                    }
                }
                if (!has_live_range) {
                    zval *res = ZEND_CALL_VAR(execute_data, var_num);
                    zval tmp;
                    ZVAL_COPY_VALUE(&tmp, res);
                    ZVAL_UNDEF(res);
                    zval_ptr_dtor(&tmp);
                }
            }
        }
#endif
        if (cat_queue_empty(&SWOW_DEBUG_G(extended_statement_handlers))) {
            (void) swow_debug_sampler_stop();
        } else {
            rearm_sampler = true;
        }
    }

    if (original_zend_interrupt_function != NULL) {
        original_zend_interrupt_function(execute_data);
    }
    if (rearm_sampler) {
        swow_debug_sampler_set_armed(true);
    }
}

zend_result swow_debug_module_init(INIT_FUNC_ARGS)
{
    CAT_GLOBALS_REGISTER(swow_debug);

    if (zend_register_functions(NULL, swow_debug_functions, NULL, type) != SUCCESS) {
        return FAILURE;
    }

    original_zend_interrupt_function = zend_interrupt_function;
    zend_interrupt_function = swow_debug_ext_stmt_interrupt_function;

    return SUCCESS;
}

zend_result swow_debug_module_shutdown(INIT_FUNC_ARGS)
{
    if (zend_interrupt_function == swow_debug_ext_stmt_interrupt_function) {
        zend_interrupt_function = original_zend_interrupt_function;
    }
    CAT_GLOBALS_UNREGISTER(swow_debug);

    return SUCCESS;
}

zend_result swow_debug_runtime_init(INIT_FUNC_ARGS)
{
    cat_queue_init(&SWOW_DEBUG_G(extended_statement_handlers));
    SWOW_DEBUG_G(sampler) = NULL;

    /* ZEND_COMPILE_EXTENDED_INFO is set after MINIT, so we can only check it in RINIT */
    if (!is_zend_compile_extended_info_checked) {
        if (CG(compiler_options) & ZEND_COMPILE_EXTENDED_INFO) {
            original_zend_ext_stmt_handler = zend_get_user_opcode_handler(ZEND_EXT_STMT);
            (void) zend_set_user_opcode_handler(ZEND_EXT_STMT, swow_debug_ext_stmt_handler);
            is_zend_ext_stmt_handler_hooked = true;
        }
        is_zend_compile_extended_info_checked = true;
    }

    return SUCCESS;
}

zend_result swow_debug_runtime_shutdown(INIT_FUNC_ARGS)
{
    (void) swow_debug_sampler_stop();
    swow_utils_handlers_release(&SWOW_DEBUG_G(extended_statement_handlers));

    if (is_zend_ext_stmt_handler_hooked) {
        (void) zend_set_user_opcode_handler(ZEND_EXT_STMT, original_zend_ext_stmt_handler);
    }

    return SUCCESS;
}
