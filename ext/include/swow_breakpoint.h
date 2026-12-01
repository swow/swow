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
 * Native breakpoint engine.
 *
 * A breakpoint never adds a per-statement hook. Instead, the handler of the
 * target opline is replaced in place by a trampoline that calls into the
 * engine and then continues with the original handler; opline->opcode stays
 * untouched, so every VM path that inspects opcodes keeps working. Code
 * without breakpoints runs exactly as before:
 *
 * | Situation                       | Extra cost                              |
 * | ------------------------------- | --------------------------------------- |
 * | no breakpoints                  | none (no hook is installed)             |
 * | opline without a trap           | none                                    |
 * | trapped opline, other coroutine | trampoline + one hash lookup            |
 * | trapped opline, hit             | condition/log evaluation, maybe a pause |
 *
 * The same trap serves line breakpoints, function entry/exit breakpoints and
 * the temporary traps used by stepping. Opcache shared memory is patched in
 * place, so processes forked from the same parent see the trap; each process
 * and thread only reacts to its own breakpoints (see swow_breakpoint_trap.c).
 */

#ifndef SWOW_BREAKPOINT_H
#define SWOW_BREAKPOINT_H
#ifdef __cplusplus
extern "C" {
#endif

#include "swow.h"
#include "swow_coroutine.h"

#if PHP_VERSION_ID >= 80500
typedef zend_vm_opcode_handler_t swow_bp_handler_t;
#else
typedef const void *swow_bp_handler_t;
#endif

/* trap layer (swow_breakpoint_trap.c) */

/* Whether this build can install traps at all; reason is a static string. */
bool swow_bp_trap_is_supported(const char **reason);
const char *swow_bp_trap_vm_kind_name(void);
/* JIT-compiled code bypasses opline handlers, so traps are refused while
 * the JIT may be active (see swow_bp_trap_jit_enabled() for the rule). */
bool swow_bp_trap_jit_enabled(void);
/* The opcache optimizer removes dead stores and merges statements, so line
 * breakpoints and variables may not match the source; breakpoints still work.
 * A debuggable process sets opcache.optimization_level=0. */
bool swow_bp_trap_optimizer_enabled(void);
/* Install a trap on opline; on success *original receives the handler that
 * the trap displaces. Arms are reference counted across processes/threads. */
bool swow_bp_trap_arm(zend_op *opline, swow_bp_handler_t *original, const char **error);
void swow_bp_trap_disarm(zend_op *opline, swow_bp_handler_t original);
/* Handler to continue with for a trapped opline this thread does not own. */
swow_bp_handler_t swow_bp_trap_original_handler(const zend_op *opline);
/* Take one more reference on an armed opline (a forked child inheriting
 * the parent's traps must not release the parent's references). */
void swow_bp_trap_retain(const zend_op *opline, swow_bp_handler_t original);
zend_result swow_bp_trap_module_init(void);
void swow_bp_trap_module_shutdown(void);

/* Called by the trampoline; returns the handler the VM continues with
 * (EX(opline) is reloaded by the trampoline before the jump). */
swow_bp_handler_t swow_bp_on_trap(zend_execute_data *execute_data, const zend_op *opline);

/* expression layer (swow_breakpoint_expr.c) */

typedef struct swow_bp_expr_s swow_bp_expr_t;
typedef struct swow_bp_template_s swow_bp_template_t;

/* Restricted, side-effect free expressions: variables, $this, properties,
 * array offsets, literals, comparisons and boolean operators. Evaluating
 * them never runs user code (no magic methods, no ArrayAccess). */
swow_bp_expr_t *swow_bp_expr_compile(zend_string *source, zend_string **error);
void swow_bp_expr_free(swow_bp_expr_t *expr);
bool swow_bp_expr_evaluate(const swow_bp_expr_t *expr, zend_execute_data *execute_data, bool *result, zend_string **error);

/* Log templates: literal text with {expression} placeholders, "{{" and "}}"
 * escape braces. Values are formatted without running user code. */
swow_bp_template_t *swow_bp_template_compile(zend_string *source, zend_string **error);
void swow_bp_template_free(swow_bp_template_t *template_);
zend_string *swow_bp_template_render(const swow_bp_template_t *template_, zend_execute_data *execute_data);

/* loaders (swow_breakpoint.c) */

zend_result swow_breakpoint_module_init(INIT_FUNC_ARGS);
zend_result swow_breakpoint_module_shutdown(INIT_FUNC_ARGS);
zend_result swow_breakpoint_runtime_init(INIT_FUNC_ARGS);
zend_result swow_breakpoint_runtime_shutdown(INIT_FUNC_ARGS);

/* Called when a coroutine is switched in; arms the VM interrupt for a
 * pending pause request so the coroutine stops at the next safe point. */
static zend_always_inline void swow_breakpoint_on_switch_in(swow_coroutine_t *s_coroutine)
{
    if (UNEXPECTED(s_coroutine->coroutine.flags & SWOW_COROUTINE_FLAG_PAUSE_PENDING)) {
        swow_atomic_bool_store(&EG(vm_interrupt), true);
    }
}

#ifdef __cplusplus
}
#endif
#endif /* SWOW_BREAKPOINT_H */
