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

#include "swow_signal.h"

#ifndef PHP_WIN32

#include "cat_interrupt.h"

/* The descriptor pair that turns a signal into a readable event. libcat drains
 * the read end, so this side only writes and no handler ever reads. A signal
 * disposition and the pcntl table are process wide, so every runtime of the
 * process shares the pair: the first one creates it and the last one closes it */
static int swow_signal_interrupt_read_fd = -1;
/* the write end is read inside a signal handler, so it is an atomic integer */
static volatile sig_atomic_t swow_signal_interrupt_write_fd = -1;
static unsigned int swow_signal_interrupt_users;
/* the table below is process wide as well, so the pair and the wrappers move
 * together under one lock */
static uv_mutex_t swow_signal_lock;

/* The action that pcntl installed for a signal, called after the notification
 * byte is written. A signal without an entry is not wrapped */
static struct sigaction swow_signal_handlers[NSIG];
static bool swow_signal_wrapped[NSIG];

/* SIGCHLD has a second owner: while a coroutine waits for a child in libcat, libuv holds the
 * disposition to wake that wait, and pcntl_signal(SIGCHLD, ...) of another coroutine replaces
 * it. The action of libuv is kept here so that both keep working:
 *
 * | pcntl_signal(SIGCHLD, ...) during a wait | what keeps the wait alive                   |
 * | a handler                                | the wrapper also calls the handler of libuv |
 * | SIG_DFL                                  | the action of libuv is installed again      |
 * | SIG_IGN                                  | nothing: the kernel reaps the children and  |
 * |                                          | sends no signal, as it does natively        |
 *
 * libuv resets the disposition to SIG_DFL when its last wait ends, which would drop the
 * handler of pcntl; swow_signal_sigchld_after_event_loop_wait() puts the wrapper back. */
static struct sigaction swow_signal_sigchld_event_loop_action;
/* read inside the signal handler */
static void (*volatile swow_signal_sigchld_event_loop_handler)(int) = NULL;

/* libuv installs its handler without SA_SIGINFO, PHP (pcntl and zend signals) with it */
static bool swow_signal_action_is_of_event_loop(const struct sigaction *action)
{
    return !(action->sa_flags & SA_SIGINFO) && action->sa_handler != SIG_DFL && action->sa_handler != SIG_IGN;
}

static zif_handler original_pcntl_signal = (zif_handler) -1;

static void swow_signal_interrupt_write(int signo)
{
    /* A failed write must not change the errno of the interrupted code */
    int saved_errno = errno;
    int fd = (int) swow_signal_interrupt_write_fd;
    char byte = (char) signo;

    if (fd >= 0) {
        /* A full pair loses the notification, and the handler still runs. The
         * peer can be gone, which must not raise SIGPIPE */
#ifdef MSG_NOSIGNAL
        ssize_t ignored = send(fd, &byte, 1, MSG_NOSIGNAL);
#else
        ssize_t ignored = write(fd, &byte, 1);
#endif
        (void) ignored;
    }
    errno = saved_errno;
}

static void swow_signal_interrupt_handler(int signo, siginfo_t *info, void *context)
{
    struct sigaction *handler = &swow_signal_handlers[signo];

    swow_signal_interrupt_write(signo);

    if (handler->sa_flags & SA_SIGINFO) {
        if (handler->sa_sigaction != NULL) {
            handler->sa_sigaction(signo, info, context);
        }
    } else if (handler->sa_handler != SIG_DFL && handler->sa_handler != SIG_IGN) {
        handler->sa_handler(signo);
    }
    if (signo == SIGCHLD) {
        /* the handler of libuv only writes to its pipe, and finds no watcher once the
         * waits have ended */
        void (*event_loop_handler)(int) = swow_signal_sigchld_event_loop_handler;
        if (event_loop_handler != NULL) {
            event_loop_handler(signo);
        }
    }
}

/* The caller holds swow_signal_lock */
static zend_result swow_signal_interrupt_create(void)
{
    int fds[2];

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
        return FAILURE;
    }
    /* The writer must never block a handler, and the pair must not leak into an
     * exec'd program */
    if (fcntl(fds[1], F_SETFL, O_NONBLOCK) != 0 ||
        fcntl(fds[0], F_SETFD, FD_CLOEXEC) != 0 ||
        fcntl(fds[1], F_SETFD, FD_CLOEXEC) != 0) {
        close(fds[0]);
        close(fds[1]);
        return FAILURE;
    }
    swow_signal_interrupt_read_fd = fds[0];
    swow_signal_interrupt_write_fd = fds[1];
    return SUCCESS;
}

/* Watch the pair on the current runtime. Repeating it against the same
 * descriptor only re-arms the watcher that is already there */
static zend_result swow_signal_interrupt_arm(void)
{
    if (!cat_interrupt_source_set(swow_signal_interrupt_read_fd)) {
        return FAILURE;
    }
    return SUCCESS;
}

/* The caller holds swow_signal_lock */
static zend_result swow_signal_interrupt_ensure(void)
{
    if (swow_signal_interrupt_read_fd < 0 && swow_signal_interrupt_create() != SUCCESS) {
        return FAILURE;
    }
    return swow_signal_interrupt_arm();
}

/* Chain the wrapper in front of the handler that pcntl just installed. The
 * wrapper copies the action, so it keeps the restart flag and the mask */
static void swow_signal_wrap(int signo)
{
    struct sigaction current;
    struct sigaction wrapper;
    bool armed;

    uv_mutex_lock(&swow_signal_lock);
    /* The source is armed on the first handler that needs it: a program that
     * never installs one keeps the loop free to report a deadlock */
    armed = swow_signal_interrupt_ensure() == SUCCESS;
    if (!armed) {
        uv_mutex_unlock(&swow_signal_lock);
        php_error_docref(NULL, E_WARNING,
            "Unable to arm the signal interrupt source, waits will not end early");
        return;
    }
    if (sigaction(signo, NULL, &current) != 0) {
        uv_mutex_unlock(&swow_signal_lock);
        return;
    }
    if ((current.sa_flags & SA_SIGINFO) && current.sa_sigaction == swow_signal_interrupt_handler) {
        swow_signal_wrapped[signo] = true;
        uv_mutex_unlock(&swow_signal_lock);
        return;
    }
    swow_signal_handlers[signo] = current;

    wrapper = current;
    wrapper.sa_flags |= SA_SIGINFO;
    wrapper.sa_sigaction = swow_signal_interrupt_handler;
    if (sigaction(signo, &wrapper, NULL) == 0) {
        swow_signal_wrapped[signo] = true;
    }
    uv_mutex_unlock(&swow_signal_lock);
}

/* Restore the action that the wrap replaced, and only while the wrapper still
 * sits there: another part of the process may have replaced it since */
static void swow_signal_unwrap(int signo)
{
    struct sigaction current;

    if (!swow_signal_wrapped[signo]) {
        return;
    }
    swow_signal_wrapped[signo] = false;
    if (sigaction(signo, NULL, &current) != 0) {
        return;
    }
    if (!(current.sa_flags & SA_SIGINFO) || current.sa_sigaction != swow_signal_interrupt_handler) {
        return;
    }
    sigaction(signo, &swow_signal_handlers[signo], NULL);
}

/* Put the wrapper of SIGCHLD back after libuv reset the disposition at the end of its last
 * wait, and forget the action of libuv, which is no longer in use. */
void swow_signal_sigchld_after_event_loop_wait(void)
{
    struct sigaction current;
    struct sigaction wrapper;

    uv_mutex_lock(&swow_signal_lock);
    if (sigaction(SIGCHLD, NULL, &current) == 0 && current.sa_handler == SIG_DFL && !(current.sa_flags & SA_SIGINFO)) {
        swow_signal_sigchld_event_loop_handler = NULL;
        if (swow_signal_wrapped[SIGCHLD]) {
            wrapper = swow_signal_handlers[SIGCHLD];
            wrapper.sa_flags |= SA_SIGINFO;
            wrapper.sa_sigaction = swow_signal_interrupt_handler;
            (void) sigaction(SIGCHLD, &wrapper, NULL);
        }
    }
    uv_mutex_unlock(&swow_signal_lock);
}

/* Between the original pcntl_signal() and the fix-up after it, SIGCHLD has the
 * disposition that pcntl installed, without the handler of libuv. A child that
 * exits right then is never reported to the waits, which then hang:
 *
 * | pcntl_signal(SIGCHLD, ...) | a SIGCHLD inside the window goes to |
 * | a handler                  | the handler of pcntl only           |
 * | SIG_DFL                    | nobody, the kernel discards it      |
 *
 * Blocking SIGCHLD around the call would not close it, as another thread may take
 * the signal. Once the final disposition is in place, call the handler of libuv
 * once: the waits only retry wait4() with WNOHANG, so a wake-up without an exited
 * child costs one system call per wait and changes nothing.
 * The handler of libuv takes the signal lock of libuv, and a signal that came in
 * on this thread meanwhile would run the same handler and wait for that lock
 * forever, so all signals stay blocked here as libuv itself does around the lock. */
static void swow_signal_sigchld_notify_event_loop(void (*event_loop_handler)(int))
{
    sigset_t all;
    sigset_t saved;
    int saved_errno;

    if (event_loop_handler == NULL) {
        return;
    }
    saved_errno = errno;
    sigfillset(&all);
    if (pthread_sigmask(SIG_SETMASK, &all, &saved) == 0) {
        event_loop_handler(SIGCHLD);
        (void) pthread_sigmask(SIG_SETMASK, &saved, NULL);
    }
    errno = saved_errno;
}

static PHP_FUNCTION(swow_pcntl_signal)
{
    zend_long signo;
    struct sigaction previous;
    bool has_previous = false;

    /* SIGCHLD may belong to libuv right now, see swow_signal_sigchld_event_loop_action */
    if (ZEND_NUM_ARGS() >= 2 && zval_get_long(ZEND_CALL_ARG(execute_data, 1)) == SIGCHLD) {
        has_previous = sigaction(SIGCHLD, NULL, &previous) == 0;
    }

    /* The original call installs the core handler; the wrapper is chained in
     * front of it afterwards. The arguments stay untouched */
    original_pcntl_signal(INTERNAL_FUNCTION_PARAM_PASSTHRU);

    if (UNEXPECTED(EG(exception) != NULL)) {
        RETURN_THROWS();
    }
    if (Z_TYPE_P(return_value) != IS_TRUE) {
        return;
    }

    /* the frame holds what the caller passed, and a weak mode call accepts a
     * numeric string or a float for the signal */
    signo = zval_get_long(ZEND_CALL_ARG(execute_data, 1));
    if (signo < 1 || signo >= NSIG) {
        return;
    }

    void (*notify_handler)(int) = NULL;

    uv_mutex_lock(&swow_signal_lock);
    if (has_previous && swow_signal_action_is_of_event_loop(&previous)) {
        swow_signal_sigchld_event_loop_action = previous;
        swow_signal_sigchld_event_loop_handler = previous.sa_handler;
    }

    if (Z_TYPE_P(ZEND_CALL_ARG(execute_data, 2)) == IS_LONG) {
        /* pcntl just installed SIG_DFL or SIG_IGN, and that disposition has to
         * stay: only stop writing the notification byte */
        swow_signal_wrapped[signo] = false;
        if (signo == SIGCHLD && swow_signal_sigchld_event_loop_handler != NULL) {
            if (Z_LVAL_P(ZEND_CALL_ARG(execute_data, 2)) == (zend_long) SIG_DFL) {
                /* the default action and the handler of libuv both leave the children to
                 * the waits, so the waits of libuv can have the signal back */
                (void) sigaction(SIGCHLD, &swow_signal_sigchld_event_loop_action, NULL);
                notify_handler = swow_signal_sigchld_event_loop_action.sa_handler;
            }
            swow_signal_sigchld_event_loop_handler = NULL;
        }
        uv_mutex_unlock(&swow_signal_lock);
    } else {
        if (signo == SIGCHLD) {
            notify_handler = swow_signal_sigchld_event_loop_handler;
        }
        uv_mutex_unlock(&swow_signal_lock);
        swow_signal_wrap(signo);
    }

    if (notify_handler != NULL) {
        swow_signal_sigchld_notify_event_loop(notify_handler);
    }
}

/* The child inherits the pair that the parent's loop reads, so a write there
 * would wake the parent. Give the child its own pair; the installed wrappers
 * look the write end up again on every call */
void swow_signal_interrupt_after_fork_child(void)
{
    int old_read;
    int old_write;

    uv_mutex_lock(&swow_signal_lock);
    old_read = swow_signal_interrupt_read_fd;
    old_write = (int) swow_signal_interrupt_write_fd;
    if (old_read < 0) {
        uv_mutex_unlock(&swow_signal_lock);
        return;
    }
    /* forget the parent's pair before anything can write to it */
    swow_signal_interrupt_write_fd = -1;
    swow_signal_interrupt_read_fd = -1;
    if (swow_signal_interrupt_create() != SUCCESS || swow_signal_interrupt_arm() != SUCCESS) {
        /* the wrappers now write to no descriptor, which costs the notification
         * but keeps the core handler running */
        php_error_docref(NULL, E_WARNING, "Unable to rearm the signal interrupt source after fork");
    }
    uv_mutex_unlock(&swow_signal_lock);

    close(old_write);
    close(old_read);
}

zend_result swow_signal_runtime_init(INIT_FUNC_ARGS)
{
    uv_mutex_lock(&swow_signal_lock);
    swow_signal_interrupt_users++;
    /* a runtime that starts after the first handler was installed watches the
     * pair that is already there */
    if (swow_signal_interrupt_read_fd >= 0) {
        swow_signal_interrupt_arm();
    }
    uv_mutex_unlock(&swow_signal_lock);

    return SUCCESS;
}

zend_result swow_signal_runtime_shutdown(SHUTDOWN_FUNC_ARGS)
{
    int signo;

    uv_mutex_lock(&swow_signal_lock);
    if (swow_signal_interrupt_users > 1) {
        /* another runtime still uses the pair and the wrappers */
        swow_signal_interrupt_users--;
        uv_mutex_unlock(&swow_signal_lock);
        return SUCCESS;
    }
    swow_signal_interrupt_users = 0;

    for (signo = 1; signo < NSIG; signo++) {
        swow_signal_unwrap(signo);
    }

    /* Stop the watcher before its descriptor goes away, and do it without
     * interrupting: the runtime is shutting down, so no waiter has to end
     * early. The event runtime closes the watcher again, which is a no-op */
    cat_interrupt_poll_close();

    if (swow_signal_interrupt_read_fd >= 0) {
        close((int) swow_signal_interrupt_write_fd);
        close(swow_signal_interrupt_read_fd);
        swow_signal_interrupt_write_fd = -1;
        swow_signal_interrupt_read_fd = -1;
    }
    uv_mutex_unlock(&swow_signal_lock);

    return SUCCESS;
}

#else /* PHP_WIN32 */

/* Windows has no pcntl, so no handler can be delayed by a wait, and libuv only
 * reports console events. The runtime keeps the same entry points */

void swow_signal_interrupt_after_fork_child(void)
{
}

zend_result swow_signal_runtime_init(INIT_FUNC_ARGS)
{
    return SUCCESS;
}

zend_result swow_signal_runtime_shutdown(SHUTDOWN_FUNC_ARGS)
{
    return SUCCESS;
}

#endif /* PHP_WIN32 */

SWOW_API zend_class_entry *swow_signal_ce;

SWOW_API zend_class_entry *swow_signal_exception_ce;

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Swow_Signal_kill, 0, 2, IS_VOID, 0)
    ZEND_ARG_TYPE_INFO(0, pid, IS_LONG, 0)
    ZEND_ARG_TYPE_INFO(0, signal, IS_LONG, 0)
ZEND_END_ARG_INFO()

static PHP_METHOD(Swow_Signal, kill)
{
    zend_long pid;
    zend_long signum;
    cat_bool_t ret;

    ZEND_PARSE_PARAMETERS_START(2, 2)
        Z_PARAM_LONG(pid)
        Z_PARAM_LONG(signum)
    ZEND_PARSE_PARAMETERS_END();

    ret = cat_kill(pid, signum);

    if (UNEXPECTED(!ret)) {
        swow_throw_exception_with_last(swow_signal_exception_ce);
        RETURN_THROWS();
    }
}

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Swow_Signal_wait, 0, 1, IS_VOID, 0)
    ZEND_ARG_TYPE_INFO(0, signal, IS_LONG, 0)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, timeout, IS_LONG, 0, "-1")
ZEND_END_ARG_INFO()

static PHP_METHOD(Swow_Signal, wait)
{
    zend_long signum;
    zend_long timeout = -1;
    cat_bool_t ret;

    ZEND_PARSE_PARAMETERS_START(1, 2)
        Z_PARAM_LONG(signum)
        Z_PARAM_OPTIONAL
        Z_PARAM_LONG(timeout)
    ZEND_PARSE_PARAMETERS_END();

    ret = cat_signal_wait(signum, timeout);

    if (UNEXPECTED(!ret)) {
        swow_throw_exception_with_last(swow_signal_exception_ce);
        RETURN_THROWS();
    }
}

static const zend_function_entry swow_signal_methods[] = {
    PHP_ME(Swow_Signal, wait, arginfo_class_Swow_Signal_wait, ZEND_ACC_STATIC | ZEND_ACC_PUBLIC)
    PHP_ME(Swow_Signal, kill, arginfo_class_Swow_Signal_kill, ZEND_ACC_STATIC | ZEND_ACC_PUBLIC)
    PHP_FE_END
};

zend_result swow_signal_module_init(INIT_FUNC_ARGS)
{
#ifndef PHP_WIN32
    /* one lock for every runtime of the process, created once in module init */
    if (uv_mutex_init(&swow_signal_lock) != 0) {
        return FAILURE;
    }
    {
        zend_function *pcntl_signal_function =
            (zend_function *) zend_hash_str_find_ptr(CG(function_table), ZEND_STRL("pcntl_signal"));
        if (pcntl_signal_function != NULL && pcntl_signal_function->type == ZEND_INTERNAL_FUNCTION) {
            original_pcntl_signal = pcntl_signal_function->internal_function.handler;
            pcntl_signal_function->internal_function.handler = PHP_FN(swow_pcntl_signal);
        }
    }
#endif

    swow_signal_ce = swow_register_internal_class(
        "Swow\\Signal", NULL, swow_signal_methods,
        NULL, NULL, cat_false, cat_false,
        swow_create_object_deny, NULL, 0
    );

#define SWOW_SIGNAL_GEN(name) zend_declare_class_constant_long(swow_signal_ce, ZEND_STRL(#name), SIG##name);
    CAT_SIGNAL_MAP(SWOW_SIGNAL_GEN)
#undef SWOW_SIGNAL_GEN

    swow_signal_exception_ce = swow_register_internal_class(
        "Swow\\SignalException", swow_exception_ce, NULL, NULL, NULL, cat_true, cat_true, NULL, NULL, 0
    );

    return SUCCESS;
}
