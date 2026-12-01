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

/*
 * Breakpoint registry, resolution, dispatch, pausing and stepping.
 *
 * Everything here belongs to the PHP thread that created it: breakpoints,
 * traps, steps and paused coroutines live in per-thread globals. Only the
 * patched handlers are shared (see swow_breakpoint_trap.c), and a trap hit
 * by a thread or process without a matching record just continues.
 *
 * Location rules (no "-e", so there are no ZEND_EXT_STMT markers):
 * - A statement entry is the first dispatchable opline of each run of
 *   oplines with the same line number; a line breakpoint traps all entries
 *   of the first executable line at or after the requested one. A loop
 *   header line therefore stops on every iteration.
 * - Function entry traps the first opline after RECV*; function exit traps
 *   every RETURN/RETURN_BY_REF/GENERATOR_RETURN (exceptions do not hit).
 *
 * Pausing yields the hitting coroutine after the hit handler returned, so
 * the paused coroutine's top frame is the business frame and other
 * coroutines keep running. Stepping arms temporary traps that only stop
 * the stepping coroutine:
 *
 * | Mode | Temporary traps                                   | Stops at          |
 * | ---- | ------------------------------------------------- | ----------------- |
 * | over | statement entries of the frame, caller resume op  | either            |
 * | into | as over, plus calls of the frame -> callee entry  | either or callee  |
 * | out  | caller resume op                                  | caller resume op  |
 */

#include "swow_breakpoint.h"

#include "zend_exceptions.h"

#ifndef PHP_WIN32
# include <pthread.h>
#endif

#define SWOW_BP_KEY(pointer) ((zend_ulong) (uintptr_t) (pointer))
#define SWOW_BP_JIT_MESSAGE  "opcache.jit is enabled; code compiled by JIT bypasses breakpoints"
#define SWOW_BP_OPTIMIZER_MESSAGE "the opcache optimizer is enabled; removed dead stores and merged statements may make line breakpoints and variables differ from the source, set opcache.optimization_level=0 in the process to debug"

typedef enum swow_bp_kind_e {
    SWOW_BP_KIND_LINE = 1,
    SWOW_BP_KIND_FUNCTION,
    SWOW_BP_KIND_FUNCTION_EXIT,
    SWOW_BP_KIND_EXCEPTION,
} swow_bp_kind_t;

typedef enum swow_bp_action_e {
    SWOW_BP_ACTION_PAUSE = 1,
    SWOW_BP_ACTION_LOG,
} swow_bp_action_t;

typedef enum swow_bp_hit_op_e {
    SWOW_BP_HIT_ALWAYS,
    SWOW_BP_HIT_EQUAL,
    SWOW_BP_HIT_GREATER,
    SWOW_BP_HIT_GREATER_OR_EQUAL,
    SWOW_BP_HIT_MULTIPLE,
} swow_bp_hit_op_t;

typedef enum swow_bp_step_mode_e {
    SWOW_BP_STEP_INTO = 1,
    SWOW_BP_STEP_OVER,
    SWOW_BP_STEP_OUT,
} swow_bp_step_mode_t;

/* roles of a temporary trap, combined as a bit mask per opline */
enum {
    SWOW_BP_STEP_TRAP_STATEMENT = 1 << 0,
    SWOW_BP_STEP_TRAP_CALL = 1 << 1,
    SWOW_BP_STEP_TRAP_RESUME = 1 << 2,
    SWOW_BP_STEP_TRAP_ENTRY = 1 << 3,
};

typedef struct swow_bp_s {
    zend_long id;
    swow_bp_kind_t kind;
    swow_bp_action_t action;
    zend_string *file;
    uint32_t line;
    uint32_t resolved_line;
    zend_string *class_name;     /* function kinds, NULL for plain functions */
    zend_string *function_name;
    zend_string *exception_class; /* lowercase */
    swow_bp_expr_t *condition;
    swow_bp_hit_op_t hit_op;
    zend_long hit_value;
    HashTable *coroutine_ids;
    swow_bp_template_t *log_message;
    zend_long max_hits;
    zend_long hit_count;         /* times the location was reached with a true condition */
    zend_long action_count;      /* times the action ran */
    bool verified;
    bool error_reported;
    zend_string *message;
    HashTable traps;             /* opline keys */
    zval spec;
} swow_bp_t;

typedef struct swow_bp_trap_s {
    zend_op *opline;
    swow_bp_handler_t original;
    uint32_t step_refs;
    uint32_t *pin;
    HashTable breakpoints;       /* id => swow_bp_t */
} swow_bp_trap_t;

/* Keeps a non-persistent op_array (top-level code or closure definition
 * without opcache) alive while traps point into it: the engine frees those
 * opcodes as soon as the include finishes. */
typedef struct swow_bp_pin_s {
    zend_op_array op_array;
    uint32_t uses;
} swow_bp_pin_t;

typedef struct swow_bp_step_s {
    swow_bp_step_mode_t mode;
    zend_execute_data *frame;
    zend_execute_data *caller;
    const zend_op *resume;
    HashTable traps;             /* opline key => role mask */
} swow_bp_step_t;

typedef struct swow_bp_hit_s {
    const char *reason;
    zend_long id;
    zend_long hit_count;
    zend_string *log_message;
    zend_string *error;
    zend_object *exception;
} swow_bp_hit_t;

CAT_GLOBALS_STRUCT_BEGIN(swow_breakpoint) {
    bool running;
    zend_long next_id;
    uint32_t watching_count;     /* line/function breakpoints resolving new code */
    uint32_t exception_count;
    HashTable breakpoints;       /* id => swow_bp_t */
    HashTable traps;             /* opline key => swow_bp_trap_t */
    HashTable pins;              /* refcount pointer => swow_bp_pin_t */
    HashTable steps;             /* coroutine id => swow_bp_step_t */
    HashTable paused;            /* coroutine id => frame (zend_execute_data *) */
    zval hit_handler;
} CAT_GLOBALS_STRUCT_END(swow_breakpoint);

CAT_GLOBALS_DECLARE(swow_breakpoint);

#define SWOW_BP_G(x) CAT_GLOBALS_GET(swow_breakpoint, x)

SWOW_API zend_class_entry *swow_breakpoints_ce;

static zend_op_array *(*swow_bp_original_compile_file)(zend_file_handle *file_handle, int type);
static void (*swow_bp_original_throw_exception_hook)(zend_object *exception);
static swow_interrupt_function_t swow_bp_original_interrupt_function;

static void swow_bp_remove(swow_bp_t *bp);

/* {{{ helpers */

static zend_execute_data *swow_bp_user_frame(zend_execute_data *execute_data)
{
    while (execute_data != NULL && (execute_data->func == NULL || !ZEND_USER_CODE(execute_data->func->common.type))) {
        execute_data = execute_data->prev_execute_data;
    }
    return execute_data;
}

static bool swow_bp_is_dispatchable(const zend_op_array *op_array, const zend_op *opline)
{
    switch (opline->opcode) {
        case ZEND_OP_DATA:
        case ZEND_RECV:
        case ZEND_RECV_INIT:
        case ZEND_RECV_VARIADIC:
        case ZEND_EXT_STMT:
        case ZEND_EXT_FCALL_BEGIN:
        case ZEND_EXT_FCALL_END:
        case ZEND_EXT_NOP:
        case ZEND_NOP:
            return false;
        case ZEND_JMPZ:
        case ZEND_JMPNZ:
        case ZEND_JMPZ_EX:
        case ZEND_JMPNZ_EX:
            /* consumed by the preceding comparison (smart branch) */
            return !(opline > op_array->opcodes && (opline[-1].result_type & (IS_SMART_BRANCH_JMPZ | IS_SMART_BRANCH_JMPNZ)));
        default:
            return true;
    }
}

/* Statement entry of the run starting at index, or NULL if the run has no
 * dispatchable opline. */
static zend_op *swow_bp_statement_entry(zend_op_array *op_array, uint32_t index)
{
    uint32_t lineno = op_array->opcodes[index].lineno;
    for (uint32_t i = index; i < op_array->last && op_array->opcodes[i].lineno == lineno; i++) {
        if (swow_bp_is_dispatchable(op_array, &op_array->opcodes[i])) {
            return &op_array->opcodes[i];
        }
    }
    return NULL;
}

#define SWOW_BP_FOREACH_STATEMENT(op_array, opline) do { \
    for (uint32_t _i = 0; _i < (op_array)->last; _i++) { \
        if (_i > 0 && (op_array)->opcodes[_i].lineno == (op_array)->opcodes[_i - 1].lineno) { \
            continue; \
        } \
        zend_op *opline = swow_bp_statement_entry(op_array, _i); \
        if (opline == NULL) { \
            continue; \
        }

#define SWOW_BP_FOREACH_STATEMENT_END() \
    } \
} while (0)

static zend_op *swow_bp_function_entry(zend_op_array *op_array)
{
    for (uint32_t i = 0; i < op_array->last; i++) {
        zend_op *opline = &op_array->opcodes[i];
        if (opline->opcode != ZEND_RECV && opline->opcode != ZEND_RECV_INIT && opline->opcode != ZEND_RECV_VARIADIC &&
            opline->opcode != ZEND_EXT_STMT && opline->opcode != ZEND_EXT_NOP) {
            return opline;
        }
    }
    return NULL;
}

static bool swow_bp_is_call(const zend_op *opline)
{
    return opline->opcode == ZEND_DO_FCALL || opline->opcode == ZEND_DO_UCALL || opline->opcode == ZEND_DO_FCALL_BY_NAME;
}

static zend_string *swow_bp_function_name(zend_execute_data *execute_data)
{
    zend_function *function = execute_data->func;
    if (function->common.function_name == NULL) {
        return zend_string_init(ZEND_STRL("{main}"), 0);
    }
    if (function->common.scope != NULL) {
        return zend_strpprintf(0, "%s%s%s", ZSTR_VAL(function->common.scope->name),
            Z_TYPE(execute_data->This) == IS_OBJECT ? "->" : "::", ZSTR_VAL(function->common.function_name));
    }
    return zend_string_copy(function->common.function_name);
}
/* }}} */

/* {{{ pins and traps */

static bool swow_bp_needs_pin(const zend_op_array *op_array)
{
    /* functions and methods live until the end of the request (after our
     * RSHUTDOWN); persisted op_arrays (refcount == NULL) live in opcache */
    return op_array->refcount != NULL && (op_array->function_name == NULL || (op_array->fn_flags & ZEND_ACC_CLOSURE));
}

static void swow_bp_pin(zend_op_array *op_array)
{
    swow_bp_pin_t *pin = zend_hash_index_find_ptr(&SWOW_BP_G(pins), SWOW_BP_KEY(op_array->refcount));
    if (pin != NULL) {
        pin->uses++;
        return;
    }
    pin = emalloc(sizeof(*pin));
    (*op_array->refcount)++;
    pin->op_array = *op_array;
    /* destroy_op_array() releases these before the refcount check; the
     * owner already did, the copy only holds the opcodes reference */
    pin->op_array.function_name = NULL;
    pin->op_array.fn_flags &= ~ZEND_ACC_HEAP_RT_CACHE;
#if PHP_VERSION_ID < 80100
    pin->op_array.static_variables = NULL;
#endif
    pin->uses = 1;
    zend_hash_index_add_new_ptr(&SWOW_BP_G(pins), SWOW_BP_KEY(op_array->refcount), pin);
}

static void swow_bp_unpin(uint32_t *refcount)
{
    swow_bp_pin_t *pin = zend_hash_index_find_ptr(&SWOW_BP_G(pins), SWOW_BP_KEY(refcount));
    ZEND_ASSERT(pin != NULL);
    if (--pin->uses > 0) {
        return;
    }
    zend_hash_index_del(&SWOW_BP_G(pins), SWOW_BP_KEY(refcount));
    destroy_op_array(&pin->op_array);
    efree(pin);
}

static swow_bp_trap_t *swow_bp_trap_find(const zend_op *opline)
{
    return zend_hash_index_find_ptr(&SWOW_BP_G(traps), SWOW_BP_KEY(opline));
}

static swow_bp_trap_t *swow_bp_trap_acquire(zend_op_array *op_array, zend_op *opline, const char **error)
{
    swow_bp_trap_t *trap = swow_bp_trap_find(opline);
    if (trap != NULL) {
        return trap;
    }
    if (swow_bp_trap_jit_enabled()) {
        *error = SWOW_BP_JIT_MESSAGE;
        return NULL;
    }
    if (!swow_bp_trap_is_supported(error)) {
        return NULL;
    }
    swow_bp_handler_t original;
    if (!swow_bp_trap_arm(opline, &original, error)) {
        return NULL;
    }
    trap = emalloc(sizeof(*trap));
    trap->opline = opline;
    trap->original = original;
    trap->step_refs = 0;
    trap->pin = NULL;
    zend_hash_init(&trap->breakpoints, 4, NULL, NULL, 0);
    if (swow_bp_needs_pin(op_array)) {
        swow_bp_pin(op_array);
        trap->pin = op_array->refcount;
    }
    zend_hash_index_add_new_ptr(&SWOW_BP_G(traps), SWOW_BP_KEY(opline), trap);
    return trap;
}

static void swow_bp_trap_release_if_unused(swow_bp_trap_t *trap)
{
    if (zend_hash_num_elements(&trap->breakpoints) > 0 || trap->step_refs > 0) {
        return;
    }
    swow_bp_trap_disarm(trap->opline, trap->original);
    zend_hash_index_del(&SWOW_BP_G(traps), SWOW_BP_KEY(trap->opline));
    if (trap->pin != NULL) {
        swow_bp_unpin(trap->pin);
    }
    zend_hash_destroy(&trap->breakpoints);
    efree(trap);
}
/* }}} */

/* {{{ attach / detach */

static void swow_bp_set_message(swow_bp_t *bp, const char *message)
{
    if (bp->message != NULL) {
        zend_string_release(bp->message);
        bp->message = NULL;
    }
    if (message != NULL) {
        bp->message = zend_string_init(message, strlen(message), 0);
    }
}

static bool swow_bp_attach(swow_bp_t *bp, zend_op_array *op_array, zend_op *opline)
{
    if (zend_hash_index_exists(&bp->traps, SWOW_BP_KEY(opline))) {
        return true;
    }
    const char *error = NULL;
    swow_bp_trap_t *trap = swow_bp_trap_acquire(op_array, opline, &error);
    if (trap == NULL) {
        swow_bp_set_message(bp, error);
        return false;
    }
    zend_hash_index_add_new_ptr(&trap->breakpoints, bp->id, bp);
    zend_hash_index_add_empty_element(&bp->traps, SWOW_BP_KEY(opline));
    return true;
}

static void swow_bp_detach_all(swow_bp_t *bp)
{
    zend_ulong key;
    ZEND_HASH_FOREACH_NUM_KEY(&bp->traps, key) {
        swow_bp_trap_t *trap = zend_hash_index_find_ptr(&SWOW_BP_G(traps), key);
        if (trap != NULL) {
            zend_hash_index_del(&trap->breakpoints, bp->id);
            swow_bp_trap_release_if_unused(trap);
        }
    } ZEND_HASH_FOREACH_END();
    zend_hash_clean(&bp->traps);
}
/* }}} */

/* {{{ resolution */

typedef struct swow_bp_op_arrays_s {
    zend_op_array **items;
    uint32_t count;
    uint32_t capacity;
    HashTable visited;           /* opcodes pointers */
} swow_bp_op_arrays_t;

static void swow_bp_op_arrays_init(swow_bp_op_arrays_t *list)
{
    list->items = NULL;
    list->count = list->capacity = 0;
    zend_hash_init(&list->visited, 64, NULL, NULL, 0);
}

static void swow_bp_op_arrays_destroy(swow_bp_op_arrays_t *list)
{
    if (list->items != NULL) {
        efree(list->items);
    }
    zend_hash_destroy(&list->visited);
}

static void swow_bp_collect_op_array(swow_bp_op_arrays_t *list, zend_op_array *op_array)
{
    if (op_array->type != ZEND_USER_FUNCTION || op_array->opcodes == NULL || op_array->filename == NULL) {
        return;
    }
    /* inherited methods, trait copies and closures share their opcodes */
    if (zend_hash_index_add_empty_element(&list->visited, SWOW_BP_KEY(op_array->opcodes)) == NULL) {
        return;
    }
    if (list->count == list->capacity) {
        list->capacity = list->capacity == 0 ? 64 : list->capacity * 2;
        list->items = erealloc(list->items, sizeof(*list->items) * list->capacity);
    }
    list->items[list->count++] = op_array;
#if PHP_VERSION_ID >= 80100
    for (uint32_t i = 0; i < op_array->num_dynamic_func_defs; i++) {
        swow_bp_collect_op_array(list, op_array->dynamic_func_defs[i]);
    }
#endif
}

static void swow_bp_collect_function_table(swow_bp_op_arrays_t *list, HashTable *ht, uint32_t from)
{
    if (HT_IS_PACKED(ht)) {
        return;
    }
    for (uint32_t idx = from; idx < ht->nNumUsed; idx++) {
        Bucket *bucket = ht->arData + idx;
        if (Z_TYPE(bucket->val) == IS_UNDEF) {
            continue;
        }
        zend_function *function = Z_PTR(bucket->val);
        if (function->type == ZEND_USER_FUNCTION) {
            swow_bp_collect_op_array(list, &function->op_array);
        }
    }
}

static void swow_bp_collect_class_table(swow_bp_op_arrays_t *list, HashTable *ht, uint32_t from)
{
    if (HT_IS_PACKED(ht)) {
        return;
    }
    for (uint32_t idx = from; idx < ht->nNumUsed; idx++) {
        Bucket *bucket = ht->arData + idx;
        if (Z_TYPE(bucket->val) != IS_PTR) {
            continue; /* class aliases are IS_ALIAS_PTR */
        }
        zend_class_entry *ce = Z_PTR(bucket->val);
        if (ce->type != ZEND_USER_CLASS) {
            continue;
        }
        zend_function *function;
        ZEND_HASH_FOREACH_PTR(&ce->function_table, function) {
            if (function->type == ZEND_USER_FUNCTION) {
                swow_bp_collect_op_array(list, &function->op_array);
            }
        } ZEND_HASH_FOREACH_END();
    }
}

static void swow_bp_resolve_line(swow_bp_t *bp, swow_bp_op_arrays_t *list)
{
    uint32_t best = 0;
    for (uint32_t i = 0; i < list->count; i++) {
        zend_op_array *op_array = list->items[i];
        if (!zend_string_equals(op_array->filename, bp->file)) {
            continue;
        }
        if (op_array->function_name != NULL && (bp->line < op_array->line_start || bp->line > op_array->line_end)) {
            continue;
        }
        SWOW_BP_FOREACH_STATEMENT(op_array, opline) {
            if (opline->lineno >= bp->line && (best == 0 || opline->lineno < best)) {
                best = opline->lineno;
            }
        } SWOW_BP_FOREACH_STATEMENT_END();
    }
    if (best == 0) {
        return;
    }
    bool attached = false;
    for (uint32_t i = 0; i < list->count; i++) {
        zend_op_array *op_array = list->items[i];
        if (!zend_string_equals(op_array->filename, bp->file)) {
            continue;
        }
        SWOW_BP_FOREACH_STATEMENT(op_array, opline) {
            if (opline->lineno == best && swow_bp_attach(bp, op_array, opline)) {
                attached = true;
            }
        } SWOW_BP_FOREACH_STATEMENT_END();
    }
    if (attached) {
        bp->verified = true;
        bp->resolved_line = best;
        swow_bp_set_message(bp, NULL);
    }
}

static bool swow_bp_function_matches(const swow_bp_t *bp, const zend_op_array *op_array)
{
    if (op_array->function_name == NULL || !zend_string_equals_ci(op_array->function_name, bp->function_name)) {
        return false;
    }
    if (bp->class_name == NULL) {
        return op_array->scope == NULL;
    }
    if (op_array->scope != NULL && zend_string_equals_ci(op_array->scope->name, bp->class_name)) {
        return true;
    }
    /* "Child::method" may name a method that Child inherits or takes from a
     * trait: its op_array has another scope (or is a trait copy skipped by the
     * opcodes de-duplication), but Child's method table points at the same
     * opcodes. The lookup never autoloads. */
    zend_class_entry *ce = zend_hash_find_ptr_lc(EG(class_table), bp->class_name);
    if (ce == NULL) {
        return false;
    }
    zend_function *function = zend_hash_find_ptr_lc(&ce->function_table, bp->function_name);
    return function != NULL && function->type == ZEND_USER_FUNCTION && function->op_array.opcodes == op_array->opcodes;
}

static void swow_bp_resolve_function(swow_bp_t *bp, swow_bp_op_arrays_t *list)
{
    bool attached = false;
    for (uint32_t i = 0; i < list->count; i++) {
        zend_op_array *op_array = list->items[i];
        if (!swow_bp_function_matches(bp, op_array)) {
            continue;
        }
        if (bp->kind == SWOW_BP_KIND_FUNCTION) {
            zend_op *entry = swow_bp_function_entry(op_array);
            if (entry != NULL && swow_bp_attach(bp, op_array, entry)) {
                attached = true;
            }
        } else {
            for (uint32_t j = 0; j < op_array->last; j++) {
                zend_op *opline = &op_array->opcodes[j];
                if ((opline->opcode == ZEND_RETURN || opline->opcode == ZEND_RETURN_BY_REF || opline->opcode == ZEND_GENERATOR_RETURN) &&
                    swow_bp_attach(bp, op_array, opline)) {
                    attached = true;
                }
            }
        }
        if (attached) {
            bp->verified = true;
            bp->resolved_line = op_array->line_start;
            swow_bp_set_message(bp, NULL);
        }
    }
}

static void swow_bp_resolve(swow_bp_t *bp, swow_bp_op_arrays_t *list)
{
    if (bp->kind == SWOW_BP_KIND_LINE) {
        swow_bp_resolve_line(bp, list);
    } else if (bp->kind == SWOW_BP_KIND_FUNCTION || bp->kind == SWOW_BP_KIND_FUNCTION_EXIT) {
        swow_bp_resolve_function(bp, list);
    }
}

/* New code is resolved against breakpoints that are still watching: line
 * breakpoints keep watching their file (it may be included again after
 * invalidation), function breakpoints their function. */
static zend_op_array *swow_bp_compile_file(zend_file_handle *file_handle, int type)
{
    if (!SWOW_BP_G(running) || SWOW_BP_G(watching_count) == 0) {
        return swow_bp_original_compile_file(file_handle, type);
    }
    uint32_t functions = EG(function_table)->nNumUsed;
    uint32_t classes = EG(class_table)->nNumUsed;
    zend_op_array *op_array = swow_bp_original_compile_file(file_handle, type);
    if (op_array == NULL || !SWOW_BP_G(running)) {
        return op_array;
    }
    swow_bp_op_arrays_t list;
    swow_bp_op_arrays_init(&list);
    swow_bp_collect_op_array(&list, op_array);
    swow_bp_collect_function_table(&list, EG(function_table), functions);
    swow_bp_collect_class_table(&list, EG(class_table), classes);
    if (list.count > 0) {
        swow_bp_t *bp;
        ZEND_HASH_FOREACH_PTR(&SWOW_BP_G(breakpoints), bp) {
            swow_bp_resolve(bp, &list);
        } ZEND_HASH_FOREACH_END();
    }
    swow_bp_op_arrays_destroy(&list);
    return op_array;
}

/* The hook must wrap opcache's, never the other way round:
 * | opcache wraps us       | we see the temporary op_arrays of a cache miss, |
 * |                        | which opcache copies to SHM and frees, and      |
 * |                        | nothing at all on a cache hit                   |
 * | we wrap opcache        | we see what will run: SHM code or a plain       |
 * |                        | compile, hits and misses alike                  |
 * opcache installs its hook in its post-startup callback after calling the
 * previous one (ours, had we used it), so the hook is installed once at the
 * first request, when every startup hook is in place. */
static void swow_bp_install_compile_hook(void)
{
    swow_bp_original_compile_file = zend_compile_file;
    zend_compile_file = swow_bp_compile_file;
}
/* }}} */

/* {{{ hit notification and pausing */

/* indexed by swow_bp_kind_t - 1; also the names accepted for "kind" */
static const char *const swow_bp_kind_names[] = { "line", "function", "functionExit", "exception" };

static const char *swow_bp_kind_name(swow_bp_kind_t kind)
{
    return swow_bp_kind_names[kind - 1];
}

static void swow_bp_notify(swow_coroutine_t *s_coroutine, const swow_bp_hit_t *hit, zend_execute_data *frame, const zend_op *opline)
{
    if (Z_TYPE(SWOW_BP_G(hit_handler)) == IS_UNDEF) {
        return;
    }
    zval z_hit, retval;
    array_init(&z_hit);
    add_assoc_long(&z_hit, "id", hit->id);
    if (hit->id != 0) {
        /* the breakpoint may already be gone (maxHits reached): kind is then omitted */
        const swow_bp_t *bp = zend_hash_index_find_ptr(&SWOW_BP_G(breakpoints), hit->id);
        if (bp != NULL) {
            add_assoc_string(&z_hit, "kind", (char *) swow_bp_kind_name(bp->kind));
        }
    }
    add_assoc_string(&z_hit, "reason", (char *) hit->reason);
    add_assoc_long(&z_hit, "coroutineId", (zend_long) s_coroutine->coroutine.id);
    if (frame != NULL) {
        add_assoc_str(&z_hit, "file", zend_string_copy(frame->func->op_array.filename));
        add_assoc_long(&z_hit, "line", (zend_long) (opline != NULL ? opline : frame->opline)->lineno);
        add_assoc_str(&z_hit, "function", swow_bp_function_name(frame));
    }
    add_assoc_long(&z_hit, "hitCount", hit->hit_count);
    if (hit->log_message != NULL) {
        add_assoc_str(&z_hit, "logMessage", zend_string_copy(hit->log_message));
    }
    if (hit->error != NULL) {
        add_assoc_str(&z_hit, "error", zend_string_copy(hit->error));
    }
    if (hit->exception != NULL) {
        zval z_exception, rv;
        array_init(&z_exception);
        add_assoc_str(&z_exception, "class", zend_string_copy(hit->exception->ce->name));
        if (instanceof_function(hit->exception->ce, zend_ce_throwable)) {
            /* declared property: read without magic */
            zval *message = zend_read_property_ex(hit->exception->ce, hit->exception, ZSTR_KNOWN(ZEND_STR_MESSAGE), true, &rv);
            if (Z_TYPE_P(message) == IS_STRING) {
                add_assoc_str(&z_exception, "message", zend_string_copy(Z_STR_P(message)));
            }
        }
        add_assoc_zval(&z_hit, "exception", &z_exception);
    }

    zend_fcall_info fci;
    zend_fcall_info_cache fcc;
    if (zend_fcall_info_init(&SWOW_BP_G(hit_handler), 0, &fci, &fcc, NULL, NULL) == SUCCESS) {
        uint32_t debugging = s_coroutine->coroutine.flags & SWOW_COROUTINE_FLAG_DEBUGGING;
        s_coroutine->coroutine.flags |= SWOW_COROUTINE_FLAG_DEBUGGING;
        fci.params = &z_hit;
        fci.param_count = 1;
        fci.retval = &retval;
        ZVAL_UNDEF(&retval);
        (void) swow_call_function_anyway(&fci, &fcc);
        zval_ptr_dtor(&retval);
        s_coroutine->coroutine.flags = (s_coroutine->coroutine.flags & ~SWOW_COROUTINE_FLAG_DEBUGGING) | debugging;
    }
    zval_ptr_dtor(&z_hit);
}

static void swow_bp_step_finish(cat_coroutine_id_t id);

/* Yields the current coroutine until resume()/step() releases it, or until
 * it is killed (EG(exception) is set on return then). */
static void swow_bp_pause(swow_coroutine_t *s_coroutine, const swow_bp_hit_t *hit, zend_execute_data *frame, const zend_op *opline)
{
    cat_coroutine_id_t id = s_coroutine->coroutine.id;
    swow_bp_step_finish(id);
    zend_hash_index_update_ptr(&SWOW_BP_G(paused), id, frame);
    swow_bp_notify(s_coroutine, hit, frame, opline);
    if (EG(exception) != NULL) {
        zend_hash_index_del(&SWOW_BP_G(paused), id);
        return;
    }
    /* someone else may resume us without going through the engine */
    while (zend_hash_index_exists(&SWOW_BP_G(paused), id)) {
        (void) swow_coroutine_yield(NULL, NULL);
        if (EG(exception) != NULL || !SWOW_BP_G(running)) {
            zend_hash_index_del(&SWOW_BP_G(paused), id);
            break;
        }
    }
}
/* }}} */

/* {{{ stepping */

static void swow_bp_step_finish(cat_coroutine_id_t id)
{
    swow_bp_step_t *step = zend_hash_index_find_ptr(&SWOW_BP_G(steps), id);
    if (step == NULL) {
        return;
    }
    zend_ulong key;
    ZEND_HASH_FOREACH_NUM_KEY(&step->traps, key) {
        swow_bp_trap_t *trap = zend_hash_index_find_ptr(&SWOW_BP_G(traps), key);
        if (trap != NULL) {
            trap->step_refs--;
            swow_bp_trap_release_if_unused(trap);
        }
    } ZEND_HASH_FOREACH_END();
    zend_hash_destroy(&step->traps);
    zend_hash_index_del(&SWOW_BP_G(steps), id);
    efree(step);
}

static void swow_bp_step_arm(swow_bp_step_t *step, zend_op_array *op_array, zend_op *opline, zend_long role)
{
    zval *roles = zend_hash_index_find(&step->traps, SWOW_BP_KEY(opline));
    if (roles != NULL) {
        Z_LVAL_P(roles) |= role;
        return;
    }
    const char *error;
    swow_bp_trap_t *trap = swow_bp_trap_acquire(op_array, opline, &error);
    if (trap == NULL) {
        return;
    }
    trap->step_refs++;
    zval z_role;
    ZVAL_LONG(&z_role, role);
    zend_hash_index_add_new(&step->traps, SWOW_BP_KEY(opline), &z_role);
}

/* Steps of coroutines that ended without stopping keep their traps armed;
 * drop them when another coroutine runs into such a trap. */
static void swow_bp_step_collect_dead(void)
{
    zend_ulong id;
    ZEND_HASH_FOREACH_NUM_KEY(&SWOW_BP_G(steps), id) {
        swow_coroutine_t *s_coroutine = swow_coroutine_get_by_id((cat_coroutine_id_t) id);
        if (s_coroutine == NULL || !swow_coroutine_is_alive(s_coroutine)) {
            swow_bp_step_finish((cat_coroutine_id_t) id);
        }
    } ZEND_HASH_FOREACH_END();
}

/* Returns whether the stepping coroutine has to stop at this opline. */
static bool swow_bp_step_check(swow_coroutine_t *s_coroutine, zend_execute_data *execute_data, const zend_op *opline)
{
    swow_bp_step_t *step = zend_hash_index_find_ptr(&SWOW_BP_G(steps), s_coroutine->coroutine.id);
    if (step == NULL) {
        swow_bp_step_collect_dead();
        return false;
    }
    zval *roles = zend_hash_index_find(&step->traps, SWOW_BP_KEY(opline));
    if (roles == NULL) {
        return false;
    }
    zend_long role = Z_LVAL_P(roles);
    if ((role & SWOW_BP_STEP_TRAP_RESUME) && execute_data == step->caller && opline == step->resume) {
        return true;
    }
    if (step->mode == SWOW_BP_STEP_OUT) {
        return false;
    }
    if ((role & SWOW_BP_STEP_TRAP_STATEMENT) && execute_data == step->frame) {
        return true;
    }
    if (step->mode == SWOW_BP_STEP_INTO) {
        if (role & SWOW_BP_STEP_TRAP_ENTRY) {
            return true;
        }
        if ((role & SWOW_BP_STEP_TRAP_CALL) && execute_data == step->frame) {
            zend_execute_data *call = execute_data->call;
            if (call != NULL && call->func != NULL && call->func->type == ZEND_USER_FUNCTION) {
                zend_op_array *callee = &call->func->op_array;
                zend_op *entry = swow_bp_function_entry(callee);
                if (entry != NULL) {
                    swow_bp_step_arm(step, callee, entry, SWOW_BP_STEP_TRAP_ENTRY);
                }
            }
        }
    }
    return false;
}

static bool swow_bp_step_start(swow_coroutine_t *s_coroutine, zend_execute_data *frame, swow_bp_step_mode_t mode)
{
    swow_bp_step_t *step = emalloc(sizeof(*step));
    step->mode = mode;
    step->frame = frame;
    step->caller = swow_bp_user_frame(frame->prev_execute_data);
    /* the caller continues after the call (or yield/include) opline */
    step->resume = step->caller != NULL ? step->caller->opline + 1 : NULL;
    zend_hash_init(&step->traps, 32, NULL, NULL, 0);
    zend_hash_index_add_new_ptr(&SWOW_BP_G(steps), s_coroutine->coroutine.id, step);

    if (mode != SWOW_BP_STEP_OUT) {
        zend_op_array *op_array = &frame->func->op_array;
        SWOW_BP_FOREACH_STATEMENT(op_array, opline) {
            swow_bp_step_arm(step, op_array, opline, SWOW_BP_STEP_TRAP_STATEMENT);
        } SWOW_BP_FOREACH_STATEMENT_END();
        if (mode == SWOW_BP_STEP_INTO) {
            for (uint32_t i = 0; i < op_array->last; i++) {
                if (swow_bp_is_call(&op_array->opcodes[i])) {
                    swow_bp_step_arm(step, op_array, &op_array->opcodes[i], SWOW_BP_STEP_TRAP_CALL);
                }
            }
        }
    }
    if (step->resume != NULL) {
        swow_bp_step_arm(step, &step->caller->func->op_array, (zend_op *) step->resume, SWOW_BP_STEP_TRAP_RESUME);
    }
    return true;
}
/* }}} */

/* {{{ dispatch */

/* Filters, condition and hit count; returns whether the action runs. */
static bool swow_bp_evaluate(swow_bp_t *bp, swow_coroutine_t *s_coroutine, zend_execute_data *frame, const zend_op *opline)
{
    if (bp->coroutine_ids != NULL && !zend_hash_index_exists(bp->coroutine_ids, (zend_ulong) s_coroutine->coroutine.id)) {
        return false;
    }
    if (bp->class_name != NULL) {
        /* the trap sits on opcodes shared with the parent class: "Child::method"
         * only hits when called on Child or a subclass, while "Parent::method"
         * also hits for children; a trait name hits in every using class */
        zend_class_entry *ce = zend_hash_find_ptr_lc(EG(class_table), bp->class_name);
        zend_class_entry *called = zend_get_called_scope(frame);
        if (ce != NULL && !(ce->ce_flags & ZEND_ACC_TRAIT) && (called == NULL || !instanceof_function(called, ce))) {
            return false;
        }
    }
    if (bp->condition != NULL) {
        bool result = false;
        zend_string *error = NULL;
        if (!swow_bp_expr_evaluate(bp->condition, frame, &result, &error)) {
            /* report once until the condition evaluates again */
            if (!bp->error_reported) {
                bp->error_reported = true;
                swow_bp_hit_t hit = { "error", bp->id, bp->hit_count, NULL, error, NULL };
                swow_bp_notify(s_coroutine, &hit, frame, opline);
            }
            zend_string_release(error);
            return false;
        }
        bp->error_reported = false;
        if (!result) {
            return false;
        }
    }
    zend_long count = ++bp->hit_count;
    switch (bp->hit_op) {
        case SWOW_BP_HIT_EQUAL:
            return count == bp->hit_value;
        case SWOW_BP_HIT_GREATER:
            return count > bp->hit_value;
        case SWOW_BP_HIT_GREATER_OR_EQUAL:
            return count >= bp->hit_value;
        case SWOW_BP_HIT_MULTIPLE:
            return count % bp->hit_value == 0;
        default:
            return true;
    }
}

/* Runs matching breakpoints; returns whether to pause and fills *pause_hit. */
static bool swow_bp_run_breakpoints(HashTable *candidates, swow_coroutine_t *s_coroutine, zend_execute_data *frame, const zend_op *opline, swow_bp_hit_t *pause_hit)
{
    bool pause = false;
    /* handlers may add or remove breakpoints: iterate over a snapshot of ids */
    uint32_t count = zend_hash_num_elements(candidates), n = 0;
    zend_long stack_ids[8];
    zend_long *ids = count <= 8 ? stack_ids : emalloc(sizeof(zend_long) * count);
    swow_bp_t *bp;
    ZEND_HASH_FOREACH_PTR(candidates, bp) {
        ids[n++] = bp->id;
    } ZEND_HASH_FOREACH_END();

    for (uint32_t i = 0; i < n; i++) {
        bp = zend_hash_index_find_ptr(&SWOW_BP_G(breakpoints), ids[i]);
        if (bp == NULL || !swow_bp_evaluate(bp, s_coroutine, frame, opline)) {
            continue;
        }
        bp->action_count++;
        bool exhausted = bp->max_hits > 0 && bp->action_count >= bp->max_hits;
        if (bp->action == SWOW_BP_ACTION_LOG) {
            zend_string *message = swow_bp_template_render(bp->log_message, frame);
            swow_bp_hit_t hit = { "log", bp->id, bp->hit_count, message, NULL, NULL };
            swow_bp_notify(s_coroutine, &hit, frame, opline);
            zend_string_release(message);
        } else if (!pause) {
            pause = true;
            pause_hit->id = bp->id;
            pause_hit->hit_count = bp->hit_count;
        }
        if (exhausted) {
            /* may free the trap being executed; callers keep the handler */
            bp = zend_hash_index_find_ptr(&SWOW_BP_G(breakpoints), ids[i]);
            if (bp != NULL) {
                swow_bp_remove(bp);
            }
        }
        if (EG(exception) != NULL) {
            break;
        }
    }
    if (ids != stack_ids) {
        efree(ids);
    }
    return pause;
}

swow_bp_handler_t swow_bp_on_trap(zend_execute_data *execute_data, const zend_op *opline)
{
    swow_bp_trap_t *trap = SWOW_BP_G(running) ? swow_bp_trap_find(opline) : NULL;
    if (trap == NULL) {
        return swow_bp_trap_original_handler(opline);
    }
    swow_bp_handler_t original = trap->original;
    swow_coroutine_t *s_coroutine = swow_coroutine_get_current();
    if (EG(exception) != NULL || s_coroutine == NULL ||
        (s_coroutine->coroutine.flags & (SWOW_COROUTINE_FLAG_DEBUGGING | SWOW_COROUTINE_FLAG_BREAKPOINT_IGNORED))) {
        return original;
    }

    swow_bp_hit_t hit = { NULL, 0, 0, NULL, NULL, NULL };
    bool pause = false;
    if (trap->step_refs > 0) {
        if (swow_bp_step_check(s_coroutine, execute_data, opline)) {
            pause = true;
            hit.reason = "step";
        }
        /* collecting dead steps may have released this trap */
        trap = swow_bp_trap_find(opline);
    }
    /* the trap may be gone after this point, the original handler is kept */
    if (trap != NULL && zend_hash_num_elements(&trap->breakpoints) > 0) {
        swow_bp_hit_t bp_hit = { "breakpoint", 0, 0, NULL, NULL, NULL };
        if (swow_bp_run_breakpoints(&trap->breakpoints, s_coroutine, execute_data, opline, &bp_hit)) {
            pause = true;
            hit = bp_hit;
        }
    }
    if (pause && EG(exception) == NULL) {
        swow_bp_pause(s_coroutine, &hit, execute_data, opline);
    }

    if (EG(exception) != NULL) {
        if (zend_is_unwind_exit(EG(exception))
#if PHP_VERSION_ID >= 80100
            || zend_is_graceful_exit(EG(exception))
#endif
            || EX(opline) != opline) {
            /* exit() in a handler, or killed while paused: EX(opline) points
             * at the exception op, continue there */
            return EX(opline)->handler;
        }
        /* a failing hit handler must not break the business code */
        zend_clear_exception();
        EX(opline) = opline;
    }
    return original;
}
/* }}} */

/* {{{ exception breakpoints and pause requests */

static void swow_bp_throw_exception_hook(zend_object *exception)
{
    if (swow_bp_original_throw_exception_hook != NULL) {
        swow_bp_original_throw_exception_hook(exception);
    }
    if (exception == NULL || !SWOW_BP_G(running) || SWOW_BP_G(exception_count) == 0) {
        return;
    }
    swow_coroutine_t *s_coroutine = swow_coroutine_get_current();
    if (s_coroutine == NULL || (s_coroutine->coroutine.flags & (SWOW_COROUTINE_FLAG_DEBUGGING | SWOW_COROUTINE_FLAG_BREAKPOINT_IGNORED))) {
        return;
    }
    if (zend_is_unwind_exit(exception)
#if PHP_VERSION_ID >= 80100
        || zend_is_graceful_exit(exception)
#endif
    ) {
        return;
    }
    zend_execute_data *frame = swow_bp_user_frame(EG(current_execute_data));
    if (frame == NULL) {
        return;
    }
    HashTable candidates;
    zend_hash_init(&candidates, 4, NULL, NULL, 0);
    swow_bp_t *bp;
    ZEND_HASH_FOREACH_PTR(&SWOW_BP_G(breakpoints), bp) {
        if (bp->kind != SWOW_BP_KIND_EXCEPTION) {
            continue;
        }
        zend_class_entry *ce = zend_hash_find_ptr(EG(class_table), bp->exception_class);
        if (ce != NULL && instanceof_function(exception->ce, ce)) {
            zend_hash_index_add_ptr(&candidates, bp->id, bp);
        }
    } ZEND_HASH_FOREACH_END();
    if (zend_hash_num_elements(&candidates) == 0) {
        zend_hash_destroy(&candidates);
        return;
    }
    swow_bp_hit_t hit = { "exception", 0, 0, NULL, NULL, exception };
    bool pause = swow_bp_run_breakpoints(&candidates, s_coroutine, frame, frame->opline, &hit);
    zend_hash_destroy(&candidates);
    if (!pause || EG(exception) != exception) {
        return;
    }
    /* the coroutine stays paused with its exception put aside, so that the
     * debugger can evaluate code in it */
    const zend_op *opline_before_exception = EG(opline_before_exception);
    EG(exception) = NULL;
    swow_bp_pause(s_coroutine, &hit, frame, frame->opline);
    if (EG(exception) != NULL) {
        /* killed while paused: the new exception replaces this one */
        OBJ_RELEASE(exception);
    } else {
        EG(exception) = exception;
        EG(opline_before_exception) = opline_before_exception;
    }
}

static void swow_bp_interrupt_function(zend_execute_data *execute_data)
{
    if (SWOW_BP_G(running)) {
        swow_coroutine_t *s_coroutine = swow_coroutine_get_current();
        if (s_coroutine != NULL && (s_coroutine->coroutine.flags & SWOW_COROUTINE_FLAG_PAUSE_PENDING) &&
            !(s_coroutine->coroutine.flags & (SWOW_COROUTINE_FLAG_DEBUGGING | SWOW_COROUTINE_FLAG_BREAKPOINT_IGNORED)) &&
            EG(exception) == NULL) {
            zend_execute_data *frame = swow_bp_user_frame(EG(current_execute_data));
            /* without a PHP frame, retry when the coroutine is switched in again */
            if (frame != NULL) {
                s_coroutine->coroutine.flags &= ~SWOW_COROUTINE_FLAG_PAUSE_PENDING;
                swow_bp_hit_t hit = { "pause", 0, 0, NULL, NULL, NULL };
                /* After an internal call (e.g. usleep() that waited while the
                 * pause was requested), zend_fcall_interrupt() runs us with the
                 * finished internal frame still current. Pause with the PHP
                 * frame on top so that level 0 of the paused coroutine's trace
                 * is the frame the hit reports, as for breakpoints; the
                 * internal frame stays on the VM stack and is restored before
                 * DO_ICALL releases it. */
                zend_execute_data *current = EG(current_execute_data);
                EG(current_execute_data) = frame;
                swow_bp_pause(s_coroutine, &hit, frame, frame->opline);
                EG(current_execute_data) = current;
            }
        }
    }
    if (swow_bp_original_interrupt_function != NULL) {
        swow_bp_original_interrupt_function(execute_data);
    }
}
/* }}} */

/* {{{ registry */

static void swow_bp_free(swow_bp_t *bp)
{
    if (bp->file != NULL) {
        zend_string_release(bp->file);
    }
    if (bp->class_name != NULL) {
        zend_string_release(bp->class_name);
    }
    if (bp->function_name != NULL) {
        zend_string_release(bp->function_name);
    }
    if (bp->exception_class != NULL) {
        zend_string_release(bp->exception_class);
    }
    swow_bp_expr_free(bp->condition);
    swow_bp_template_free(bp->log_message);
    if (bp->coroutine_ids != NULL) {
        zend_array_destroy(bp->coroutine_ids);
    }
    if (bp->message != NULL) {
        zend_string_release(bp->message);
    }
    zend_hash_destroy(&bp->traps);
    zval_ptr_dtor(&bp->spec);
    efree(bp);
}

static void swow_bp_remove(swow_bp_t *bp)
{
    swow_bp_detach_all(bp);
    if (bp->kind == SWOW_BP_KIND_EXCEPTION) {
        SWOW_BP_G(exception_count)--;
    } else {
        SWOW_BP_G(watching_count)--;
    }
    zend_hash_index_del(&SWOW_BP_G(breakpoints), bp->id);
    swow_bp_free(bp);
}

/* Running code that no function or class table holds: the top-level code of
 * scripts that are still executing and the closures declared in it, e.g.
 * Coroutine::run(function () { ... }) in the main script. Every coroutine's
 * stack is walked, since the breakpoint is usually added from another one. */
static void swow_bp_collect_running(swow_bp_op_arrays_t *list)
{
    swow_coroutine_t *current = swow_coroutine_get_current();
    zval *z_coroutine;
    ZEND_HASH_FOREACH_VAL(SWOW_COROUTINE_G(map), z_coroutine) {
        swow_coroutine_t *s_coroutine = swow_coroutine_get_from_object(Z_OBJ_P(z_coroutine));
        zend_execute_data *execute_data = s_coroutine == current ? EG(current_execute_data) :
            s_coroutine->executor != NULL ? s_coroutine->executor->current_execute_data : NULL;
        for (; execute_data != NULL; execute_data = execute_data->prev_execute_data) {
            if (execute_data->func != NULL && ZEND_USER_CODE(execute_data->func->type)) {
                swow_bp_collect_op_array(list, &execute_data->func->op_array);
            }
        }
    } ZEND_HASH_FOREACH_END();
}

static void swow_bp_resolve_loaded(swow_bp_t *bp)
{
    swow_bp_op_arrays_t list;
    swow_bp_op_arrays_init(&list);
    swow_bp_collect_function_table(&list, EG(function_table), 0);
    swow_bp_collect_class_table(&list, EG(class_table), 0);
    swow_bp_collect_running(&list);
    swow_bp_resolve(bp, &list);
    swow_bp_op_arrays_destroy(&list);
}

static bool swow_bp_parse_hit_condition(swow_bp_t *bp, zend_string *source)
{
    const char *p = ZSTR_VAL(source);
    while (*p == ' ') {
        p++;
    }
    if (strncmp(p, ">=", 2) == 0) {
        bp->hit_op = SWOW_BP_HIT_GREATER_OR_EQUAL; p += 2;
    } else if (strncmp(p, "==", 2) == 0) {
        bp->hit_op = SWOW_BP_HIT_EQUAL; p += 2;
    } else if (*p == '>') {
        bp->hit_op = SWOW_BP_HIT_GREATER; p++;
    } else if (*p == '%') {
        bp->hit_op = SWOW_BP_HIT_MULTIPLE; p++;
    } else {
        bp->hit_op = SWOW_BP_HIT_GREATER_OR_EQUAL; /* a bare number means "from the Nth hit" */
    }
    while (*p == ' ') {
        p++;
    }
    char *end;
    zend_long value = ZEND_STRTOL(p, &end, 10);
    while (*end == ' ') {
        end++;
    }
    if (end == p || *end != '\0' || value <= 0) {
        return false;
    }
    bp->hit_value = value;
    return true;
}

static zend_string *swow_bp_spec_string(HashTable *spec, const char *key, size_t key_length, bool *invalid)
{
    zval *value = zend_hash_str_find(spec, key, key_length);
    if (value == NULL || Z_TYPE_P(value) == IS_NULL) {
        return NULL;
    }
    if (Z_TYPE_P(value) != IS_STRING || Z_STRLEN_P(value) == 0) {
        *invalid = true;
        return NULL;
    }
    return Z_STR_P(value);
}

/* Options that accept either a class constant (int) or its name (string):
 * | spec value                         | result                |
 * | missing or null                    | 0 (use the default)   |
 * | 1..count                           | that value            |
 * | names[i]                           | i + 1                 |
 * | anything else                      | -1 (invalid)          | */
static int swow_bp_spec_enum(HashTable *spec, const char *key, size_t key_length, const char *const *names, int count)
{
    zval *value = zend_hash_str_find(spec, key, key_length);
    if (value == NULL || Z_TYPE_P(value) == IS_NULL) {
        return 0;
    }
    if (Z_TYPE_P(value) == IS_LONG) {
        return Z_LVAL_P(value) >= 1 && Z_LVAL_P(value) <= count ? (int) Z_LVAL_P(value) : -1;
    }
    if (Z_TYPE_P(value) == IS_STRING) {
        for (int i = 0; i < count; i++) {
            size_t length = strlen(names[i]);
            /* zend_string_equals_cstr() needs PHP 8.2 */
            if (Z_STRLEN_P(value) == length && memcmp(Z_STRVAL_P(value), names[i], length) == 0) {
                return i + 1;
            }
        }
    }
    return -1;
}

static const char *const swow_bp_action_names[] = { "pause", "log" };

#define SWOW_BP_SPEC_STRING(key) swow_bp_spec_string(spec, ZEND_STRL(key), &invalid)
#define SWOW_BP_SPEC_FAIL(message) do { \
    zend_argument_value_error(1, message); \
    goto failed; \
} while (0)

static swow_bp_t *swow_bp_create(zval *z_spec)
{
    HashTable *spec = Z_ARRVAL_P(z_spec);
    bool invalid = false;
    swow_bp_t *bp = ecalloc(1, sizeof(*bp));
    zend_hash_init(&bp->traps, 4, NULL, NULL, 0);
    ZVAL_COPY(&bp->spec, z_spec);

    zend_string *file = SWOW_BP_SPEC_STRING("file");
    zend_string *function = SWOW_BP_SPEC_STRING("function");
    zend_string *exception = SWOW_BP_SPEC_STRING("exception");
    zend_string *condition = SWOW_BP_SPEC_STRING("condition");
    zend_string *hit_condition = SWOW_BP_SPEC_STRING("hitCondition");
    zend_string *log_message = SWOW_BP_SPEC_STRING("logMessage");
    if (invalid) {
        SWOW_BP_SPEC_FAIL("string options must be non-empty strings");
    }

    int kind = swow_bp_spec_enum(spec, ZEND_STRL("kind"), swow_bp_kind_names, 4);
    if (kind == 0) {
        bp->kind = function != NULL ? SWOW_BP_KIND_FUNCTION : exception != NULL ? SWOW_BP_KIND_EXCEPTION : SWOW_BP_KIND_LINE;
    } else if (kind > 0) {
        bp->kind = (swow_bp_kind_t) kind;
    } else {
        SWOW_BP_SPEC_FAIL("kind must be a KIND_* constant or one of \"line\", \"function\", \"functionExit\" or \"exception\"");
    }

    if (bp->kind == SWOW_BP_KIND_LINE) {
        zval *line = zend_hash_str_find(spec, ZEND_STRL("line"));
        if (file == NULL || line == NULL || Z_TYPE_P(line) != IS_LONG || Z_LVAL_P(line) <= 0 || Z_LVAL_P(line) > UINT32_MAX) {
            SWOW_BP_SPEC_FAIL("line breakpoints require \"file\" and a positive \"line\"");
        }
        bp->file = zend_string_copy(file);
        bp->line = (uint32_t) Z_LVAL_P(line);
    } else if (bp->kind == SWOW_BP_KIND_EXCEPTION) {
        if (exception == NULL) {
            SWOW_BP_SPEC_FAIL("exception breakpoints require \"exception\"");
        }
        const char *name = ZSTR_VAL(exception);
        size_t length = ZSTR_LEN(exception);
        if (name[0] == '\\') {
            name++; length--;
        }
        zend_string *original_name = zend_string_init(name, length, 0);
        bp->exception_class = zend_string_tolower(original_name);
        zend_string_release(original_name);
    } else {
        if (function == NULL) {
            SWOW_BP_SPEC_FAIL("function breakpoints require \"function\"");
        }
        const char *name = ZSTR_VAL(function);
        if (name[0] == '\\') {
            name++;
        }
        const char *separator = strstr(name, "::");
        if (separator != NULL) {
            if (separator == name || separator[2] == '\0') {
                SWOW_BP_SPEC_FAIL("function must be \"name\" or \"Class::method\"");
            }
            bp->class_name = zend_string_init(name, separator - name, 0);
            bp->function_name = zend_string_init(separator + 2, strlen(separator + 2), 0);
        } else {
            bp->function_name = zend_string_init(name, strlen(name), 0);
        }
    }

    int action = swow_bp_spec_enum(spec, ZEND_STRL("action"), swow_bp_action_names, 2);
    if (action < 0) {
        SWOW_BP_SPEC_FAIL("action must be an ACTION_* constant, \"pause\" or \"log\"");
    }
    bp->action = action == 0 ? SWOW_BP_ACTION_PAUSE : (swow_bp_action_t) action;
    if (bp->action == SWOW_BP_ACTION_LOG && log_message == NULL) {
        SWOW_BP_SPEC_FAIL("log breakpoints require \"logMessage\"");
    }

    zend_string *error = NULL;
    if (condition != NULL && (bp->condition = swow_bp_expr_compile(condition, &error)) == NULL) {
        zend_argument_value_error(1, "has an invalid condition: %s", ZSTR_VAL(error));
        zend_string_release(error);
        goto failed;
    }
    if (log_message != NULL && bp->action == SWOW_BP_ACTION_LOG && (bp->log_message = swow_bp_template_compile(log_message, &error)) == NULL) {
        zend_argument_value_error(1, "has an invalid logMessage: %s", ZSTR_VAL(error));
        zend_string_release(error);
        goto failed;
    }
    if (hit_condition != NULL && !swow_bp_parse_hit_condition(bp, hit_condition)) {
        SWOW_BP_SPEC_FAIL("hitCondition must look like \"5\", \"==5\", \">5\", \">=5\" or \"%5\"");
    }

    zval *max_hits = zend_hash_str_find(spec, ZEND_STRL("maxHits"));
    if (max_hits != NULL && Z_TYPE_P(max_hits) != IS_NULL) {
        if (Z_TYPE_P(max_hits) != IS_LONG || Z_LVAL_P(max_hits) < 0) {
            SWOW_BP_SPEC_FAIL("maxHits must be a non-negative integer");
        }
        bp->max_hits = Z_LVAL_P(max_hits);
    }

    zval *coroutine_ids = zend_hash_str_find(spec, ZEND_STRL("coroutineIds"));
    if (coroutine_ids != NULL && Z_TYPE_P(coroutine_ids) != IS_NULL) {
        if (Z_TYPE_P(coroutine_ids) != IS_ARRAY) {
            SWOW_BP_SPEC_FAIL("coroutineIds must be a list of integers");
        }
        bp->coroutine_ids = zend_new_array(zend_hash_num_elements(Z_ARRVAL_P(coroutine_ids)));
        zval *id;
        ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(coroutine_ids), id) {
            if (Z_TYPE_P(id) != IS_LONG) {
                SWOW_BP_SPEC_FAIL("coroutineIds must be a list of integers");
            }
            zend_hash_index_add_empty_element(bp->coroutine_ids, (zend_ulong) Z_LVAL_P(id));
        } ZEND_HASH_FOREACH_END();
    }
    return bp;

failed:
    swow_bp_free(bp);
    return NULL;
}

#undef SWOW_BP_SPEC_STRING
#undef SWOW_BP_SPEC_FAIL

static void swow_bp_add_state(zval *array, const swow_bp_t *bp)
{
    add_assoc_long(array, "id", bp->id);
    add_assoc_bool(array, "verified", bp->verified);
    if (bp->kind == SWOW_BP_KIND_LINE || bp->resolved_line != 0) {
        add_assoc_long(array, "line", bp->resolved_line != 0 ? bp->resolved_line : bp->line);
    } else {
        add_assoc_null(array, "line");
    }
    if (bp->message != NULL) {
        add_assoc_str(array, "message", zend_string_copy(bp->message));
    } else {
        add_assoc_null(array, "message");
    }
}
/* }}} */

/* {{{ PHP API */

static swow_coroutine_t *swow_bp_paused_coroutine(zval *z_coroutine, zend_execute_data **frame)
{
    swow_coroutine_t *s_coroutine = swow_coroutine_get_from_object(Z_OBJ_P(z_coroutine));
    *frame = zend_hash_index_find_ptr(&SWOW_BP_G(paused), s_coroutine->coroutine.id);
    return s_coroutine;
}

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Swow_Debug_Breakpoints_getStatus, 0, 0, IS_ARRAY, 0)
ZEND_END_ARG_INFO()

static PHP_METHOD(Swow_Debug_Breakpoints, getStatus)
{
    const char *reason = NULL;
    bool supported = swow_bp_trap_is_supported(&reason);
    bool jit = swow_bp_trap_jit_enabled();

    ZEND_PARSE_PARAMETERS_NONE();

    array_init(return_value);
    add_assoc_bool(return_value, "available", supported && !jit);
    if (!supported) {
        add_assoc_string(return_value, "reason", (char *) reason);
    } else if (jit) {
        add_assoc_string(return_value, "reason", SWOW_BP_JIT_MESSAGE);
    } else {
        add_assoc_null(return_value, "reason");
    }
    add_assoc_string(return_value, "vmKind", (char *) swow_bp_trap_vm_kind_name());
    add_assoc_bool(return_value, "jit", jit);
    /* a warning, not unavailability: breakpoints work, but may not match the source */
    bool optimizer = swow_bp_trap_optimizer_enabled();
    add_assoc_bool(return_value, "optimizer", optimizer);
    if (optimizer) {
        add_assoc_string(return_value, "warning", SWOW_BP_OPTIMIZER_MESSAGE);
    } else {
        add_assoc_null(return_value, "warning");
    }
}

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Swow_Debug_Breakpoints_add, 0, 1, IS_ARRAY, 0)
    ZEND_ARG_TYPE_INFO(0, spec, IS_ARRAY, 0)
ZEND_END_ARG_INFO()

static PHP_METHOD(Swow_Debug_Breakpoints, add)
{
    zval *z_spec;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_ARRAY(z_spec)
    ZEND_PARSE_PARAMETERS_END();

    swow_bp_t *bp = swow_bp_create(z_spec);
    if (bp == NULL) {
        RETURN_THROWS();
    }
    bp->id = ++SWOW_BP_G(next_id);
    zend_hash_index_add_new_ptr(&SWOW_BP_G(breakpoints), bp->id, bp);
    if (bp->kind == SWOW_BP_KIND_EXCEPTION) {
        SWOW_BP_G(exception_count)++;
        bp->verified = true;
    } else {
        SWOW_BP_G(watching_count)++;
        swow_bp_set_message(bp, "pending: the code is not loaded yet");
        const char *reason = NULL;
        if (!swow_bp_trap_is_supported(&reason)) {
            swow_bp_set_message(bp, reason);
        } else if (swow_bp_trap_jit_enabled()) {
            swow_bp_set_message(bp, SWOW_BP_JIT_MESSAGE);
        } else {
            swow_bp_resolve_loaded(bp);
        }
    }
    array_init(return_value);
    swow_bp_add_state(return_value, bp);
}

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Swow_Debug_Breakpoints_remove, 0, 1, _IS_BOOL, 0)
    ZEND_ARG_TYPE_INFO(0, id, IS_LONG, 0)
ZEND_END_ARG_INFO()

static PHP_METHOD(Swow_Debug_Breakpoints, remove)
{
    zend_long id;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_LONG(id)
    ZEND_PARSE_PARAMETERS_END();

    swow_bp_t *bp = zend_hash_index_find_ptr(&SWOW_BP_G(breakpoints), id);
    if (bp == NULL) {
        RETURN_FALSE;
    }
    swow_bp_remove(bp);
    RETURN_TRUE;
}

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Swow_Debug_Breakpoints_clear, 0, 0, IS_VOID, 0)
ZEND_END_ARG_INFO()

static void swow_bp_clear(void)
{
    swow_bp_t *bp;
    ZEND_HASH_FOREACH_PTR(&SWOW_BP_G(breakpoints), bp) {
        swow_bp_detach_all(bp);
    } ZEND_HASH_FOREACH_END();
    ZEND_HASH_FOREACH_PTR(&SWOW_BP_G(breakpoints), bp) {
        swow_bp_free(bp);
    } ZEND_HASH_FOREACH_END();
    zend_hash_clean(&SWOW_BP_G(breakpoints));
    SWOW_BP_G(watching_count) = 0;
    SWOW_BP_G(exception_count) = 0;
}

static PHP_METHOD(Swow_Debug_Breakpoints, clear)
{
    ZEND_PARSE_PARAMETERS_NONE();

    swow_bp_clear();
}

#define arginfo_class_Swow_Debug_Breakpoints_list arginfo_class_Swow_Debug_Breakpoints_getStatus

static PHP_METHOD(Swow_Debug_Breakpoints, list)
{
    ZEND_PARSE_PARAMETERS_NONE();

    array_init(return_value);
    swow_bp_t *bp;
    ZEND_HASH_FOREACH_PTR(&SWOW_BP_G(breakpoints), bp) {
        zval item;
        array_init(&item);
        swow_bp_add_state(&item, bp);
        add_assoc_string(&item, "kind", (char *) swow_bp_kind_name(bp->kind));
        add_assoc_long(&item, "hitCount", bp->hit_count);
        Z_TRY_ADDREF(bp->spec);
        add_assoc_zval(&item, "spec", &bp->spec);
        add_next_index_zval(return_value, &item);
    } ZEND_HASH_FOREACH_END();
}

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Swow_Debug_Breakpoints_setHitHandler, 0, 1, IS_VOID, 0)
    ZEND_ARG_TYPE_INFO(0, handler, IS_CALLABLE, 1)
ZEND_END_ARG_INFO()

static PHP_METHOD(Swow_Debug_Breakpoints, setHitHandler)
{
    zval *handler;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_ZVAL(handler)
    ZEND_PARSE_PARAMETERS_END();

    if (Z_TYPE_P(handler) != IS_NULL && !zend_is_callable(handler, 0, NULL)) {
        zend_argument_type_error(1, "must be a valid callback or null");
        RETURN_THROWS();
    }
    zval_ptr_dtor(&SWOW_BP_G(hit_handler));
    if (Z_TYPE_P(handler) == IS_NULL) {
        ZVAL_UNDEF(&SWOW_BP_G(hit_handler));
    } else {
        ZVAL_COPY(&SWOW_BP_G(hit_handler), handler);
    }
}

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Swow_Debug_Breakpoints_pause, 0, 1, _IS_BOOL, 0)
    ZEND_ARG_OBJ_INFO(0, coroutine, Swow\\Coroutine, 0)
ZEND_END_ARG_INFO()

static PHP_METHOD(Swow_Debug_Breakpoints, pause)
{
    zval *z_coroutine;
    zend_execute_data *frame;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_OBJECT_OF_CLASS(z_coroutine, swow_coroutine_ce)
    ZEND_PARSE_PARAMETERS_END();

    swow_coroutine_t *s_coroutine = swow_bp_paused_coroutine(z_coroutine, &frame);
    if (frame != NULL) {
        RETURN_TRUE;
    }
    if (s_coroutine == swow_coroutine_get_current() || !swow_coroutine_is_alive(s_coroutine)) {
        RETURN_FALSE;
    }
    s_coroutine->coroutine.flags |= SWOW_COROUTINE_FLAG_PAUSE_PENDING;
    RETURN_TRUE;
}

#define arginfo_class_Swow_Debug_Breakpoints_resume arginfo_class_Swow_Debug_Breakpoints_pause

static PHP_METHOD(Swow_Debug_Breakpoints, resume)
{
    zval *z_coroutine;
    zend_execute_data *frame;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_OBJECT_OF_CLASS(z_coroutine, swow_coroutine_ce)
    ZEND_PARSE_PARAMETERS_END();

    swow_coroutine_t *s_coroutine = swow_bp_paused_coroutine(z_coroutine, &frame);
    if (frame == NULL) {
        bool pending = (s_coroutine->coroutine.flags & SWOW_COROUTINE_FLAG_PAUSE_PENDING) != 0;
        s_coroutine->coroutine.flags &= ~SWOW_COROUTINE_FLAG_PAUSE_PENDING;
        RETURN_BOOL(pending);
    }
    zend_hash_index_del(&SWOW_BP_G(paused), s_coroutine->coroutine.id);
    (void) swow_coroutine_resume(s_coroutine, NULL, NULL);
    RETURN_TRUE;
}

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Swow_Debug_Breakpoints_step, 0, 2, _IS_BOOL, 0)
    ZEND_ARG_OBJ_INFO(0, coroutine, Swow\\Coroutine, 0)
    ZEND_ARG_TYPE_MASK(0, mode, MAY_BE_LONG|MAY_BE_STRING, NULL)
ZEND_END_ARG_INFO()

static PHP_METHOD(Swow_Debug_Breakpoints, step)
{
    zval *z_coroutine;
    zend_string *mode_name;
    zend_long mode_value;
    zend_execute_data *frame;
    swow_bp_step_mode_t mode;

    ZEND_PARSE_PARAMETERS_START(2, 2)
        Z_PARAM_OBJECT_OF_CLASS(z_coroutine, swow_coroutine_ce)
        Z_PARAM_STR_OR_LONG(mode_name, mode_value)
    ZEND_PARSE_PARAMETERS_END();

    if (mode_name == NULL ? mode_value == SWOW_BP_STEP_INTO : zend_string_equals_literal(mode_name, "into")) {
        mode = SWOW_BP_STEP_INTO;
    } else if (mode_name == NULL ? mode_value == SWOW_BP_STEP_OVER : zend_string_equals_literal(mode_name, "over")) {
        mode = SWOW_BP_STEP_OVER;
    } else if (mode_name == NULL ? mode_value == SWOW_BP_STEP_OUT : zend_string_equals_literal(mode_name, "out")) {
        mode = SWOW_BP_STEP_OUT;
    } else {
        zend_argument_value_error(2, "must be a STEP_* constant, \"into\", \"over\" or \"out\"");
        RETURN_THROWS();
    }
    swow_coroutine_t *s_coroutine = swow_bp_paused_coroutine(z_coroutine, &frame);
    if (frame == NULL) {
        RETURN_FALSE;
    }
    if (swow_bp_trap_jit_enabled()) {
        RETURN_FALSE;
    }
    swow_bp_step_start(s_coroutine, frame, mode);
    zend_hash_index_del(&SWOW_BP_G(paused), s_coroutine->coroutine.id);
    (void) swow_coroutine_resume(s_coroutine, NULL, NULL);
    RETURN_TRUE;
}

#define arginfo_class_Swow_Debug_Breakpoints_isPaused arginfo_class_Swow_Debug_Breakpoints_pause

static PHP_METHOD(Swow_Debug_Breakpoints, isPaused)
{
    zval *z_coroutine;
    zend_execute_data *frame;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_OBJECT_OF_CLASS(z_coroutine, swow_coroutine_ce)
    ZEND_PARSE_PARAMETERS_END();

    (void) swow_bp_paused_coroutine(z_coroutine, &frame);
    RETURN_BOOL(frame != NULL);
}

#define arginfo_class_Swow_Debug_Breakpoints_isPausePending arginfo_class_Swow_Debug_Breakpoints_pause

static PHP_METHOD(Swow_Debug_Breakpoints, isPausePending)
{
    zval *z_coroutine;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_OBJECT_OF_CLASS(z_coroutine, swow_coroutine_ce)
    ZEND_PARSE_PARAMETERS_END();

    swow_coroutine_t *s_coroutine = swow_coroutine_get_from_object(Z_OBJ_P(z_coroutine));
    RETURN_BOOL((s_coroutine->coroutine.flags & SWOW_COROUTINE_FLAG_PAUSE_PENDING) != 0);
}

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Swow_Debug_Breakpoints_ignore, 0, 1, IS_VOID, 0)
    ZEND_ARG_OBJ_INFO(0, coroutine, Swow\\Coroutine, 0)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, ignored, _IS_BOOL, 0, "true")
ZEND_END_ARG_INFO()

static PHP_METHOD(Swow_Debug_Breakpoints, ignore)
{
    zval *z_coroutine;
    bool ignored = true;

    ZEND_PARSE_PARAMETERS_START(1, 2)
        Z_PARAM_OBJECT_OF_CLASS(z_coroutine, swow_coroutine_ce)
        Z_PARAM_OPTIONAL
        Z_PARAM_BOOL(ignored)
    ZEND_PARSE_PARAMETERS_END();

    swow_coroutine_t *s_coroutine = swow_coroutine_get_from_object(Z_OBJ_P(z_coroutine));
    if (ignored) {
        s_coroutine->coroutine.flags |= SWOW_COROUTINE_FLAG_BREAKPOINT_IGNORED;
    } else {
        s_coroutine->coroutine.flags &= ~SWOW_COROUTINE_FLAG_BREAKPOINT_IGNORED;
    }
}

static const zend_function_entry swow_breakpoints_methods[] = {
    PHP_ME(Swow_Debug_Breakpoints, getStatus, arginfo_class_Swow_Debug_Breakpoints_getStatus, ZEND_ACC_PUBLIC | ZEND_ACC_STATIC)
    PHP_ME(Swow_Debug_Breakpoints, add, arginfo_class_Swow_Debug_Breakpoints_add, ZEND_ACC_PUBLIC | ZEND_ACC_STATIC)
    PHP_ME(Swow_Debug_Breakpoints, remove, arginfo_class_Swow_Debug_Breakpoints_remove, ZEND_ACC_PUBLIC | ZEND_ACC_STATIC)
    PHP_ME(Swow_Debug_Breakpoints, clear, arginfo_class_Swow_Debug_Breakpoints_clear, ZEND_ACC_PUBLIC | ZEND_ACC_STATIC)
    PHP_ME(Swow_Debug_Breakpoints, list, arginfo_class_Swow_Debug_Breakpoints_list, ZEND_ACC_PUBLIC | ZEND_ACC_STATIC)
    PHP_ME(Swow_Debug_Breakpoints, setHitHandler, arginfo_class_Swow_Debug_Breakpoints_setHitHandler, ZEND_ACC_PUBLIC | ZEND_ACC_STATIC)
    PHP_ME(Swow_Debug_Breakpoints, pause, arginfo_class_Swow_Debug_Breakpoints_pause, ZEND_ACC_PUBLIC | ZEND_ACC_STATIC)
    PHP_ME(Swow_Debug_Breakpoints, resume, arginfo_class_Swow_Debug_Breakpoints_resume, ZEND_ACC_PUBLIC | ZEND_ACC_STATIC)
    PHP_ME(Swow_Debug_Breakpoints, step, arginfo_class_Swow_Debug_Breakpoints_step, ZEND_ACC_PUBLIC | ZEND_ACC_STATIC)
    PHP_ME(Swow_Debug_Breakpoints, isPaused, arginfo_class_Swow_Debug_Breakpoints_isPaused, ZEND_ACC_PUBLIC | ZEND_ACC_STATIC)
    PHP_ME(Swow_Debug_Breakpoints, isPausePending, arginfo_class_Swow_Debug_Breakpoints_isPausePending, ZEND_ACC_PUBLIC | ZEND_ACC_STATIC)
    PHP_ME(Swow_Debug_Breakpoints, ignore, arginfo_class_Swow_Debug_Breakpoints_ignore, ZEND_ACC_PUBLIC | ZEND_ACC_STATIC)
    PHP_FE_END
};
/* }}} */

/* {{{ loaders */

#ifndef PHP_WIN32
/* A forked child inherits the registry and keeps the inherited breakpoints;
 * it takes its own references so that removing them in the child does not
 * restore handlers the parent still relies on (shared memory). */
static void swow_bp_atfork_child(void)
{
    if (!SWOW_BP_G(running)) {
        return;
    }
    swow_bp_trap_t *trap;
    ZEND_HASH_FOREACH_PTR(&SWOW_BP_G(traps), trap) {
        swow_bp_trap_retain(trap->opline, trap->original);
    } ZEND_HASH_FOREACH_END();
}
#endif

zend_result swow_breakpoint_module_init(INIT_FUNC_ARGS)
{
    CAT_GLOBALS_REGISTER(swow_breakpoint);

    swow_breakpoints_ce = swow_register_internal_class(
        "Swow\\Debug\\Breakpoints", NULL, swow_breakpoints_methods,
        NULL, NULL, cat_false, cat_false,
        swow_create_object_deny, NULL, 0
    );
    swow_breakpoints_ce->ce_flags |= ZEND_ACC_FINAL;
    /* kind, action and step mode also accept the names ("line", "log", "into", ...) */
    zend_declare_class_constant_long(swow_breakpoints_ce, ZEND_STRL("KIND_LINE"), SWOW_BP_KIND_LINE);
    zend_declare_class_constant_long(swow_breakpoints_ce, ZEND_STRL("KIND_FUNCTION_ENTRY"), SWOW_BP_KIND_FUNCTION);
    zend_declare_class_constant_long(swow_breakpoints_ce, ZEND_STRL("KIND_FUNCTION_EXIT"), SWOW_BP_KIND_FUNCTION_EXIT);
    zend_declare_class_constant_long(swow_breakpoints_ce, ZEND_STRL("KIND_EXCEPTION"), SWOW_BP_KIND_EXCEPTION);
    zend_declare_class_constant_long(swow_breakpoints_ce, ZEND_STRL("ACTION_PAUSE"), SWOW_BP_ACTION_PAUSE);
    zend_declare_class_constant_long(swow_breakpoints_ce, ZEND_STRL("ACTION_LOG"), SWOW_BP_ACTION_LOG);
    zend_declare_class_constant_long(swow_breakpoints_ce, ZEND_STRL("STEP_INTO"), SWOW_BP_STEP_INTO);
    zend_declare_class_constant_long(swow_breakpoints_ce, ZEND_STRL("STEP_OVER"), SWOW_BP_STEP_OVER);
    zend_declare_class_constant_long(swow_breakpoints_ce, ZEND_STRL("STEP_OUT"), SWOW_BP_STEP_OUT);

    if (swow_bp_trap_module_init() != SUCCESS) {
        return FAILURE;
    }
#ifndef PHP_WIN32
    if (type == MODULE_PERSISTENT) {
        (void) pthread_atfork(NULL, NULL, swow_bp_atfork_child);
    }
#endif

    swow_bp_original_throw_exception_hook = zend_throw_exception_hook;
    zend_throw_exception_hook = swow_bp_throw_exception_hook;
    swow_bp_original_interrupt_function = zend_interrupt_function;
    zend_interrupt_function = swow_bp_interrupt_function;

    return SUCCESS;
}

zend_result swow_breakpoint_module_shutdown(INIT_FUNC_ARGS)
{
    if (zend_interrupt_function == swow_bp_interrupt_function) {
        zend_interrupt_function = swow_bp_original_interrupt_function;
    }
    if (zend_throw_exception_hook == swow_bp_throw_exception_hook) {
        zend_throw_exception_hook = swow_bp_original_throw_exception_hook;
    }
    if (swow_bp_original_compile_file != NULL && zend_compile_file == swow_bp_compile_file) {
        zend_compile_file = swow_bp_original_compile_file;
    }
    swow_bp_trap_module_shutdown();
    CAT_GLOBALS_UNREGISTER(swow_breakpoint);

    return SUCCESS;
}

zend_result swow_breakpoint_runtime_init(INIT_FUNC_ARGS)
{
    SWOW_BP_G(next_id) = 0;
    SWOW_BP_G(watching_count) = 0;
    SWOW_BP_G(exception_count) = 0;
    zend_hash_init(&SWOW_BP_G(breakpoints), 8, NULL, NULL, 0);
    zend_hash_init(&SWOW_BP_G(traps), 8, NULL, NULL, 0);
    zend_hash_init(&SWOW_BP_G(pins), 0, NULL, NULL, 0);
    zend_hash_init(&SWOW_BP_G(steps), 0, NULL, NULL, 0);
    zend_hash_init(&SWOW_BP_G(paused), 0, NULL, NULL, 0);
    ZVAL_UNDEF(&SWOW_BP_G(hit_handler));
    SWOW_BP_G(running) = true;
    {
        static uv_once_t compile_hook_once = UV_ONCE_INIT;
        uv_once(&compile_hook_once, swow_bp_install_compile_hook);
    }

    return SUCCESS;
}

zend_result swow_breakpoint_runtime_shutdown(INIT_FUNC_ARGS)
{
    if (!SWOW_BP_G(running)) {
        return SUCCESS;
    }
    zend_ulong id;
    ZEND_HASH_FOREACH_NUM_KEY(&SWOW_BP_G(steps), id) {
        swow_bp_step_finish((cat_coroutine_id_t) id);
    } ZEND_HASH_FOREACH_END();
    swow_bp_clear();
    /* every trap is owned by a breakpoint or a step, both gone now */
    ZEND_ASSERT(zend_hash_num_elements(&SWOW_BP_G(traps)) == 0);
    SWOW_BP_G(running) = false;
    zend_hash_destroy(&SWOW_BP_G(breakpoints));
    zend_hash_destroy(&SWOW_BP_G(traps));
    zend_hash_destroy(&SWOW_BP_G(pins));
    zend_hash_destroy(&SWOW_BP_G(steps));
    zend_hash_destroy(&SWOW_BP_G(paused));
    zval_ptr_dtor(&SWOW_BP_G(hit_handler));
    ZVAL_UNDEF(&SWOW_BP_G(hit_handler));

    return SUCCESS;
}
/* }}} */
