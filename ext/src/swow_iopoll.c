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

/*
 * Io\Poll, driven by the coroutine scheduler.
 *
 * A Context keeps the descriptors it watches. wait() suspends the calling
 * coroutine on a libcat timer until one of them is ready, so other coroutines
 * keep running. Only one wait() runs at a time on a Context; the others queue
 * in call order.
 */

#include "swow_iopoll.h"

#if PHP_VERSION_ID < 80100

zend_result swow_iopoll_module_init(INIT_FUNC_ARGS)
{
    (void) type;
    (void) module_number;
    return SUCCESS;
}

#else

#include "swow_stream.h"

#include "Zend/zend_enum.h"
#include "Zend/zend_interfaces.h"
#include "ext/date/php_date.h"
#include "main/php_streams.h"
#include "main/php_network.h"

#include "cat_coroutine.h"
#include "cat_poll.h"
#include "cat_time.h"

/* Io\Poll\Event cases, registered in this order */
#define SWOW_IOPOLL_EVENT_MAP(XX) \
    XX(Read,          (1u << 0)) \
    XX(Write,         (1u << 1)) \
    XX(Error,         (1u << 2)) \
    XX(HangUp,        (1u << 3)) \
    XX(ReadHangUp,    (1u << 4)) \
    XX(OneShot,       (1u << 5)) \
    XX(EdgeTriggered, (1u << 6))
#define SWOW_IOPOLL_EVENT_COUNT 7

#define SWOW_IOPOLL_READ_REQUEST (POLLIN)
#define SWOW_IOPOLL_WRITE_REQUEST (POLLOUT)

/* Io\Poll\Backend cases */
typedef enum swow_iopoll_backend_e {
    SWOW_IOPOLL_BACKEND_AUTO = 0,
    SWOW_IOPOLL_BACKEND_POLL,
    SWOW_IOPOLL_BACKEND_EPOLL,
    SWOW_IOPOLL_BACKEND_KQUEUE,
    SWOW_IOPOLL_BACKEND_EVENTPORTS,
    SWOW_IOPOLL_BACKEND_WSAPOLL,
    SWOW_IOPOLL_BACKEND_POLLSET,
} swow_iopoll_backend_t;
#define SWOW_IOPOLL_BACKEND_COUNT 7

/* Io\Poll\PollException error codes, kept in step with the constants below */
#define SWOW_IOPOLL_ERROR_INTERRUPTED 7

static zend_class_entry *swow_iopoll_io_exception_ce;
static zend_class_entry *swow_iopoll_context_ce;
static zend_class_entry *swow_iopoll_watcher_ce;
static zend_class_entry *swow_iopoll_handle_ce;
static zend_class_entry *swow_iopoll_stream_handle_ce;
static zend_class_entry *swow_iopoll_event_ce;
static zend_class_entry *swow_iopoll_backend_ce;

static zend_class_entry *swow_iopoll_poll_exception_ce;
static zend_class_entry *swow_iopoll_failed_operation_ce;
static zend_class_entry *swow_iopoll_failed_context_init_ce;
static zend_class_entry *swow_iopoll_failed_handle_add_ce;
static zend_class_entry *swow_iopoll_failed_watcher_modify_ce;
static zend_class_entry *swow_iopoll_failed_wait_ce;
static zend_class_entry *swow_iopoll_backend_unavailable_ce;
static zend_class_entry *swow_iopoll_inactive_watcher_ce;
static zend_class_entry *swow_iopoll_handle_already_watched_ce;
static zend_class_entry *swow_iopoll_invalid_handle_ce;

static zend_object_handlers swow_iopoll_context_handlers;
static zend_object_handlers swow_iopoll_watcher_handlers;
static zend_object_handlers swow_iopoll_stream_handle_handlers;

/* The handle layout is private to this module, so a user class must not be able
 * to claim the interface and reach add() as an object of another layout.
 *
 * The callback lost its return value in PHP 8.7 */
#if PHP_VERSION_ID >= 80700
# define SWOW_IOPOLL_IMPLEMENT_RET void
# define SWOW_IOPOLL_IMPLEMENT_OK
# define SWOW_IOPOLL_IMPLEMENT_FAIL
#else
# define SWOW_IOPOLL_IMPLEMENT_RET int
# define SWOW_IOPOLL_IMPLEMENT_OK return SUCCESS
# define SWOW_IOPOLL_IMPLEMENT_FAIL return FAILURE
#endif

static SWOW_IOPOLL_IMPLEMENT_RET swow_iopoll_handle_implement_interface(
    zend_class_entry *iface, zend_class_entry *implementor)
{
    (void) iface;

    if (implementor->type == ZEND_USER_CLASS) {
        zend_error_noreturn(E_ERROR, "Io\\Poll\\Handle cannot be implemented by user classes");
        SWOW_IOPOLL_IMPLEMENT_FAIL;
    }

    SWOW_IOPOLL_IMPLEMENT_OK;
}

/* The cases in registration order. The case objects belong to the current
 * request, so they are looked up on use and never kept. The names are static
 * strings, which is what makes the lookup portable to the PHP versions without
 * a case id accessor */

static const char *const swow_iopoll_event_names[SWOW_IOPOLL_EVENT_COUNT] = {
    "Read", "Write", "Error", "HangUp", "ReadHangUp", "OneShot", "EdgeTriggered",
};

static const char *const swow_iopoll_backend_names[SWOW_IOPOLL_BACKEND_COUNT] = {
    "Auto", "Poll", "Epoll", "Kqueue", "EventPorts", "WSAPoll",
    /* AIX, not part of the core enumeration */
    "Pollset",
};

/* the index of the case, or -1 when the object is not a case of the enum */
static int swow_iopoll_case_index_of(
    zend_object *case_obj, const char *const *names, int count)
{
    zval *name_zv;
    const char *name;
    size_t len;
    int i;

    if (!(case_obj->ce->ce_flags & ZEND_ACC_ENUM)) {
        return -1;
    }
    name_zv = zend_enum_fetch_case_name(case_obj);
    name = Z_STRVAL_P(name_zv);
    len = Z_STRLEN_P(name_zv);
    for (i = 0; i < count; i++) {
        if (strlen(names[i]) == len && memcmp(names[i], name, len) == 0) {
            return i;
        }
    }
    return -1;
}

/* StreamPollHandle */

/* a closed resource keeps the IS_RESOURCE type, its resource type becomes -1 */
static zend_always_inline bool swow_iopoll_stream_is_live(const zval *stream)
{
    return Z_TYPE_P(stream) == IS_RESOURCE && Z_RES_P(stream)->type != (int) -1;
}

typedef struct swow_iopoll_stream_handle_s {
    zval stream;
    php_socket_t fd;
    zend_object std;
} swow_iopoll_stream_handle_t;

static zend_always_inline swow_iopoll_stream_handle_t *swow_iopoll_stream_handle_from_object(zend_object *obj)
{
    return (swow_iopoll_stream_handle_t *) ((char *) obj - offsetof(swow_iopoll_stream_handle_t, std));
}

#define swow_iopoll_stream_handle_from_zv(zv) swow_iopoll_stream_handle_from_object(Z_OBJ_P(zv))

/* Watcher */

typedef struct swow_iopoll_context_s swow_iopoll_context_t;

typedef struct swow_iopoll_watcher_s {
    zval handle;      /* StreamPollHandle object */
    /* raw back pointer: a strong reference here would form a cycle with the
     * watcher table of the context, which the cycle collector cannot see
     * through this object layout and would never free */
    swow_iopoll_context_t *context;
    zval data;
    zend_array *watched;   /* list<Io\Poll\Event> */
    uint32_t watched_mask;
    uint32_t triggered_mask;
    php_socket_t fd;
    bool active;
    bool closed;
    /* a fired one shot stays registered but is not polled until a modify */
    bool disarmed;
    zend_object std;
} swow_iopoll_watcher_t;

static zend_always_inline swow_iopoll_watcher_t *swow_iopoll_watcher_from_object(zend_object *obj)
{
    return (swow_iopoll_watcher_t *) ((char *) obj - offsetof(swow_iopoll_watcher_t, std));
}

#define swow_iopoll_watcher_from_zv(zv) swow_iopoll_watcher_from_object(Z_OBJ_P(zv))

/* a watcher whose stream is gone can not be polled any more */
static zend_always_inline bool swow_iopoll_watcher_is_live(const swow_iopoll_watcher_t *watcher)
{
    const swow_iopoll_stream_handle_t *handle;

    if (Z_TYPE(watcher->handle) != IS_OBJECT) {
        return false;
    }
    handle = swow_iopoll_stream_handle_from_zv(&watcher->handle);
    return swow_iopoll_stream_is_live(&handle->stream) && handle->fd == watcher->fd;
}

/* Context */

struct swow_iopoll_context_s {
    zend_array *watchers;   /* fd => Watcher object */
    cat_queue_t waiters;
    bool waiting;
    /* the coroutine that polls the context, valid while waiting is set */
    cat_coroutine_t *owner;
    /* another coroutine changed the watched set, so the wait polls again */
    bool changed;
    /* the backend the caller asked for, Auto once it has not been given */
    int backend_case_id;
    bool constructed;
    zend_object std;
};

static zend_always_inline swow_iopoll_context_t *swow_iopoll_context_from_object(zend_object *obj)
{
    return (swow_iopoll_context_t *) ((char *) obj - offsetof(swow_iopoll_context_t, std));
}

#define swow_iopoll_context_from_zv(zv) swow_iopoll_context_from_object(Z_OBJ_P(zv))

/* event helpers */

static zend_always_inline uint32_t swow_iopoll_event_to_mask(zend_object *event)
{
    int index = swow_iopoll_case_index_of(event, swow_iopoll_event_names, SWOW_IOPOLL_EVENT_COUNT);

    /* unreachable for a validated event object */
    return index < 0 ? 0 : 1u << index;
}

static void swow_iopoll_mask_to_events(uint32_t mask, zval *return_value)
{
    int i;

    for (i = 0; i < SWOW_IOPOLL_EVENT_COUNT; i++) {
        if (mask & (1u << i)) {
            zval case_zv;
            zend_object *case_obj = zend_enum_get_case_cstr(swow_iopoll_event_ce, swow_iopoll_event_names[i]);
            if (UNEXPECTED(case_obj == NULL)) {
                continue;
            }
            ZVAL_OBJ_COPY(&case_zv, case_obj);
            add_next_index_zval(return_value, &case_zv);
        }
    }
}

static uint32_t swow_iopoll_parse_events(HashTable *events, bool *ok)
{
    uint32_t mask = 0;
    zval *zv;

    ZEND_HASH_FOREACH_VAL(events, zv) {
        if (UNEXPECTED(Z_TYPE_P(zv) != IS_OBJECT) ||
            UNEXPECTED(!instanceof_function(Z_OBJCE_P(zv), swow_iopoll_event_ce))) {
            *ok = false;
            return 0;
        }
        mask |= swow_iopoll_event_to_mask(Z_OBJ_P(zv));
    } ZEND_HASH_FOREACH_END();
    *ok = true;

    return mask;
}

/* the requests that go to the backend */
static zend_always_inline uint32_t swow_iopoll_mask_to_requests(uint32_t mask)
{
    uint32_t requests = 0;
    if (mask & (1u << 0)) {
        requests |= SWOW_IOPOLL_READ_REQUEST;
    }
    if (mask & (1u << 1)) {
        requests |= SWOW_IOPOLL_WRITE_REQUEST;
    }
    return requests;
}

/* an fd is reported ready for both directions on error or hangup */
static uint32_t swow_iopoll_mask_from_revents(uint32_t revents)
{
    uint32_t mask = 0;
    if (revents & POLLIN) {
        mask |= 1u << 0;
    }
    if (revents & POLLOUT) {
        mask |= 1u << 1;
    }
    if (revents & POLLERR) {
        mask |= 1u << 2;
    }
    if (revents & POLLHUP) {
        /* the loop reports a half close and a full close as the same
         * disconnect, so ReadHangUp is set here as well and the watcher mask
         * decides whether it is reported */
        mask |= 1u << 3;
        mask |= 1u << 4;
    }
    if (revents & POLLNVAL) {
        mask |= 1u << 2;
    }
    return mask;
}

/* time helpers */

/* -1 means wait without a timeout. An invalid duration sets *ok to false,
 * because the error value would collide with the no-timeout value */
static cat_timeout_t swow_iopoll_timeout_from_zval(zval *zv, bool *ok)
{
    zval rv;
    zval *seconds_zv, *nanoseconds_zv, *negative_zv;
    zend_long seconds, nanoseconds;
    uint64_t msec;

    *ok = true;
    if (zv == NULL || Z_TYPE_P(zv) == IS_NULL) {
        return CAT_TIMEOUT_FOREVER;
    }

    seconds_zv = zend_read_property(Z_OBJCE_P(zv), Z_OBJ_P(zv), ZEND_STRL("seconds"), true, &rv);
    nanoseconds_zv = zend_read_property(Z_OBJCE_P(zv), Z_OBJ_P(zv), ZEND_STRL("nanoseconds"), true, &rv);
    negative_zv = zend_read_property(Z_OBJCE_P(zv), Z_OBJ_P(zv), ZEND_STRL("negative"), true, &rv);

    if (UNEXPECTED(zend_is_true(negative_zv))) {
        /* a negative duration is a caller error, the core rejects it too */
        *ok = false;
        return 0;
    }

    seconds = zval_get_long(seconds_zv);
    nanoseconds = zval_get_long(nanoseconds_zv);

    /* the C side of the timer counts milliseconds, so round up rather than
     * turning a positive delay below one millisecond into a poll of zero */
    msec = ((uint64_t) seconds) * 1000u;
    if (nanoseconds > 0) {
        msec += ((uint64_t) nanoseconds + 999999u) / 1000000u;
    }
    if (msec > (uint64_t) INT32_MAX) {
        msec = (uint64_t) INT32_MAX;
    }

    return (cat_timeout_t) msec;
}

/* object handlers */

static zend_object *swow_iopoll_context_create_object(zend_class_entry *ce)
{
    swow_iopoll_context_t *context = zend_object_alloc(sizeof(*context), ce);

    context->watchers = zend_new_array(8);
    cat_queue_init(&context->waiters);
    context->waiting = false;
    context->changed = false;
    context->backend_case_id = SWOW_IOPOLL_BACKEND_AUTO;
    context->constructed = false;

    zend_object_std_init(&context->std, ce);
    object_properties_init(&context->std, ce);
#if PHP_VERSION_ID < 80300
    context->std.handlers = &swow_iopoll_context_handlers;
#endif

    return &context->std;
}

static void swow_iopoll_context_free_object(zend_object *obj)
{
    swow_iopoll_context_t *context = swow_iopoll_context_from_object(obj);
    zval *zv;

    if (context->watchers != NULL) {
        HashTable *watchers = context->watchers;
        context->watchers = NULL;
        ZEND_HASH_FOREACH_VAL(watchers, zv) {
            swow_iopoll_watcher_t *watcher;
            if (Z_TYPE_P(zv) != IS_OBJECT) {
                continue;
            }
            watcher = swow_iopoll_watcher_from_zv(zv);
            if (!swow_iopoll_watcher_is_live(watcher)) {
                watcher->closed = true;
            }
            watcher->active = false;
            watcher->fd = CAT_OS_INVALID_FD;
            watcher->context = NULL;
        } ZEND_HASH_FOREACH_END();
        zend_array_destroy(watchers);
    }

    zend_object_std_dtor(&context->std);
}

/* the watcher table is a reference this object owns */
static HashTable *swow_iopoll_context_get_gc(zend_object *obj, zval **table, int *n)
{
    swow_iopoll_context_t *context = swow_iopoll_context_from_object(obj);
    zval watchers;

    if (context->watchers != NULL) {
        ZVAL_ARR(&watchers, context->watchers);
        zend_get_gc_buffer *buffer = zend_get_gc_buffer_create();
        zend_get_gc_buffer_add_zval(buffer, &watchers);
        zend_get_gc_buffer_use(buffer, table, n);
    } else {
        *table = NULL;
        *n = 0;
    }

    return zend_std_get_properties(obj);
}

static zend_object *swow_iopoll_watcher_create_object(zend_class_entry *ce)
{
    swow_iopoll_watcher_t *watcher = zend_object_alloc(sizeof(*watcher), ce);

    ZVAL_UNDEF(&watcher->handle);
    watcher->context = NULL;
    ZVAL_NULL(&watcher->data);
    watcher->watched = NULL;
    watcher->watched_mask = 0;
    watcher->triggered_mask = 0;
    watcher->fd = CAT_OS_INVALID_FD;
    watcher->active = false;
    watcher->closed = false;
    watcher->disarmed = false;

    zend_object_std_init(&watcher->std, ce);
    object_properties_init(&watcher->std, ce);
#if PHP_VERSION_ID < 80300
    watcher->std.handlers = &swow_iopoll_watcher_handlers;
#endif

    return &watcher->std;
}

static void swow_iopoll_watcher_free_object(zend_object *obj)
{
    swow_iopoll_watcher_t *watcher = swow_iopoll_watcher_from_object(obj);

    if (watcher->watched != NULL) {
        zend_array_destroy(watcher->watched);
        watcher->watched = NULL;
    }
    zval_ptr_dtor(&watcher->handle);
    zval_ptr_dtor(&watcher->data);

    zend_object_std_dtor(&watcher->std);
}

/* the data may hold a reference back, so the collector has to see it */
static HashTable *swow_iopoll_watcher_get_gc(zend_object *obj, zval **table, int *n)
{
    swow_iopoll_watcher_t *watcher = swow_iopoll_watcher_from_object(obj);

    zend_get_gc_buffer *buffer = zend_get_gc_buffer_create();
    zend_get_gc_buffer_add_zval(buffer, &watcher->handle);
    zend_get_gc_buffer_add_zval(buffer, &watcher->data);
    zend_get_gc_buffer_use(buffer, table, n);

    return zend_std_get_properties(obj);
}

static zend_object *swow_iopoll_stream_handle_create_object(zend_class_entry *ce)
{
    swow_iopoll_stream_handle_t *handle = zend_object_alloc(sizeof(*handle), ce);

    ZVAL_UNDEF(&handle->stream);
    handle->fd = CAT_OS_INVALID_FD;

    zend_object_std_init(&handle->std, ce);
    object_properties_init(&handle->std, ce);
#if PHP_VERSION_ID < 80300
    handle->std.handlers = &swow_iopoll_stream_handle_handlers;
#endif

    return &handle->std;
}

static void swow_iopoll_stream_handle_free_object(zend_object *obj)
{
    swow_iopoll_stream_handle_t *handle = swow_iopoll_stream_handle_from_object(obj);

    zval_ptr_dtor(&handle->stream);

    zend_object_std_dtor(&handle->std);
}

/* arginfo */

ZEND_BEGIN_ARG_INFO_EX(arginfo_class_Io_Poll_Context___construct, 0, 0, 0)
    ZEND_ARG_OBJ_INFO(0, backend, Io\\Poll\\Backend, 1)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_OBJ_INFO_EX(arginfo_class_Io_Poll_Context_add, 0, 2, Io\\Poll\\Watcher, 0)
    ZEND_ARG_OBJ_INFO(0, handle, Io\\Poll\\Handle, 0)
    ZEND_ARG_TYPE_INFO(0, events, IS_ARRAY, 0)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, data, IS_MIXED, 1, "null")
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Io_Poll_Context_wait, 0, 0, IS_ARRAY, 0)
    ZEND_ARG_OBJ_INFO_WITH_DEFAULT_VALUE(0, timeout, Time\\Duration, 1, "null")
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, maxEvents, IS_LONG, 1, "null")
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_OBJ_INFO_EX(arginfo_class_Io_Poll_Context_getBackend, 0, 0, Io\\Poll\\Backend, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_INFO_EX(arginfo_class_Io_Poll_Watcher___construct, 0, 0, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_OBJ_INFO_EX(arginfo_class_Io_Poll_Watcher_getHandle, 0, 0, Io\\Poll\\Handle, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Io_Poll_Watcher_getWatchedEvents, 0, 0, IS_ARRAY, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Io_Poll_Watcher_getTriggeredEvents, 0, 0, IS_ARRAY, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Io_Poll_Watcher_getData, 0, 0, IS_MIXED, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Io_Poll_Watcher_hasTriggered, 0, 1, _IS_BOOL, 0)
    ZEND_ARG_OBJ_INFO(0, event, Io\\Poll\\Event, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Io_Poll_Watcher_isActive, 0, 0, _IS_BOOL, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Io_Poll_Watcher_modify, 0, 1, IS_VOID, 0)
    ZEND_ARG_TYPE_INFO(0, events, IS_ARRAY, 0)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, data, IS_MIXED, 1, "null")
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Io_Poll_Watcher_modifyEvents, 0, 1, IS_VOID, 0)
    ZEND_ARG_TYPE_INFO(0, events, IS_ARRAY, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Io_Poll_Watcher_modifyData, 0, 1, IS_VOID, 0)
    ZEND_ARG_TYPE_INFO(0, data, IS_MIXED, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Io_Poll_Watcher_remove, 0, 0, IS_VOID, 0)
ZEND_END_ARG_INFO()

/* a resource is not a valid zend_type, so these stay untyped like the core */
ZEND_BEGIN_ARG_INFO_EX(arginfo_class_StreamPollHandle___construct, 0, 0, 1)
    ZEND_ARG_INFO(0, stream)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_INFO_EX(arginfo_class_StreamPollHandle_getStream, 0, 0, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_StreamPollHandle_isValid, 0, 0, _IS_BOOL, 0)
ZEND_END_ARG_INFO()

/* helpers */

static zend_always_inline swow_iopoll_watcher_t *swow_iopoll_context_find(
    swow_iopoll_context_t *context, php_socket_t fd);
static bool swow_iopoll_is_duration(zend_class_entry *ce);
static zend_always_inline int swow_iopoll_backend_case_id_of(zend_object *obj);
static int swow_iopoll_backend_resolved_type(void);
static zend_always_inline bool swow_iopoll_backend_is_available(int case_id);
static zend_always_inline php_socket_t swow_iopoll_stream_handle_resolve_fd(
    swow_iopoll_stream_handle_t *handle);

static void swow_iopoll_throw(zend_class_entry *ce, const char *message)
{
    zend_throw_exception(ce, message, 0);
}

/* find the watcher for a descriptor */
static zend_always_inline swow_iopoll_watcher_t *swow_iopoll_context_find(
    swow_iopoll_context_t *context, php_socket_t fd)
{
    zval *zv = zend_hash_index_find(context->watchers, (zend_ulong) fd);
    if (zv == NULL || Z_TYPE_P(zv) != IS_OBJECT) {
        return NULL;
    }
    return swow_iopoll_watcher_from_zv(zv);
}

static void swow_iopoll_context_changed(swow_iopoll_context_t *context);

static void swow_iopoll_context_retire(swow_iopoll_context_t *context, swow_iopoll_watcher_t *watcher)
{
    php_socket_t fd = watcher->fd;
    watcher->fd = CAT_OS_INVALID_FD;
    watcher->active = false;
    watcher->context = NULL;
    watcher->watched_mask = 0;
    watcher->disarmed = false;
    if (fd != CAT_OS_INVALID_FD && context->watchers != NULL) {
        zval *cur = zend_hash_index_find(context->watchers, (zend_ulong) fd);
        if (cur != NULL && Z_TYPE_P(cur) == IS_OBJECT && Z_OBJ_P(cur) == &watcher->std) {
            zend_hash_index_del(context->watchers, (zend_ulong) fd);
        }
    }
}

static void swow_iopoll_watcher_sync_live(swow_iopoll_watcher_t *watcher)
{
    if (!watcher->active || swow_iopoll_watcher_is_live(watcher)) {
        return;
    }
    watcher->closed = true;
    if (watcher->context != NULL) {
        swow_iopoll_context_t *context = watcher->context;
        GC_ADDREF(&context->std);
        swow_iopoll_context_retire(context, watcher);
        swow_iopoll_context_changed(context);
        OBJ_RELEASE(&context->std);
    } else {
        watcher->active = false;
    }
}

/* retire every watcher whose stream was closed, after walking the table */
static void swow_iopoll_context_retire_closed(swow_iopoll_context_t *context)
{
    zval *zv;
    zend_ulong stale_count = 0;
    zend_ulong *stale_fds;

    ZEND_HASH_FOREACH_VAL(context->watchers, zv) {
        swow_iopoll_watcher_t *watcher = swow_iopoll_watcher_from_zv(zv);
        if (!swow_iopoll_watcher_is_live(watcher)) {
            stale_count++;
        }
    } ZEND_HASH_FOREACH_END();
    if (stale_count == 0) {
        return;
    }

    stale_fds = (zend_ulong *) safe_emalloc(stale_count, sizeof(*stale_fds), 0);
    stale_count = 0;
    ZEND_HASH_FOREACH_VAL(context->watchers, zv) {
        swow_iopoll_watcher_t *watcher = swow_iopoll_watcher_from_zv(zv);
        if (!swow_iopoll_watcher_is_live(watcher)) {
            stale_fds[stale_count++] = (zend_ulong) watcher->fd;
        }
    } ZEND_HASH_FOREACH_END();

    volatile bool bailout = false;
    zend_try {
        zend_ulong i;
        for (i = 0; i < stale_count; i++) {
            zval *stale_zv = zend_hash_index_find(context->watchers, stale_fds[i]);
            if (stale_zv != NULL && Z_TYPE_P(stale_zv) == IS_OBJECT) {
                swow_iopoll_watcher_t *stale_watcher = swow_iopoll_watcher_from_zv(stale_zv);
                if (!swow_iopoll_watcher_is_live(stale_watcher)) {
                    stale_watcher->closed = true;
                    swow_iopoll_context_retire(context, stale_watcher);
                }
            }
        }
    } zend_catch {
        bailout = true;
    } zend_end_try();
    efree(stale_fds);
    if (UNEXPECTED(bailout)) {
        zend_bailout();
    }
}

/* release the context and let the next waiter in */
static void swow_iopoll_context_release(swow_iopoll_context_t *context)
{
    context->waiting = false;
    context->owner = NULL;
    context->changed = false;
    if (!cat_queue_empty(&context->waiters)) {
        cat_coroutine_t *waiter = cat_queue_front_data(&context->waiters, cat_coroutine_t, waiter.node);
        cat_coroutine_schedule(waiter, IOPOLL, "Poll wait");
    }
}

/* another coroutine changed the watched set while a wait is suspended: wake the
 * owner so it polls the new set instead of dropping the change */
static void swow_iopoll_context_changed(swow_iopoll_context_t *context)
{
    if (!context->waiting || context->owner == NULL) {
        return;
    }
    if (UNEXPECTED(context->owner == CAT_COROUTINE_G(current))) {
        /* the owner changed the set from its own wait, for example from a
         * destructor run by the cycle collector; it polls again anyway */
        context->changed = true;
        return;
    }
    context->changed = true;
    cat_coroutine_schedule(context->owner, IOPOLL, "Poll wait");
}

/* Io\Poll\Context */

static PHP_METHOD(Io_Poll_Context, __construct)
{
    zval *backend = NULL;
    swow_iopoll_context_t *context;

    ZEND_PARSE_PARAMETERS_START(0, 1)
        Z_PARAM_OPTIONAL
        Z_PARAM_OBJECT_OR_NULL(backend)
    ZEND_PARSE_PARAMETERS_END();

    context = swow_iopoll_context_from_zv(ZEND_THIS);
    if (UNEXPECTED(context->constructed)) {
        zend_throw_error(NULL, "Io\\Poll\\Context object is already constructed");
        RETURN_THROWS();
    }
    context->constructed = true;

    if (backend != NULL && Z_TYPE_P(backend) == IS_OBJECT) {
        int case_id;

        if (UNEXPECTED(!instanceof_function(Z_OBJCE_P(backend), swow_iopoll_backend_ce))) {
            zend_argument_type_error(1, "must be of type Io\\Poll\\Backend");
            RETURN_THROWS();
        }
        /* the requested mechanism has to be one this platform offers, which is
         * what Backend::isAvailable() reports */
        case_id = swow_iopoll_backend_case_id_of(Z_OBJ_P(backend));
        if (UNEXPECTED(!swow_iopoll_backend_is_available(case_id))) {
            zend_throw_exception_ex(swow_iopoll_backend_unavailable_ce, 0,
                "Backend %s not available",
                case_id >= 0 ? swow_iopoll_backend_names[case_id] : "Auto");
            RETURN_THROWS();
        }
        context->backend_case_id = case_id;
    }
}

static PHP_METHOD(Io_Poll_Context, add)
{
    zval *handle, *data = NULL;
    HashTable *events;
    bool ok;
    uint32_t mask, requests;
    swow_iopoll_context_t *context;
    swow_iopoll_stream_handle_t *stream_handle;
    swow_iopoll_watcher_t *watcher;
    zval watcher_zv;

    ZEND_PARSE_PARAMETERS_START(2, 3)
        Z_PARAM_OBJECT(handle)
        Z_PARAM_ARRAY_HT(events)
        Z_PARAM_OPTIONAL
        Z_PARAM_ZVAL(data)
    ZEND_PARSE_PARAMETERS_END();

    if (UNEXPECTED(!instanceof_function(Z_OBJCE_P(handle), swow_iopoll_handle_ce))) {
        zend_argument_type_error(1, "must be of type Io\\Poll\\Handle");
        RETURN_THROWS();
    }
    /* the interface refuses user implementors, but check the exact class before
     * reading the private layout */
    if (UNEXPECTED(Z_OBJCE_P(handle) != swow_iopoll_stream_handle_ce)) {
        swow_iopoll_throw(swow_iopoll_invalid_handle_ce, "Invalid handle for polling");
        RETURN_THROWS();
    }

    mask = swow_iopoll_parse_events(events, &ok);
    if (UNEXPECTED(!ok)) {
        zend_argument_type_error(2, "must only contain Io\\Poll\\Event cases");
        RETURN_THROWS();
    }
    if (UNEXPECTED(mask & (1u << 6))) {
        /* the loop does not expose edge triggering */
        swow_iopoll_throw(swow_iopoll_failed_handle_add_ce, "The backend does not support edge triggering");
        RETURN_THROWS();
    }

    context = swow_iopoll_context_from_zv(ZEND_THIS);

    stream_handle = swow_iopoll_stream_handle_from_object(Z_OBJ_P(handle));
    stream_handle->fd = swow_iopoll_stream_handle_resolve_fd(stream_handle);
    if (UNEXPECTED(stream_handle->fd == CAT_OS_INVALID_FD)) {
        swow_iopoll_throw(swow_iopoll_invalid_handle_ce, "Invalid handle for polling");
        RETURN_THROWS();
    }
    {
        /* a watcher whose stream was closed still holds the descriptor number,
         * which another stream may have taken over; the core replaces it */
        swow_iopoll_watcher_t *existing = swow_iopoll_context_find(context, stream_handle->fd);
        if (existing != NULL) {
            swow_iopoll_stream_handle_t *existing_handle =
                swow_iopoll_stream_handle_from_zv(&existing->handle);
            if (swow_iopoll_stream_is_live(&existing_handle->stream)
                && existing_handle->fd == stream_handle->fd) {
                swow_iopoll_throw(swow_iopoll_handle_already_watched_ce, "Handle already added");
                RETURN_THROWS();
            }
            existing->closed = true;
            swow_iopoll_context_retire(context, existing);
            if (UNEXPECTED(EG(exception) != NULL)) {
                RETURN_THROWS();
            }
            stream_handle->fd = swow_iopoll_stream_handle_resolve_fd(stream_handle);
            if (UNEXPECTED(stream_handle->fd == CAT_OS_INVALID_FD)) {
                swow_iopoll_throw(swow_iopoll_invalid_handle_ce, "Invalid handle for polling");
                RETURN_THROWS();
            }
            if (UNEXPECTED(swow_iopoll_context_find(context, stream_handle->fd) != NULL)) {
                swow_iopoll_throw(swow_iopoll_handle_already_watched_ce, "Handle already added");
                RETURN_THROWS();
            }
        }
    }

    requests = swow_iopoll_mask_to_requests(mask);
    if (UNEXPECTED(requests == 0)) {
        /* nothing to wait for, so the descriptor would never be reported */
        swow_iopoll_throw(swow_iopoll_failed_handle_add_ce, "The events contain no readable or writable request");
        RETURN_THROWS();
    }

    object_init_ex(&watcher_zv, swow_iopoll_watcher_ce);
    watcher = swow_iopoll_watcher_from_zv(&watcher_zv);
    ZVAL_COPY(&watcher->handle, handle);
    watcher->context = context;
    if (data != NULL) {
        ZVAL_COPY(&watcher->data, data);
    }
    watcher->watched = zend_array_dup(events);
    watcher->watched_mask = mask;
    watcher->fd = stream_handle->fd;
    watcher->active = true;

    Z_ADDREF(watcher_zv);
    zend_hash_index_update(context->watchers, (zend_ulong) watcher->fd, &watcher_zv);
    swow_iopoll_context_changed(context);

    RETURN_ZVAL(&watcher_zv, 0, 1);
}

static PHP_METHOD(Io_Poll_Context, wait)
{
    zval *timeout = NULL;
    zend_long max_events = 0;
    bool max_events_is_null = true;
    cat_timeout_t timeout_ms;
    swow_iopoll_context_t *context;
    cat_queue_node_t *waiter;
    cat_pollfd_t *fds = NULL;
    swow_iopoll_watcher_t **watchers = NULL;
    cat_nfds_t nfds = 0;
    zval *zv;
    int ret;
    /* the error of the wait itself, read before another coroutine can run */
    cat_errno_t wait_error = 0;

    ZEND_PARSE_PARAMETERS_START(0, 2)
        Z_PARAM_OPTIONAL
        Z_PARAM_OBJECT_OR_NULL(timeout)
        Z_PARAM_LONG_OR_NULL(max_events, max_events_is_null)
    ZEND_PARSE_PARAMETERS_END();

    if (timeout != NULL && Z_TYPE_P(timeout) == IS_OBJECT &&
        UNEXPECTED(!swow_iopoll_is_duration(Z_OBJCE_P(timeout)))) {
        zend_argument_type_error(1, "must be of type ?Time\\Duration");
        RETURN_THROWS();
    }
    if (!max_events_is_null && UNEXPECTED(max_events <= 0)) {
        zend_argument_value_error(2, "must be greater than 0");
        RETURN_THROWS();
    }
    if (!max_events_is_null && UNEXPECTED(max_events > INT_MAX)) {
        zend_argument_value_error(2, "must be less than or equal to %d", INT_MAX);
        RETURN_THROWS();
    }

    {
        bool timeout_ok;
        timeout_ms = swow_iopoll_timeout_from_zval(timeout, &timeout_ok);
        if (UNEXPECTED(!timeout_ok)) {
            zend_argument_value_error(1, "must not be negative");
            RETURN_THROWS();
        }
    }
    context = swow_iopoll_context_from_zv(ZEND_THIS);
    waiter = &CAT_COROUTINE_G(current)->waiter.node;

    /* one wait() at a time, the rest queue up in call order */
    CAT_TIME_WAIT_START() {
        while (context->waiting) {
            cat_bool_t wait_ret;

            /* the owner re-entering its own wait would queue behind itself */
            if (UNEXPECTED(context->owner == CAT_COROUTINE_G(current))) {
                swow_iopoll_throw(swow_iopoll_failed_wait_ce, "The context is already waiting in this coroutine");
                RETURN_THROWS();
            }
            cat_queue_push_back(&context->waiters, waiter);
            wait_ret = cat_time_wait_ex(timeout_ms, CAT_TIME_FLAG_INTERRUPTIBLE);
            cat_queue_remove(waiter);

            /* a killed or thrown coroutine resumes here with an exception
             * already pending; waiting again would never end */
            if (UNEXPECTED(EG(exception) != NULL)) {
                return;
            }
            if (UNEXPECTED(!wait_ret)) {
                if (cat_get_last_error_code() == CAT_EINTR) {
                    /* the queued wait ended early, and the caller reports the
                     * interrupt the way the core does */
                    zend_throw_exception_ex(swow_iopoll_failed_wait_ce,
                        SWOW_IOPOLL_ERROR_INTERRUPTED, "Poll wait failed");
                    RETURN_THROWS();
                }
                /* the timeout counts from the call, so a queued waiter can
                 * expire before it ever owns the context */
                array_init(return_value);
                return;
            }
        }
        context->waiting = true;
        context->owner = CAT_COROUTINE_G(current);
    } CAT_TIME_WAIT_END(timeout_ms);

    array_init(return_value);

    /* another coroutine may add or remove a watcher while this wait is
     * suspended, which wakes the owner and brings the loop back here. timeout_ms
     * already excludes the queue time, so the re-polls share what is left */
    {
        cat_msec_t poll_started = cat_time_msec_cached();
        cat_timeout_t poll_budget = timeout_ms;

        for (;;) {
            cat_timeout_t wait_ms = poll_budget;

            if (poll_budget != CAT_TIMEOUT_FOREVER) {
                /* the budget is not CAT_TIMEOUT_FOREVER here, so it is a
                 * non-negative millisecond count */
                cat_msec_t budget = (cat_msec_t) poll_budget;
                cat_msec_t elapsed = cat_time_msec_cached() - poll_started;

                wait_ms = elapsed >= budget ? 0 : (cat_timeout_t) (budget - elapsed);
            }
            if (zend_hash_num_elements(context->watchers) > 0) {
                swow_iopoll_context_retire_closed(context);
                if (UNEXPECTED(EG(exception) != NULL)) {
                    swow_iopoll_context_release(context);
                    RETURN_THROWS();
                }
            }
            context->changed = false;

        /* collect the descriptors to poll */
        if (zend_hash_num_elements(context->watchers) > 0) {
            nfds = (cat_nfds_t) zend_hash_num_elements(context->watchers);
            fds = (cat_pollfd_t *) safe_emalloc(nfds, sizeof(*fds), 0);
            watchers = (swow_iopoll_watcher_t **) safe_emalloc(nfds, sizeof(*watchers), 0);

            nfds = 0;
            ZEND_HASH_FOREACH_VAL(context->watchers, zv) {
                swow_iopoll_watcher_t *watcher = swow_iopoll_watcher_from_zv(zv);
                if (watcher->disarmed) {
                    /* a fired one shot waits for a modify to arm it again */
                    continue;
                }
                /* a closed stream must not keep polling a descriptor number that
                 * another stream may have taken over */
                if (!swow_iopoll_watcher_is_live(watcher)) {
                    continue;
                }
                fds[nfds].fd = (cat_os_socket_t) watcher->fd;
                fds[nfds].events = (cat_pollfd_events_t) swow_iopoll_mask_to_requests(watcher->watched_mask);
                fds[nfds].revents = 0;
                /* hold the watchers: another coroutine may remove one while this
                 * wait is suspended, which drops the only other reference */
                GC_ADDREF(&watcher->std);
                watchers[nfds] = watcher;
                nfds++;
            } ZEND_HASH_FOREACH_END();
        }

        if (nfds > 0) {
            /* libuv turns O_NONBLOCK on while it polls; the registry restores the mode */
            for (cat_nfds_t i = 0; i < nfds; i++) {
                swow_stream_fd_poll_begin((php_socket_t) fds[i].fd);
            }
            ret = cat_poll(fds, nfds, wait_ms);
            for (cat_nfds_t i = 0; i < nfds; i++) {
                swow_stream_fd_poll_end((php_socket_t) fds[i].fd);
            }
        } else {
            /* nothing is watched, so only the timeout applies */
            cat_ret_t delay_ret = cat_time_delay_ex(wait_ms, CAT_TIME_FLAG_INTERRUPTIBLE);
            ret = delay_ret == CAT_RET_ERROR ? -1 : 0;
        }
        /* the error has to be read here: releasing the context below resumes the
         * next waiter, which may set an error of its own */
        wait_error = ret < 0 ? cat_get_last_error_code() : 0;

        /* A signal ends the wait, so drop the round instead of polling again:
         * the notification byte was drained and would not come a second time */
        if (wait_error == CAT_EINTR) {
            break;
        }

        /* the wait was resumed because the watched set changed, not because of
         * readiness, so drop this round and poll the new set */
        if (context->changed) {
            if (fds != NULL) {
                cat_nfds_t i;
                for (i = 0; i < nfds; i++) {
                    OBJ_RELEASE(&watchers[i]->std);
                }
                efree(fds);
                efree(watchers);
                fds = NULL;
                watchers = NULL;
                nfds = 0;
            }
            continue;
        }
        break;
        }
    }

    if (UNEXPECTED(ret < 0)) {
        if (fds != NULL) {
            cat_nfds_t i;
            for (i = 0; i < nfds; i++) {
                OBJ_RELEASE(&watchers[i]->std);
            }
            efree(fds);
            efree(watchers);
        }
        swow_iopoll_context_release(context);
        if (wait_error == CAT_EINTR) {
            /* the core reports an interrupted wait with this code and message */
            zend_throw_exception_ex(swow_iopoll_failed_wait_ce,
                SWOW_IOPOLL_ERROR_INTERRUPTED, "Poll wait failed");
            RETURN_THROWS();
        }
        swow_iopoll_throw(swow_iopoll_failed_wait_ce, "Poll wait failed");
        RETURN_THROWS();
    }

    if (ret > 0) {
        cat_nfds_t i;
        zend_long added = 0;
        for (i = 0; i < nfds; i++) {
            swow_iopoll_watcher_t *watcher;
            uint32_t triggered;
            zval watcher_zv;

            if (fds[i].revents == 0) {
                continue;
            }
            if (max_events_is_null == false && added >= (zend_long) max_events) {
                break;
            }
            watcher = watchers[i];
            if (watcher == NULL || !watcher->active) {
                continue;
            }

            triggered = swow_iopoll_mask_from_revents(fds[i].revents) & watcher->watched_mask;
            /* a hangup or an error is reported even when the direction was not
             * requested, which is what the loop callbacks expect; ReadHangUp
             * stays in the watched mask above because a caller has to ask for
             * it, as in the core */
            triggered |= swow_iopoll_mask_from_revents(fds[i].revents) & ((1u << 2) | (1u << 3));
            watcher->triggered_mask = triggered;

            ZVAL_OBJ(&watcher_zv, &watcher->std);
            Z_ADDREF(watcher_zv);
            add_next_index_zval(return_value, &watcher_zv);
            added++;

            if (watcher->watched_mask & (1u << 5)) {
                /* the core disarms a fired one shot but keeps it registered, so
                 * a modify can arm it again */
                watcher->disarmed = true;
            }
        }
    }

    if (fds != NULL) {
        cat_nfds_t i;
        /* drop the references taken before the poll */
        for (i = 0; i < nfds; i++) {
            OBJ_RELEASE(&watchers[i]->std);
        }
        efree(fds);
        efree(watchers);
    }

    swow_iopoll_context_release(context);
}

static PHP_METHOD(Io_Poll_Context, getBackend)
{
    swow_iopoll_context_t *context;
    int case_id;

    ZEND_PARSE_PARAMETERS_NONE();

    context = swow_iopoll_context_from_zv(ZEND_THIS);
    /* Auto reports what the platform resolves to, a named backend reports
     * itself */
    case_id = context->backend_case_id == SWOW_IOPOLL_BACKEND_AUTO
        ? swow_iopoll_backend_resolved_type()
        : context->backend_case_id;
    RETURN_OBJ_COPY(zend_enum_get_case_cstr(swow_iopoll_backend_ce,
        swow_iopoll_backend_names[case_id]));
}

/* Io\Poll\Watcher */

static PHP_METHOD(Io_Poll_Watcher, __construct)
{
    ZEND_PARSE_PARAMETERS_NONE();

    zend_throw_error(NULL, "Cannot directly construct Watcher, use Context::add");
    RETURN_THROWS();
}

static PHP_METHOD(Io_Poll_Watcher, getHandle)
{
    swow_iopoll_watcher_t *watcher;

    ZEND_PARSE_PARAMETERS_NONE();

    watcher = swow_iopoll_watcher_from_zv(ZEND_THIS);
    if (UNEXPECTED(Z_TYPE(watcher->handle) != IS_OBJECT)) {
        zend_throw_error(NULL, "Object of class %s has not been initialized", ZSTR_VAL(Z_OBJCE_P(ZEND_THIS)->name));
        RETURN_THROWS();
    }
    RETURN_ZVAL(&watcher->handle, 1, 0);
}

static PHP_METHOD(Io_Poll_Watcher, getWatchedEvents)
{
    swow_iopoll_watcher_t *watcher;

    ZEND_PARSE_PARAMETERS_NONE();

    watcher = swow_iopoll_watcher_from_zv(ZEND_THIS);
    if (watcher->watched == NULL) {
        RETURN_EMPTY_ARRAY();
    }
    RETURN_ARR(zend_array_dup(watcher->watched));
}

static PHP_METHOD(Io_Poll_Watcher, getTriggeredEvents)
{
    swow_iopoll_watcher_t *watcher;

    ZEND_PARSE_PARAMETERS_NONE();

    watcher = swow_iopoll_watcher_from_zv(ZEND_THIS);
    array_init(return_value);
    swow_iopoll_mask_to_events(watcher->triggered_mask, return_value);
}

static PHP_METHOD(Io_Poll_Watcher, getData)
{
    swow_iopoll_watcher_t *watcher;

    ZEND_PARSE_PARAMETERS_NONE();

    watcher = swow_iopoll_watcher_from_zv(ZEND_THIS);
    RETURN_ZVAL(&watcher->data, 1, 0);
}

static PHP_METHOD(Io_Poll_Watcher, hasTriggered)
{
    zval *event;
    swow_iopoll_watcher_t *watcher;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_OBJECT(event)
    ZEND_PARSE_PARAMETERS_END();

    if (UNEXPECTED(!instanceof_function(Z_OBJCE_P(event), swow_iopoll_event_ce))) {
        zend_argument_type_error(1, "must be of type Io\\Poll\\Event");
        RETURN_THROWS();
    }

    watcher = swow_iopoll_watcher_from_zv(ZEND_THIS);
    RETURN_BOOL((watcher->triggered_mask & swow_iopoll_event_to_mask(Z_OBJ_P(event))) != 0);
}

static PHP_METHOD(Io_Poll_Watcher, isActive)
{
    swow_iopoll_watcher_t *watcher;

    ZEND_PARSE_PARAMETERS_NONE();

    watcher = swow_iopoll_watcher_from_zv(ZEND_THIS);
    swow_iopoll_watcher_sync_live(watcher);
    RETURN_BOOL(watcher->active);
}

static PHP_METHOD(Io_Poll_Watcher, modify)
{
    HashTable *events_ht;
    zval *data = NULL;
    bool ok;
    uint32_t mask;
    swow_iopoll_watcher_t *watcher;

    ZEND_PARSE_PARAMETERS_START(1, 2)
        Z_PARAM_ARRAY_HT(events_ht)
        Z_PARAM_OPTIONAL
        Z_PARAM_ZVAL(data)
    ZEND_PARSE_PARAMETERS_END();

    watcher = swow_iopoll_watcher_from_zv(ZEND_THIS);

    mask = swow_iopoll_parse_events(events_ht, &ok);
    if (UNEXPECTED(!ok)) {
        zend_argument_type_error(1, "must only contain Io\\Poll\\Event cases");
        RETURN_THROWS();
    }
    if (UNEXPECTED(mask & (1u << 6))) {
        swow_iopoll_throw(swow_iopoll_failed_watcher_modify_ce, "The backend does not support edge triggering");
        RETURN_THROWS();
    }
    swow_iopoll_watcher_sync_live(watcher);
    if (UNEXPECTED(!watcher->active || watcher->context == NULL)) {
        swow_iopoll_throw(swow_iopoll_inactive_watcher_ce, "Cannot modify inactive watcher");
        RETURN_THROWS();
    }

    if (watcher->watched != NULL) {
        zend_array_destroy(watcher->watched);
    }
    watcher->watched = zend_array_dup(events_ht);
    watcher->watched_mask = mask;
    watcher->triggered_mask = 0;
    /* a modify arms a disarmed one shot again */
    watcher->disarmed = false;
    swow_iopoll_context_changed(watcher->context);

    if (data != NULL) {
        zval old_data;
        ZVAL_COPY_VALUE(&old_data, &watcher->data);
        ZVAL_COPY(&watcher->data, data);
        zval_ptr_dtor(&old_data);
    }
}

static PHP_METHOD(Io_Poll_Watcher, modifyEvents)
{
    HashTable *events_ht;
    bool ok;
    uint32_t mask;
    swow_iopoll_watcher_t *watcher;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_ARRAY_HT(events_ht)
    ZEND_PARSE_PARAMETERS_END();

    watcher = swow_iopoll_watcher_from_zv(ZEND_THIS);

    mask = swow_iopoll_parse_events(events_ht, &ok);
    if (UNEXPECTED(!ok)) {
        zend_argument_type_error(1, "must only contain Io\\Poll\\Event cases");
        RETURN_THROWS();
    }
    if (UNEXPECTED(mask & (1u << 6))) {
        swow_iopoll_throw(swow_iopoll_failed_watcher_modify_ce, "The backend does not support edge triggering");
        RETURN_THROWS();
    }
    swow_iopoll_watcher_sync_live(watcher);
    if (UNEXPECTED(!watcher->active || watcher->context == NULL)) {
        swow_iopoll_throw(swow_iopoll_inactive_watcher_ce, "Cannot modify inactive watcher");
        RETURN_THROWS();
    }

    if (watcher->watched != NULL) {
        zend_array_destroy(watcher->watched);
    }
    watcher->watched = zend_array_dup(events_ht);
    watcher->watched_mask = mask;
    watcher->triggered_mask = 0;
    /* a modify arms a disarmed one shot again */
    watcher->disarmed = false;
    swow_iopoll_context_changed(watcher->context);
}

static PHP_METHOD(Io_Poll_Watcher, modifyData)
{
    zval *data;
    swow_iopoll_watcher_t *watcher;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_ZVAL(data)
    ZEND_PARSE_PARAMETERS_END();

    watcher = swow_iopoll_watcher_from_zv(ZEND_THIS);
    swow_iopoll_watcher_sync_live(watcher);
    if (UNEXPECTED(!watcher->active)) {
        swow_iopoll_throw(swow_iopoll_inactive_watcher_ce, "Cannot modify inactive watcher");
        RETURN_THROWS();
    }

    {
        zval old_data;
        ZVAL_COPY_VALUE(&old_data, &watcher->data);
        ZVAL_COPY(&watcher->data, data);
        zval_ptr_dtor(&old_data);
    }
}

static PHP_METHOD(Io_Poll_Watcher, remove)
{
    swow_iopoll_watcher_t *watcher;
    swow_iopoll_context_t *context;

    ZEND_PARSE_PARAMETERS_NONE();

    watcher = swow_iopoll_watcher_from_zv(ZEND_THIS);
    swow_iopoll_watcher_sync_live(watcher);
    if (UNEXPECTED(!watcher->active || watcher->context == NULL)) {
        if (watcher->closed) {
            return;
        }
        swow_iopoll_throw(swow_iopoll_inactive_watcher_ce, "Cannot remove inactive watcher");
        RETURN_THROWS();
    }
    context = watcher->context;

    GC_ADDREF(&context->std);
    swow_iopoll_context_retire(context, watcher);
    swow_iopoll_context_changed(context);
    OBJ_RELEASE(&context->std);
}

/* StreamPollHandle */

/* a closed resource keeps the IS_RESOURCE type, its resource type becomes -1 */

/* Resolve the descriptor of the stream on demand: the core keeps only the
 * resource in the handle and asks for the descriptor when it is added, so a
 * stream that can not be polled still builds a handle and fails on add(). */
static zend_always_inline php_socket_t swow_iopoll_stream_handle_resolve_fd(swow_iopoll_stream_handle_t *handle)
{
    php_stream *stream_ptr;
    php_socket_t fd;

    if (UNEXPECTED(!swow_iopoll_stream_is_live(&handle->stream))) {
        return CAT_OS_INVALID_FD;
    }
    stream_ptr = (php_stream *) zend_fetch_resource2_ex(
        &handle->stream, NULL, php_file_le_stream(), php_file_le_pstream());
    if (UNEXPECTED(stream_ptr == NULL)) {
        return CAT_OS_INVALID_FD;
    }

#ifdef PHP_STREAM_AS_FD_FOR_POLL
    {
        const int cast_as = PHP_STREAM_AS_FD_FOR_POLL;
#else
    /* before PHP 8.6 there is no poll specific cast; the select cast yields the
     * same descriptor for a pollable stream */
    {
        const int cast_as = PHP_STREAM_AS_FD_FOR_SELECT;
#endif
        if (php_stream_cast(stream_ptr, cast_as | PHP_STREAM_CAST_INTERNAL,
                (void *) &fd, 1) != SUCCESS || fd == CAT_OS_INVALID_FD) {
            return CAT_OS_INVALID_FD;
        }
    }

    return fd;
}

static PHP_METHOD(StreamPollHandle, __construct)
{
    zval *stream;
    php_stream *stream_ptr;
    swow_iopoll_stream_handle_t *handle;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_RESOURCE(stream)
    ZEND_PARSE_PARAMETERS_END();

    stream_ptr = (php_stream *) zend_fetch_resource2_ex(
        stream, NULL, php_file_le_stream(), php_file_le_pstream());
    if (UNEXPECTED(stream_ptr == NULL)) {
        /* a closed resource fails the fetch without raising by itself */
        zend_argument_type_error(1, "must be an open stream resource");
        RETURN_THROWS();
    }

    handle = swow_iopoll_stream_handle_from_zv(ZEND_THIS);
    if (UNEXPECTED(Z_TYPE(handle->stream) != IS_UNDEF)) {
        zend_throw_error(NULL, "StreamPollHandle object is already constructed");
        RETURN_THROWS();
    }

    ZVAL_COPY(&handle->stream, stream);
    handle->fd = CAT_OS_INVALID_FD;
}

static PHP_METHOD(StreamPollHandle, getStream)
{
    swow_iopoll_stream_handle_t *handle;

    ZEND_PARSE_PARAMETERS_NONE();

    handle = swow_iopoll_stream_handle_from_zv(ZEND_THIS);
    if (UNEXPECTED(Z_ISUNDEF(handle->stream))) {
        zend_throw_error(NULL, "StreamPollHandle object is not initialized");
        RETURN_THROWS();
    }
    RETURN_ZVAL(&handle->stream, 1, 0);
}

static PHP_METHOD(StreamPollHandle, isValid)
{
    swow_iopoll_stream_handle_t *handle;

    ZEND_PARSE_PARAMETERS_NONE();

    handle = swow_iopoll_stream_handle_from_zv(ZEND_THIS);
    /* the handle is valid while its stream is open, which is what the core
     * asks the stream on every call */
    RETURN_BOOL(swow_iopoll_stream_is_live(&handle->stream));
}


/* Io\Poll\Backend methods */

static zend_always_inline int swow_iopoll_backend_case_id_of(zend_object *obj)
{
    return swow_iopoll_case_index_of(obj, swow_iopoll_backend_names, SWOW_IOPOLL_BACKEND_COUNT);
}

static int swow_iopoll_backend_resolved_type(void)
{
    /* the case that names the mechanism the loop polls with on this platform */
#if defined(CAT_OS_WIN)
    /* the loop polls with select() here, which the core names WSAPoll */
    return SWOW_IOPOLL_BACKEND_WSAPOLL;
#elif defined(CAT_OS_DARWIN) || defined(CAT_OS_BSD)
    return SWOW_IOPOLL_BACKEND_KQUEUE;
#elif defined(CAT_OS_SOLARIS)
    return SWOW_IOPOLL_BACKEND_EVENTPORTS;
#elif defined(CAT_OS_LINUX) || defined(__MVS__) /* TODO: use CAT_OS_ZOS */
    return SWOW_IOPOLL_BACKEND_EPOLL;
#elif defined(_AIX) /* TODO: use CAT_OS_AIX */
    return SWOW_IOPOLL_BACKEND_POLLSET;
#else
    /* the portable poll() the loop uses on Haiku, QNX, Hurd and IBM i */
    return SWOW_IOPOLL_BACKEND_POLL;
#endif
}

/* Auto picks what the platform offers, Poll is always available as the portable
 * fallback, and the rest only when libuv uses that mechanism here */
static zend_always_inline bool swow_iopoll_backend_is_available(int case_id)
{
    return case_id == SWOW_IOPOLL_BACKEND_AUTO ||
        case_id == SWOW_IOPOLL_BACKEND_POLL ||
        case_id == swow_iopoll_backend_resolved_type();
}

static PHP_METHOD(Io_Poll_Backend, getAvailableBackends)
{
    zval case_zv;
    int i;

    ZEND_PARSE_PARAMETERS_NONE();

    array_init(return_value);
    for (i = 0; i < SWOW_IOPOLL_BACKEND_COUNT; i++) {
        zend_object *case_obj;

        if (!swow_iopoll_backend_is_available(i)) {
            continue;
        }
        case_obj = zend_enum_get_case_cstr(swow_iopoll_backend_ce, swow_iopoll_backend_names[i]);
        if (UNEXPECTED(case_obj == NULL)) {
            continue;
        }
        /* the case lookup returns a borrowed object, so every element of the
         * result needs its own reference */
        ZVAL_OBJ_COPY(&case_zv, case_obj);
        add_next_index_zval(return_value, &case_zv);
    }
}

static PHP_METHOD(Io_Poll_Backend, isAvailable)
{
    int case_id;

    ZEND_PARSE_PARAMETERS_NONE();

    /* the index follows the registration order */
    case_id = swow_iopoll_backend_case_id_of(Z_OBJ_P(ZEND_THIS));
    RETURN_BOOL(swow_iopoll_backend_is_available(case_id));
}

static PHP_METHOD(Io_Poll_Backend, supportsEdgeTriggering)
{
    ZEND_PARSE_PARAMETERS_NONE();

    /* libuv reports level triggered readiness only */
    RETURN_FALSE;
}

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Io_Poll_Backend_getAvailableBackends, 0, 0, IS_ARRAY, 0)
ZEND_END_ARG_INFO()

#define arginfo_class_Io_Poll_Backend_getAvailableBackends_unused arginfo_class_Io_Poll_Watcher_isActive

/* registration */

static zend_class_entry *swow_iopoll_duration_ce = NULL;

static bool swow_iopoll_is_duration(zend_class_entry *ce)
{
    return swow_iopoll_duration_ce != NULL && instanceof_function(ce, swow_iopoll_duration_ce);
}

static const zend_function_entry swow_iopoll_backend_methods[] = {
    PHP_ME(Io_Poll_Backend, getAvailableBackends, arginfo_class_Io_Poll_Backend_getAvailableBackends, ZEND_ACC_PUBLIC | ZEND_ACC_STATIC)
    PHP_ME(Io_Poll_Backend, isAvailable, arginfo_class_Io_Poll_Backend_getAvailableBackends_unused, ZEND_ACC_PUBLIC)
    PHP_ME(Io_Poll_Backend, supportsEdgeTriggering, arginfo_class_Io_Poll_Backend_getAvailableBackends_unused, ZEND_ACC_PUBLIC)
    PHP_FE_END
};

static const zend_function_entry swow_iopoll_context_methods[] = {
    PHP_ME(Io_Poll_Context, __construct, arginfo_class_Io_Poll_Context___construct, ZEND_ACC_PUBLIC)
    PHP_ME(Io_Poll_Context, add, arginfo_class_Io_Poll_Context_add, ZEND_ACC_PUBLIC)
    PHP_ME(Io_Poll_Context, wait, arginfo_class_Io_Poll_Context_wait, ZEND_ACC_PUBLIC)
    PHP_ME(Io_Poll_Context, getBackend, arginfo_class_Io_Poll_Context_getBackend, ZEND_ACC_PUBLIC)
    PHP_FE_END
};

static const zend_function_entry swow_iopoll_watcher_methods[] = {
    PHP_ME(Io_Poll_Watcher, __construct, arginfo_class_Io_Poll_Watcher___construct, ZEND_ACC_PRIVATE | ZEND_ACC_FINAL)
    PHP_ME(Io_Poll_Watcher, getHandle, arginfo_class_Io_Poll_Watcher_getHandle, ZEND_ACC_PUBLIC)
    PHP_ME(Io_Poll_Watcher, getWatchedEvents, arginfo_class_Io_Poll_Watcher_getWatchedEvents, ZEND_ACC_PUBLIC)
    PHP_ME(Io_Poll_Watcher, getTriggeredEvents, arginfo_class_Io_Poll_Watcher_getTriggeredEvents, ZEND_ACC_PUBLIC)
    PHP_ME(Io_Poll_Watcher, getData, arginfo_class_Io_Poll_Watcher_getData, ZEND_ACC_PUBLIC)
    PHP_ME(Io_Poll_Watcher, hasTriggered, arginfo_class_Io_Poll_Watcher_hasTriggered, ZEND_ACC_PUBLIC)
    PHP_ME(Io_Poll_Watcher, isActive, arginfo_class_Io_Poll_Watcher_isActive, ZEND_ACC_PUBLIC)
    PHP_ME(Io_Poll_Watcher, modify, arginfo_class_Io_Poll_Watcher_modify, ZEND_ACC_PUBLIC)
    PHP_ME(Io_Poll_Watcher, modifyEvents, arginfo_class_Io_Poll_Watcher_modifyEvents, ZEND_ACC_PUBLIC)
    PHP_ME(Io_Poll_Watcher, modifyData, arginfo_class_Io_Poll_Watcher_modifyData, ZEND_ACC_PUBLIC)
    PHP_ME(Io_Poll_Watcher, remove, arginfo_class_Io_Poll_Watcher_remove, ZEND_ACC_PUBLIC)
    PHP_FE_END
};

static const zend_function_entry swow_iopoll_stream_handle_methods[] = {
    PHP_ME(StreamPollHandle, __construct, arginfo_class_StreamPollHandle___construct, ZEND_ACC_PUBLIC)
    PHP_ME(StreamPollHandle, getStream, arginfo_class_StreamPollHandle_getStream, ZEND_ACC_PUBLIC)
    PHP_ME(StreamPollHandle, isValid, arginfo_class_StreamPollHandle_isValid, ZEND_ACC_PUBLIC)
    PHP_FE_END
};

/* the class entries that the core registers for Io\Poll */
static const char *swow_iopoll_owned_classes[] = {
    "io\\poll\\context",
    "io\\poll\\watcher",
    "io\\poll\\handle",
    "io\\poll\\event",
    "io\\poll\\backend",
    "streampollhandle",
    "io\\ioexception",
    "io\\poll\\pollexception",
    "io\\poll\\failedpolloperationexception",
    "io\\poll\\failedcontextinitializationexception",
    "io\\poll\\failedhandleaddexception",
    "io\\poll\\failedwatchermodificationexception",
    "io\\poll\\failedpollwaitexception",
    "io\\poll\\backendunavailableexception",
    "io\\poll\\inactivewatcherexception",
    "io\\poll\\handlealreadywatchedException",
    "io\\poll\\invalidhandleexception",
};

/* register a class, removing the core entry of the same name first */
static zend_class_entry *swow_iopoll_register_class(
    const char *name, zend_class_entry *parent, const zend_function_entry *methods,
    zend_object_handlers *handlers, size_t offset,
    zend_object *(*create_object)(zend_class_entry *), void (*free_object)(zend_object *))
{
    zend_class_entry *ce, _ce;
    zend_string *ucname = zend_string_init(name, strlen(name), 0);
    zend_string *lowercased = zend_string_tolower(ucname);

    if (zend_hash_exists(CG(class_table), lowercased)) {
        zend_hash_del(CG(class_table), lowercased);
    }
    zend_string_release(lowercased);
    zend_string_release(ucname);

    INIT_CLASS_ENTRY_EX(_ce, name, strlen(name), methods);
    ce = zend_register_internal_class_ex(&_ce, parent);
    if (create_object != NULL) {
        ce->create_object = create_object;
    }
    if (handlers != NULL) {
        memcpy(handlers, zend_get_std_object_handlers(), sizeof(zend_object_handlers));
        handlers->offset = (int) offset;
        handlers->free_obj = free_object;
        handlers->clone_obj = NULL;
        /* a class entry carries its own handler table from PHP 8.3 on; before
         * that the table is installed on each object in create_object */
#if PHP_VERSION_ID >= 80300
        ce->default_object_handlers = handlers;
#endif
    }
    return ce;
}

zend_result swow_iopoll_module_init(INIT_FUNC_ARGS)
{
    zend_class_entry *exception_ce = zend_ce_exception;
    size_t i;

    if (!SWOW_G(ini.async_iopoll)) {
        return SUCCESS;
    }

    /* drop the core entries, the classes below replace them */
    for (i = 0; i < sizeof(swow_iopoll_owned_classes) / sizeof(swow_iopoll_owned_classes[0]); i++) {
        zend_string *lowercased = zend_string_init(
            swow_iopoll_owned_classes[i], strlen(swow_iopoll_owned_classes[i]), 0);
        if (zend_hash_exists(CG(class_table), lowercased)) {
            zend_hash_del(CG(class_table), lowercased);
        }
        zend_string_release(lowercased);
    }

    swow_iopoll_io_exception_ce = swow_iopoll_register_class(
        "Io\\IoException", exception_ce, NULL, NULL, 0, NULL, NULL);
    exception_ce = swow_iopoll_io_exception_ce;

    swow_iopoll_poll_exception_ce = swow_iopoll_register_class(
        "Io\\Poll\\PollException", exception_ce, NULL, NULL, 0, NULL, NULL);
    swow_iopoll_failed_operation_ce = swow_iopoll_register_class(
        "Io\\Poll\\FailedPollOperationException", swow_iopoll_poll_exception_ce,
        NULL, NULL, 0, NULL, NULL);
    swow_iopoll_failed_context_init_ce = swow_iopoll_register_class(
        "Io\\Poll\\FailedContextInitializationException", swow_iopoll_failed_operation_ce,
        NULL, NULL, 0, NULL, NULL);
    swow_iopoll_failed_handle_add_ce = swow_iopoll_register_class(
        "Io\\Poll\\FailedHandleAddException", swow_iopoll_failed_operation_ce,
        NULL, NULL, 0, NULL, NULL);
    swow_iopoll_failed_watcher_modify_ce = swow_iopoll_register_class(
        "Io\\Poll\\FailedWatcherModificationException", swow_iopoll_failed_operation_ce,
        NULL, NULL, 0, NULL, NULL);
    swow_iopoll_failed_wait_ce = swow_iopoll_register_class(
        "Io\\Poll\\FailedPollWaitException", swow_iopoll_failed_operation_ce,
        NULL, NULL, 0, NULL, NULL);
    swow_iopoll_backend_unavailable_ce = swow_iopoll_register_class(
        "Io\\Poll\\BackendUnavailableException", swow_iopoll_poll_exception_ce,
        NULL, NULL, 0, NULL, NULL);
    swow_iopoll_inactive_watcher_ce = swow_iopoll_register_class(
        "Io\\Poll\\InactiveWatcherException", swow_iopoll_poll_exception_ce,
        NULL, NULL, 0, NULL, NULL);
    swow_iopoll_handle_already_watched_ce = swow_iopoll_register_class(
        "Io\\Poll\\HandleAlreadyWatchedException", swow_iopoll_poll_exception_ce,
        NULL, NULL, 0, NULL, NULL);
    swow_iopoll_invalid_handle_ce = swow_iopoll_register_class(
        "Io\\Poll\\InvalidHandleException", swow_iopoll_poll_exception_ce,
        NULL, NULL, 0, NULL, NULL);

    /* the error codes that the failed operation exceptions expose */
#define SWOW_IOPOLL_ERROR_CONSTANT(name, value) \
    zend_declare_class_constant_long(swow_iopoll_failed_operation_ce, ZEND_STRL(name), value);
    SWOW_IOPOLL_ERROR_CONSTANT("ERROR_NONE", 0)
    SWOW_IOPOLL_ERROR_CONSTANT("ERROR_SYSTEM", 1)
    SWOW_IOPOLL_ERROR_CONSTANT("ERROR_NOMEM", 2)
    SWOW_IOPOLL_ERROR_CONSTANT("ERROR_INVALID", 3)
    SWOW_IOPOLL_ERROR_CONSTANT("ERROR_EXISTS", 4)
    SWOW_IOPOLL_ERROR_CONSTANT("ERROR_NOTFOUND", 5)
    SWOW_IOPOLL_ERROR_CONSTANT("ERROR_TIMEOUT", 6)
    SWOW_IOPOLL_ERROR_CONSTANT("ERROR_INTERRUPTED", 7)
    SWOW_IOPOLL_ERROR_CONSTANT("ERROR_PERMISSION", 8)
    SWOW_IOPOLL_ERROR_CONSTANT("ERROR_TOOBIG", 9)
    SWOW_IOPOLL_ERROR_CONSTANT("ERROR_AGAIN", 10)
    SWOW_IOPOLL_ERROR_CONSTANT("ERROR_NOSUPPORT", 11)
#undef SWOW_IOPOLL_ERROR_CONSTANT

    /* Io\Poll\Backend, a pure enum: the cases carry no backing value */
    swow_iopoll_backend_ce = zend_register_internal_enum("Io\\Poll\\Backend", IS_UNDEF, swow_iopoll_backend_methods);
    zend_enum_add_case_cstr(swow_iopoll_backend_ce, "Auto", NULL);
    zend_enum_add_case_cstr(swow_iopoll_backend_ce, "Poll", NULL);
    zend_enum_add_case_cstr(swow_iopoll_backend_ce, "Epoll", NULL);
    zend_enum_add_case_cstr(swow_iopoll_backend_ce, "Kqueue", NULL);
    zend_enum_add_case_cstr(swow_iopoll_backend_ce, "EventPorts", NULL);
    zend_enum_add_case_cstr(swow_iopoll_backend_ce, "WSAPoll", NULL);
    zend_enum_add_case_cstr(swow_iopoll_backend_ce, "Pollset", NULL);

    /* Io\Poll\Event, the case order defines the bit in the internal mask */
    swow_iopoll_event_ce = zend_register_internal_enum("Io\\Poll\\Event", IS_UNDEF, NULL);
#define SWOW_IOPOLL_EVENT_CASE(name, bit) \
    zend_enum_add_case_cstr(swow_iopoll_event_ce, #name, NULL);
    SWOW_IOPOLL_EVENT_MAP(SWOW_IOPOLL_EVENT_CASE)
#undef SWOW_IOPOLL_EVENT_CASE

    /* Io\Poll\Handle is a marker interface for internal classes only */
    {
        zend_class_entry _ce;
        INIT_CLASS_ENTRY(_ce, "Io\\Poll\\Handle", NULL);
        swow_iopoll_handle_ce = zend_register_internal_interface(&_ce);
        swow_iopoll_handle_ce->interface_gets_implemented = swow_iopoll_handle_implement_interface;
    }

    swow_iopoll_stream_handle_ce = swow_iopoll_register_class(
        "StreamPollHandle", NULL, swow_iopoll_stream_handle_methods,
        &swow_iopoll_stream_handle_handlers,
        offsetof(swow_iopoll_stream_handle_t, std),
        swow_iopoll_stream_handle_create_object, swow_iopoll_stream_handle_free_object);
    zend_class_implements(swow_iopoll_stream_handle_ce, 1, swow_iopoll_handle_ce);
    swow_iopoll_stream_handle_ce->ce_flags |= ZEND_ACC_FINAL | ZEND_ACC_NOT_SERIALIZABLE
#ifdef ZEND_ACC_NO_DYNAMIC_PROPERTIES
        | ZEND_ACC_NO_DYNAMIC_PROPERTIES
#endif
    ;

    swow_iopoll_watcher_ce = swow_iopoll_register_class(
        "Io\\Poll\\Watcher", NULL, swow_iopoll_watcher_methods,
        &swow_iopoll_watcher_handlers,
        offsetof(swow_iopoll_watcher_t, std),
        swow_iopoll_watcher_create_object, swow_iopoll_watcher_free_object);
    swow_iopoll_watcher_ce->ce_flags |= ZEND_ACC_FINAL | ZEND_ACC_NOT_SERIALIZABLE
#ifdef ZEND_ACC_NO_DYNAMIC_PROPERTIES
        | ZEND_ACC_NO_DYNAMIC_PROPERTIES
#endif
    ;
    /* the data zval may refer back to the context, so the collector has to see
     * both this object and the context as collectable */
    swow_iopoll_watcher_handlers.get_gc = swow_iopoll_watcher_get_gc;

    swow_iopoll_context_ce = swow_iopoll_register_class(
        "Io\\Poll\\Context", NULL, swow_iopoll_context_methods,
        &swow_iopoll_context_handlers,
        offsetof(swow_iopoll_context_t, std),
        swow_iopoll_context_create_object, swow_iopoll_context_free_object);
    swow_iopoll_context_ce->ce_flags |= ZEND_ACC_FINAL | ZEND_ACC_NOT_SERIALIZABLE
#ifdef ZEND_ACC_NO_DYNAMIC_PROPERTIES
        | ZEND_ACC_NO_DYNAMIC_PROPERTIES
#endif
    ;
    swow_iopoll_context_handlers.get_gc = swow_iopoll_context_get_gc;

    /* Resolve Time\Duration once during MINIT to avoid unsynchronized lazy writes under ZTS */
    swow_iopoll_duration_ce = zend_hash_str_find_ptr(CG(class_table), ZEND_STRL("time\\duration"));

    return SUCCESS;
}

#endif /* PHP_VERSION_ID < 80100 */

