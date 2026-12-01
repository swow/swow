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
 * Trap layer of the breakpoint engine: replaces opline->handler with a
 * trampoline and restores it.
 *
 * Why not the official hooks:
 * - zend_set_user_opcode_handler() binds handlers at compile time and makes
 *   every later compilation of that opcode go through the user handler; code
 *   compiled that way lands in opcache shared memory and crashes processes
 *   that never registered the handler. Registering it in MINIT disables JIT.
 * - ZEND_EXT_STMT only exists with "-e" (or forced extended info), which costs
 *   a call per statement.
 * Patching the handler pointer keeps opline->opcode intact, so cleanup of
 * unfinished calls, exception handling and backtraces see the real opcode.
 *
 * Sharing: opcache maps its shared memory with MAP_SHARED, so a patch made by
 * one process is visible to every process forked from the same parent. The
 * arm table below is mapped the same way before forking and keeps one
 * reference count per patched opline across processes and threads; only the
 * last disarm restores the original handler. Each process/thread decides on
 * its own whether a trapped opline concerns it (swow_bp_on_trap()).
 *
 * | Memory of the opline       | First arm         | Last disarm      |
 * | -------------------------- | ----------------- | ---------------- |
 * | opcache shared memory      | patch, count = 1  | restore handler  |
 * | process private memory     | patch own copy    | restore own copy |
 *
 * Private copies with the same address (fork without opcache) may share one
 * table slot; a copy still trapped after its slot is gone is handled by
 * swow_bp_trap_original_handler(), which re-derives the generic handler.
 */

#include "swow_breakpoint.h"

#include "zend_vm.h"
#include "zend_extensions.h"
#include "SAPI.h"

#define SWOW_BP_INI_LONG(name) zend_ini_long(name, sizeof(name) - 1, 0)

#ifndef PHP_WIN32
# include <sys/mman.h>
# include <unistd.h>
# include <sched.h>
# include <stdio.h>
#endif
#ifdef __APPLE__
# include <mach/mach.h>
# include <mach/mach_vm.h>
#endif

/* {{{ trampolines */

/*
 * The trampoline stores the current opline into EX(opline) (backtraces,
 * exceptions and coroutine switches rely on it), asks the engine which
 * handler to continue with, reloads the opline from EX(opline) (it points at
 * the exception op if the coroutine was killed while paused) and jumps.
 */

#ifndef PHP_WIN32
/* referenced from top-level asm, hence "used" */
static swow_bp_handler_t swow_bp_trap_entry(zend_execute_data *execute_data, const zend_op *opline) __attribute__((used));

static swow_bp_handler_t swow_bp_trap_entry(zend_execute_data *execute_data, const zend_op *opline)
{
    return swow_bp_on_trap(execute_data, opline);
}
#endif

#if defined(PHP_WIN32)
/* not supported yet: the arm table relies on fork-shared memory and GCC atomics */
#elif ZEND_VM_KIND == ZEND_VM_KIND_HYBRID && (defined(__x86_64__) || defined(__aarch64__))
/*
 * HYBRID handlers are labels inside execute_ex(): execute_data and opline
 * live in global registers (x86-64: r14/r15, aarch64: x27/x28, see
 * Zend/Zend.m4) and nothing else is live across handlers. Both registers are
 * callee-saved in the C ABI, so the dispatch call preserves them.
 */
# define SWOW_BP_TRAMPOLINE_SUPPORTED 1
# ifdef __APPLE__
#  define SWOW_BP_ASM_SYMBOL(name) "_" #name
#  define SWOW_BP_ASM_HEADER(name) ".private_extern " SWOW_BP_ASM_SYMBOL(name) "\n"
# else
#  define SWOW_BP_ASM_SYMBOL(name) #name
#  define SWOW_BP_ASM_HEADER(name) ".hidden " #name "\n.type " #name ", @function\n"
# endif
void swow_bp_trampoline(void);
# if defined(__x86_64__)
__asm__(
    ".text\n"
    ".p2align 4\n"
    ".globl " SWOW_BP_ASM_SYMBOL(swow_bp_trampoline) "\n"
    SWOW_BP_ASM_HEADER(swow_bp_trampoline)
    SWOW_BP_ASM_SYMBOL(swow_bp_trampoline) ":\n"
    "    endbr64\n"
    "    movq %r15, (%r14)\n"            /* EX(opline) = opline */
    "    pushq %rbp\n"
    "    movq %rsp, %rbp\n"
    "    andq $-16, %rsp\n"              /* do not assume the alignment of execute_ex()'s frame */
    "    movq %r14, %rdi\n"
    "    movq %r15, %rsi\n"
    "    call " SWOW_BP_ASM_SYMBOL(swow_bp_trap_entry) "\n"
    "    movq %rbp, %rsp\n"
    "    popq %rbp\n"
    "    movq (%r14), %r15\n"            /* opline = EX(opline) */
    "    jmp *%rax\n"
);
# else
__asm__(
    ".text\n"
    ".p2align 4\n"
    ".globl " SWOW_BP_ASM_SYMBOL(swow_bp_trampoline) "\n"
    SWOW_BP_ASM_HEADER(swow_bp_trampoline)
    SWOW_BP_ASM_SYMBOL(swow_bp_trampoline) ":\n"
    "    hint #36\n"                     /* bti j, a no-op without BTI */
    "    str x28, [x27]\n"               /* EX(opline) = opline */
    "    stp x29, x30, [sp, #-16]!\n"
    "    mov x29, sp\n"
    "    mov x0, x27\n"
    "    mov x1, x28\n"
    "    bl " SWOW_BP_ASM_SYMBOL(swow_bp_trap_entry) "\n"
    "    ldp x29, x30, [sp], #16\n"
    "    ldr x28, [x27]\n"               /* opline = EX(opline) */
    "    br x0\n"
);
# endif
# define SWOW_BP_TRAMPOLINE ((swow_bp_handler_t) (void *) swow_bp_trampoline)
#elif ZEND_VM_KIND == ZEND_VM_KIND_CALL && !defined(HAVE_GCC_GLOBAL_REGS) && PHP_VERSION_ID < 80500
/* CALL VM before 8.5: int handler(execute_data); EX(opline) is always current. */
# define SWOW_BP_TRAMPOLINE_SUPPORTED 1
typedef int (ZEND_FASTCALL *swow_bp_legacy_call_handler_t)(zend_execute_data *execute_data);
static int ZEND_FASTCALL swow_bp_trampoline(zend_execute_data *execute_data)
{
    swow_bp_legacy_call_handler_t handler = (swow_bp_legacy_call_handler_t) swow_bp_trap_entry(execute_data, EX(opline));
    return handler(execute_data);
}
# define SWOW_BP_TRAMPOLINE ((swow_bp_handler_t) (void *) swow_bp_trampoline)
#elif (ZEND_VM_KIND == ZEND_VM_KIND_CALL || ZEND_VM_KIND == ZEND_VM_KIND_TAILCALL) && PHP_VERSION_ID >= 80500
/* CALL and TAILCALL VM since 8.5: opline is passed and returned explicitly. */
# define SWOW_BP_TRAMPOLINE_SUPPORTED 1
static const zend_op *ZEND_OPCODE_HANDLER_CCONV swow_bp_trampoline(zend_execute_data *execute_data, const zend_op *opline)
{
    EX(opline) = opline;
    swow_bp_handler_t handler = swow_bp_trap_entry(execute_data, opline);
    opline = EX(opline);
# if ZEND_VM_KIND == ZEND_VM_KIND_TAILCALL
    ZEND_MUSTTAIL return handler(execute_data, opline);
# else
    return handler(execute_data, opline);
# endif
}
# define SWOW_BP_TRAMPOLINE ((swow_bp_handler_t) swow_bp_trampoline)
#endif
/* }}} */

#ifdef SWOW_BP_TRAMPOLINE_SUPPORTED
/* {{{ arm table */

#define SWOW_BP_TRAP_TABLE_CAPACITY 4096 /* power of two */
#define SWOW_BP_TRAP_SLOT_EMPTY     ((uintptr_t) 0)
#define SWOW_BP_TRAP_SLOT_DELETED   ((uintptr_t) 1)

typedef struct swow_bp_trap_slot_s {
    uintptr_t opline;
    swow_bp_handler_t original;
    uint32_t refcount;
} swow_bp_trap_slot_t;

typedef struct swow_bp_trap_table_s {
    /* spin lock shared by processes and threads; critical sections are a few
     * memory operations long, so a process dying inside one is not handled */
    uint32_t lock;
    uint32_t used;
    swow_bp_trap_slot_t slots[SWOW_BP_TRAP_TABLE_CAPACITY];
} swow_bp_trap_table_t;

static swow_bp_trap_table_t *swow_bp_trap_table;

static void swow_bp_trap_table_lock(void)
{
    while (__atomic_exchange_n(&swow_bp_trap_table->lock, 1, __ATOMIC_ACQUIRE) != 0) {
        while (__atomic_load_n(&swow_bp_trap_table->lock, __ATOMIC_RELAXED) != 0) {
#ifndef PHP_WIN32
            sched_yield();
#endif
        }
    }
}

static void swow_bp_trap_table_unlock(void)
{
    __atomic_store_n(&swow_bp_trap_table->lock, 0, __ATOMIC_RELEASE);
}

static swow_bp_trap_slot_t *swow_bp_trap_table_find(uintptr_t opline, bool create)
{
    swow_bp_trap_slot_t *deleted = NULL;
    size_t mask = SWOW_BP_TRAP_TABLE_CAPACITY - 1;
    size_t index = (size_t) ((opline >> 4) * 0x9E3779B97F4A7C15ULL) & mask;

    for (size_t n = 0; n < SWOW_BP_TRAP_TABLE_CAPACITY; n++, index = (index + 1) & mask) {
        swow_bp_trap_slot_t *slot = &swow_bp_trap_table->slots[index];
        if (slot->opline == opline) {
            return slot;
        }
        if (slot->opline == SWOW_BP_TRAP_SLOT_DELETED) {
            if (deleted == NULL) {
                deleted = slot;
            }
            continue;
        }
        if (slot->opline == SWOW_BP_TRAP_SLOT_EMPTY) {
            if (!create) {
                return NULL;
            }
            if (deleted == NULL) {
                deleted = slot;
            }
            break;
        }
    }
    if (create && deleted != NULL && swow_bp_trap_table->used < SWOW_BP_TRAP_TABLE_CAPACITY / 4 * 3) {
        deleted->opline = opline;
        deleted->refcount = 0;
        swow_bp_trap_table->used++;
        return deleted;
    }
    return NULL;
}

static void swow_bp_trap_table_remove(swow_bp_trap_slot_t *slot)
{
    slot->opline = SWOW_BP_TRAP_SLOT_DELETED;
    slot->original = NULL;
    slot->refcount = 0;
    swow_bp_trap_table->used--;
}
/* }}} */

/* {{{ handler writes */

#ifndef PHP_WIN32
/* Whether the page holding addr is writable. Only consulted with
 * opcache.protect_memory, which keeps shared memory read-only outside of
 * compilation; private memory must never be made read-only by us. */
static bool swow_bp_trap_is_writable(uintptr_t addr)
{
# if defined(__linux__)
    bool writable = true;
    FILE *maps = fopen("/proc/self/maps", "r");
    if (maps != NULL) {
        char line[512];
        while (fgets(line, sizeof(line), maps) != NULL) {
            unsigned long start, end;
            char perms[5];
            if (sscanf(line, "%lx-%lx %4s", &start, &end, perms) == 3 && addr >= start && addr < end) {
                writable = perms[1] == 'w';
                break;
            }
        }
        fclose(maps);
    }
    return writable;
# elif defined(__APPLE__)
    mach_vm_address_t address = (mach_vm_address_t) addr;
    mach_vm_size_t size = 0;
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t object = MACH_PORT_NULL;
    kern_return_t ret = mach_vm_region(mach_task_self(), &address, &size, VM_REGION_BASIC_INFO_64, (vm_region_info_t) &info, &count, &object);
    if (ret != KERN_SUCCESS || address > (mach_vm_address_t) addr) {
        return true;
    }
    return (info.protection & VM_PROT_WRITE) != 0;
# else
    (void) addr;
    return false; /* unknown: lift the protection and leave the page writable */
# endif
}
#endif

static void swow_bp_trap_write_handler(zend_op *opline, swow_bp_handler_t handler)
{
#ifndef PHP_WIN32
    uintptr_t page_size = (uintptr_t) sysconf(_SC_PAGESIZE);
    uintptr_t page = (uintptr_t) &opline->handler & ~(page_size - 1);
    size_t length = ((uintptr_t) &opline->handler + sizeof(opline->handler)) - page;
    bool restore = false;
    if (SWOW_BP_INI_LONG("opcache.protect_memory") != 0 && !swow_bp_trap_is_writable((uintptr_t) &opline->handler)) {
        (void) mprotect((void *) page, length, PROT_READ | PROT_WRITE);
# if defined(__linux__) || defined(__APPLE__)
        restore = true;
# endif
    }
#endif
    __atomic_store_n(&opline->handler, handler, __ATOMIC_RELEASE);
#ifndef PHP_WIN32
    if (restore) {
        (void) mprotect((void *) page, length, PROT_READ);
    }
#endif
}

/* The generic handler of an opline, as pass_two() would have chosen it
 * without type information; always semantically valid for the opline. */
static swow_bp_handler_t swow_bp_trap_generic_handler(const zend_op *opline)
{
    zend_op op = *opline;
    zend_vm_set_opcode_handler(&op);
    return op.handler;
}
/* }}} */
#endif /* SWOW_BP_TRAMPOLINE_SUPPORTED */

/* {{{ public */

bool swow_bp_trap_is_supported(const char **reason)
{
#if defined(PHP_WIN32)
    *reason = "not supported on Windows yet";
    return false;
#elif !defined(SWOW_BP_TRAMPOLINE_SUPPORTED)
    *reason = "unsupported Zend VM kind or CPU architecture";
    return false;
#else
    if (swow_bp_trap_table == NULL) {
        *reason = "breakpoint table is unavailable";
        return false;
    }
    *reason = NULL;
    return true;
#endif
}

const char *swow_bp_trap_vm_kind_name(void)
{
    switch (zend_vm_kind()) {
        case ZEND_VM_KIND_CALL:
            return "call";
        case ZEND_VM_KIND_SWITCH:
            return "switch";
        case ZEND_VM_KIND_GOTO:
            return "goto";
        case ZEND_VM_KIND_HYBRID:
            return "hybrid";
#ifdef ZEND_VM_KIND_TAILCALL
        case ZEND_VM_KIND_TAILCALL:
            return "tailcall";
#endif
        default:
            return "unknown";
    }
}

/*
 * JIT is considered active when opcache is loaded and enabled for this SAPI,
 * has a JIT buffer, and opcache.jit is not one of the "off" values. This is
 * deliberately conservative: traps are refused even if the JIT later turned
 * itself off at startup, because a trap in JIT-compiled code silently never
 * fires (and arming under the hot-function trigger was seen to hang).
 */
/* Whether opcache compiles scripts in this SAPI at all. */
static bool swow_bp_trap_opcache_enabled(void)
{
    if (zend_get_extension("Zend OPcache") == NULL) {
        return false;
    }
    if (!SWOW_BP_INI_LONG("opcache.enable")) {
        return false;
    }
    if ((strcmp(sapi_module.name, "cli") == 0 || strcmp(sapi_module.name, "phpdbg") == 0) &&
        !SWOW_BP_INI_LONG("opcache.enable_cli")) {
        return false;
    }
    return true;
}

bool swow_bp_trap_optimizer_enabled(void)
{
    if (!swow_bp_trap_opcache_enabled()) {
        return false;
    }
    /* a bit mask usually written in hex ("0x7FFEBFFF"), which zend_ini_long()
     * would read as 0 */
    const char *level = zend_ini_string("opcache.optimization_level", sizeof("opcache.optimization_level") - 1, 0);
    return level != NULL && strtoul(level, NULL, 0) != 0;
}

bool swow_bp_trap_jit_enabled(void)
{
    if (!swow_bp_trap_opcache_enabled()) {
        return false;
    }
    if (SWOW_BP_INI_LONG("opcache.jit_buffer_size") <= 0) {
        return false;
    }
    const char *jit = zend_ini_string("opcache.jit", sizeof("opcache.jit") - 1, 0);
    if (jit == NULL || jit[0] == '\0') {
        return false;
    }
    static const char *const off_values[] = { "disable", "off", "0", "false", "no" };
    for (size_t i = 0; i < CAT_ARRAY_SIZE(off_values); i++) {
        if (strcasecmp(jit, off_values[i]) == 0) {
            return false;
        }
    }
    return true;
}

bool swow_bp_trap_arm(zend_op *opline, swow_bp_handler_t *original, const char **error)
{
#ifndef SWOW_BP_TRAMPOLINE_SUPPORTED
    (void) opline; (void) original;
    *error = "unsupported Zend VM kind or CPU architecture";
    return false;
#else
    swow_bp_trap_table_lock();
    swow_bp_trap_slot_t *slot = swow_bp_trap_table_find((uintptr_t) opline, true);
    if (slot == NULL) {
        swow_bp_trap_table_unlock();
        *error = "too many trapped oplines";
        return false;
    }
    swow_bp_handler_t current = opline->handler;
    if (slot->refcount == 0) {
        /* a trampoline without a slot was left by a process that went away */
        slot->original = current == SWOW_BP_TRAMPOLINE ? swow_bp_trap_generic_handler(opline) : current;
    }
    slot->refcount++;
    *original = slot->original;
    if (current != SWOW_BP_TRAMPOLINE) {
        swow_bp_trap_write_handler(opline, SWOW_BP_TRAMPOLINE);
    }
    swow_bp_trap_table_unlock();
    return true;
#endif
}

void swow_bp_trap_disarm(zend_op *opline, swow_bp_handler_t original)
{
#ifdef SWOW_BP_TRAMPOLINE_SUPPORTED
    swow_bp_trap_table_lock();
    swow_bp_trap_slot_t *slot = swow_bp_trap_table_find((uintptr_t) opline, false);
    bool restore = true;
    if (slot != NULL) {
        original = slot->original;
        if (--slot->refcount > 0) {
            restore = false;
        } else {
            swow_bp_trap_table_remove(slot);
        }
    }
    if (restore && opline->handler == SWOW_BP_TRAMPOLINE) {
        swow_bp_trap_write_handler(opline, original);
    }
    swow_bp_trap_table_unlock();
#else
    (void) opline; (void) original;
#endif
}

void swow_bp_trap_retain(const zend_op *opline, swow_bp_handler_t original)
{
#ifdef SWOW_BP_TRAMPOLINE_SUPPORTED
    swow_bp_trap_table_lock();
    swow_bp_trap_slot_t *slot = swow_bp_trap_table_find((uintptr_t) opline, true);
    if (slot != NULL) {
        if (slot->refcount == 0) {
            slot->original = original;
        }
        slot->refcount++;
    }
    swow_bp_trap_table_unlock();
#else
    (void) opline; (void) original;
#endif
}

swow_bp_handler_t swow_bp_trap_original_handler(const zend_op *opline)
{
#ifndef SWOW_BP_TRAMPOLINE_SUPPORTED
    (void) opline;
    return NULL;
#else
    swow_bp_handler_t original = NULL;
    if (swow_bp_trap_table == NULL) {
        return swow_bp_trap_generic_handler(opline);
    }
    swow_bp_trap_table_lock();
    swow_bp_trap_slot_t *slot = swow_bp_trap_table_find((uintptr_t) opline, false);
    if (slot != NULL) {
        original = slot->original;
    }
    swow_bp_trap_table_unlock();
    return original != NULL ? original : swow_bp_trap_generic_handler(opline);
#endif
}

zend_result swow_bp_trap_module_init(void)
{
#ifdef SWOW_BP_TRAMPOLINE_SUPPORTED
    /* mapped before any fork, so prefork children share reference counts */
    void *table = mmap(NULL, sizeof(swow_bp_trap_table_t), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
    if (table != MAP_FAILED) {
        swow_bp_trap_table = (swow_bp_trap_table_t *) table;
    }
#endif
    return SUCCESS;
}

void swow_bp_trap_module_shutdown(void)
{
#ifdef SWOW_BP_TRAMPOLINE_SUPPORTED
    if (swow_bp_trap_table != NULL) {
        (void) munmap(swow_bp_trap_table, sizeof(swow_bp_trap_table_t));
        swow_bp_trap_table = NULL;
    }
#endif
}
/* }}} */
