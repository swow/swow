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
#include "swow_mongodb.h"
#include "swow_errno.h"
#include "swow_log.h"
#include "swow_debug.h"
#include "swow_hook.h"
#include "swow_utils.h"
#include "swow_defer.h"
#include "swow_coroutine.h"
#include "swow_channel.h"
#include "swow_sync.h"
#include "swow_event.h"
#include "swow_time.h"
#include "swow_buffer.h"
#include "swow_socket.h"
#include "swow_dns.h"
#include "swow_stream.h"
#include "swow_time_duration.h"
#include "swow_iopoll.h"
#include "swow_signal.h"
#include "swow_watchdog.h"
#include "swow_closure.h"
#include "swow_ipaddress.h"
#include "swow_http.h"
#include "swow_websocket.h"
#include "swow_proc_open.h"
#include "swow_process.h"
#include "swow_sockets.h"
#include "swow_shared_object.h"
#include "swow_modules.h"
#include "swow_spsc_queue.h"

#include "swow_curl.h"
#include "swow_ssl.h"
#include "swow_pgsql.h"

#include "cat_api.h"

#include "SAPI.h"

#include "zend_extensions.h"
#include "zend_smart_str.h"

#include "ext/standard/info.h"

#include "TSRM.h"

/* The VM owns the per-thread globals block. libcat asks this before it reads a
 * block, so the key is set on every thread that took a TSRM block. The main
 * thread keeps its block for the life of the process. */
#ifdef ZTS
static uv_key_t swow_vm_globals_key;
static zend_bool swow_vm_globals_key_ready;

int swow_vm_globals_available(void)
{
    return swow_vm_globals_key_ready && uv_key_get(&swow_vm_globals_key) != NULL;
}

static void swow_vm_globals_set(void)
{
    if (swow_vm_globals_key_ready) {
        uv_key_set(&swow_vm_globals_key, (void *) 1);
    }
}

static void swow_vm_globals_clear(void)
{
    if (swow_vm_globals_key_ready && !tsrm_is_main_thread()) {
        uv_key_set(&swow_vm_globals_key, NULL);
    }
}
#else
# define swow_vm_globals_set()   do { } while (0)
# define swow_vm_globals_clear() do { } while (0)
#endif

#ifdef SWOW_DISABLE_SESSION
# if HAVE_PHP_SESSION && !defined(COMPILE_DL_SESSION)
#  define SWOW_HAVE_SESSION
#  include "ext/session/php_session.h"
# endif
#endif

#if (defined(HAVE_PCRE) || defined(HAVE_BUNDLED_PCRE)) && !defined(COMPILE_DL_PCRE) && \
     defined(__MACH__) && !defined(CAT_DEBUG)
# include "ext/pcre/php_pcre.h"
#endif

#ifdef CAT_HAVE_CURL
# include <curl/curl.h>
#endif

SWOW_API zend_class_entry *swow_ce;
SWOW_API zend_class_entry *swow_extension_ce;

ZEND_DECLARE_MODULE_GLOBALS(swow)

SWOW_API swow_nts_globals_t swow_nts_globals;

typedef zend_result (*swow_init_function_t)(INIT_FUNC_ARGS);
typedef zend_result (*swow_shutdown_function_t)(INIT_FUNC_ARGS);
typedef zend_result (*swow_close_function_t)(void);

/* {{{ PHP_GINIT_FUNCTION */
static PHP_GINIT_FUNCTION(swow)
{
#if defined(COMPILE_DL_SWOW) && defined(ZTS)
    ZEND_TSRMLS_CACHE_UPDATE();
#endif
    memset(swow_globals, 0, sizeof(*swow_globals));

    swow_globals->runtime_state = SWOW_RUNTIME_STATE_NONE;
    swow_globals->ini.enable = true;
    swow_globals->ini.closure_serializer = false;
    swow_globals->ini.async_threads = 0;
    swow_globals->ini.debug_force_interval = 1;
    swow_globals->ini.thread_shutdown_timeout = -1;
    swow_globals->ini.async_file = true;
    swow_globals->ini.async_tty = true;
    swow_globals->ini.async_iopoll = true;

#ifdef CAT_HAVE_CURL
    swow_curl_globals_init(swow_globals);
#endif
}
/* }}} */

/* {{{ PHP_GSHUTDOWN_FUNCTION */
static PHP_GSHUTDOWN_FUNCTION(swow)
{
#ifdef CAT_HAVE_CURL
    swow_curl_globals_shutdown(swow_globals);
#endif
}
/* }}} */

/** @note: some options can not be changed after startup,
 * so we use OnUpdate*_only_when_startup to prevent it. */

static ZEND_INI_MH(swow_OnUpdateLong_only_when_startup)
{
    if (stage != ZEND_INI_STAGE_STARTUP) {
        return FAILURE;
    }
    return OnUpdateLong(entry, new_value, mh_arg1, mh_arg2, mh_arg3, stage);
}

static ZEND_INI_MH(swow_OnUpdateBool_only_when_startup)
{
    if (stage != ZEND_INI_STAGE_STARTUP) {
        return FAILURE;
    }
    return OnUpdateBool(entry, new_value, mh_arg1, mh_arg2, mh_arg3, stage);
}

PHP_INI_BEGIN()
STD_ZEND_INI_BOOLEAN("swow.enable", "On", PHP_INI_ALL, swow_OnUpdateBool_only_when_startup, ini.enable, zend_swow_globals, swow_globals)
STD_ZEND_INI_BOOLEAN("swow.closure_serializer", "Off", PHP_INI_ALL, swow_OnUpdateBool_only_when_startup, ini.closure_serializer, zend_swow_globals, swow_globals)
STD_PHP_INI_ENTRY("swow.async_threads", "0", PHP_INI_ALL, swow_OnUpdateLong_only_when_startup, ini.async_threads, zend_swow_globals, swow_globals)
STD_PHP_INI_ENTRY("swow.debug_force_interval", "1", PHP_INI_SYSTEM, OnUpdateLongGEZero, ini.debug_force_interval, zend_swow_globals, swow_globals)
STD_PHP_INI_ENTRY("swow.thread_shutdown_timeout", "-1", PHP_INI_ALL, OnUpdateLong, ini.thread_shutdown_timeout, zend_swow_globals, swow_globals)
STD_ZEND_INI_BOOLEAN("swow.async_file", "On", PHP_INI_ALL, swow_OnUpdateBool_only_when_startup, ini.async_file, zend_swow_globals, swow_globals)
STD_ZEND_INI_BOOLEAN("swow.async_tty", "On", PHP_INI_ALL, swow_OnUpdateBool_only_when_startup, ini.async_tty, zend_swow_globals, swow_globals)
STD_ZEND_INI_BOOLEAN("swow.async_iopoll", "On", PHP_INI_ALL, swow_OnUpdateBool_only_when_startup, ini.async_iopoll, zend_swow_globals, swow_globals)
STD_ZEND_INI_BOOLEAN("swow.hook_pdo_pgsql", "On", PHP_INI_ALL, swow_OnUpdateBool_only_when_startup, ini.hook_pdo_pgsql, zend_swow_globals, swow_globals)
#ifdef CAT_HAVE_CURL
PHP_INI_ENTRY("curl.cainfo", "", PHP_INI_SYSTEM, NULL)
#endif
PHP_INI_END()

// swow_fs donot have a separate header file, so we need to define it here
// this is implemented in swow_fs.c
zend_result swow_fs_module_init(INIT_FUNC_ARGS);

/* {{{ PHP_MINIT_FUNCTION
 */
PHP_MINIT_FUNCTION(swow)
{
#ifdef CAT_HAVE_CURL
    zend_module_entry *php_curl_module = zend_hash_str_find_ptr(&module_registry, ZEND_STRL("curl"));
    if (php_curl_module != NULL) {
        zend_unregister_ini_entries(php_curl_module->module_number);
    }
#endif
    REGISTER_INI_ENTRIES();

    if (!SWOW_G(ini.enable)) {
        return SUCCESS;
    }
    if (SWOW_G(ini.async_threads) > 0) {
        if (SWOW_G(ini.async_threads) > 1024) {
            SWOW_G(ini.async_threads) = 1024;
        }
        char buffer[sizeof("1024")];
        (void) uv_os_setenv("CAT_TPS", zend_print_ulong_to_buf(buffer + sizeof(buffer) - 1, SWOW_G(ini.async_threads)));
    }

    /* Conflict extensions check */
    if (zend_hash_str_find_ptr(&module_registry, ZEND_STRL("swoole"))) {
        zend_error(E_WARNING, "Swow is incompatible with Swoole "
            "because both of Swow and Swoole provide the similar functionality through different implementations. "
            "Please disable one of Swow or Swoole and re-run.");
        return FAILURE;
    }

    /* Debug extensions check */
    static const char *debug_zend_extension_names[] = { "Xdebug" };
    static const char *debug_php_extension_names[] = { "ddtrace" };
#ifndef SWOW_COROUTINE_MOCK_FIBER_CONTEXT
    smart_str str;
    memset(&str, 0, sizeof(str));
#endif
    for (size_t i = 0; i < CAT_ARRAY_SIZE(debug_zend_extension_names); i++) {
        const char *name = debug_zend_extension_names[i];
        if (zend_get_extension(name) != NULL) {
#ifndef SWOW_COROUTINE_MOCK_FIBER_CONTEXT
            smart_str_append_printf(&str, "%s, ", name);
#endif
            SWOW_NTS_G(has_debug_extension) = 1;
        }
    }
    for (size_t i = 0; i < CAT_ARRAY_SIZE(debug_php_extension_names); i++) {
        const char *name = debug_php_extension_names[i];
        if (zend_hash_str_find_ptr(&module_registry, name, strlen(name))) {
#ifndef SWOW_COROUTINE_MOCK_FIBER_CONTEXT
            smart_str_append_printf(&str, "%s, ", name);
#endif
            SWOW_NTS_G(has_debug_extension) = 1;
        }
    }
#ifndef SWOW_COROUTINE_MOCK_FIBER_CONTEXT
    if (str.s != NULL) {
        ZSTR_LEN(str.s) -= CAT_STRLEN(", "); // rtrim(&str, ", ")
        smart_str_0(&str);
        zend_error(E_WARNING, "Please note that using Swow with %s may cause unknown problems when PHP version < 8.1", ZSTR_VAL(str.s));
        smart_str_free(&str);
    }
#endif

    swow_wrapper_init();

    static const swow_init_function_t minit_functions[] = {
        swow_module_init,
        swow_errno_module_init,
        swow_log_module_init,
        swow_exceptions_module_init,
        swow_shared_object_module_init,
        swow_debug_module_init,
        swow_util_module_init,
        swow_fs_module_init,
        swow_defer_module_init,
        swow_coroutine_module_init,
        swow_channel_module_init,
        swow_sync_module_init,
#ifdef ZTS
        swow_thread_module_init,
        swow_mutex_module_init,
        swow_semaphore_module_init,
        swow_thannel_module_init,
        swow_spsc_queue_module_init,
        swow_thread_barrier_module_init,
#endif
        swow_shared_buffer_module_init,
        swow_futex_module_init,
        swow_event_module_init,
        swow_time_module_init,
        swow_buffer_module_init,
#ifdef CAT_HAVE_OPENSSL
        swow_ssl_module_init,
#endif
        swow_socket_module_init,
        swow_dns_module_init,
        swow_stream_module_init,
        swow_signal_module_init,
        swow_time_duration_module_init,
        swow_iopoll_module_init,
        swow_watchdog_module_init,
        swow_closure_module_init,
#ifdef SWOW_HAVE_MONGODB
        swow_mongodb_module_init,
#endif
        swow_ipaddress_init,
        swow_http_module_init,
        swow_websocket_module_init,
        swow_proc_open_module_init,
        swow_process_module_init,
        swow_sockets_module_init,
#ifdef CAT_HAVE_CURL
        swow_curl_module_init,
#endif
#ifdef CAT_HAVE_PQ
        swow_pgsql_module_init,
#endif
    };

    for (size_t i = 0; i < CAT_ARRAY_SIZE(minit_functions); i++) {
        if (minit_functions[i](INIT_FUNC_ARGS_PASSTHRU) != SUCCESS) {
            return FAILURE;
        }
    }

    SWOW_NTS_G(cli) = strcmp(sapi_module.name, "cli") != 0 &&
                      strcmp(sapi_module.name, "micro") != 0 &&
                      strcmp(sapi_module.name, "phpdbg") != 0;

    return SUCCESS;
}
/* }}} */

/* {{{ PHP_MSHUTDOWN_FUNCTION
 */
PHP_MSHUTDOWN_FUNCTION(swow)
{
    int ret = SUCCESS;

    if (!SWOW_G(ini.enable)) {
        goto end;
    }

    static const swow_shutdown_function_t mshutdown_functions[] = {
#ifdef CAT_HAVE_PQ
        swow_pgsql_module_shutdown,
#endif
#ifdef CAT_HAVE_CURL
        swow_curl_module_shutdown,
#endif
        swow_proc_open_module_shutdown,
        swow_closure_module_shutdown,
        swow_watchdog_module_shutdown,
        swow_time_duration_module_shutdown,
        swow_stream_module_shutdown,
        swow_socket_module_shutdown,
        swow_event_module_shutdown,
        swow_sync_module_shutdown,
        swow_coroutine_module_shutdown,
#ifdef ZTS
        swow_thread_module_shutdown,
        swow_mutex_module_shutdown,
        swow_semaphore_module_shutdown,
        swow_thannel_module_shutdown,
#endif
        swow_shared_object_module_shutdown,
        swow_debug_module_shutdown,
        swow_module_shutdown,
    };

    for (size_t i = 0; i < CAT_ARRAY_SIZE(mshutdown_functions); i++) {
        if (mshutdown_functions[i](SHUTDOWN_FUNC_ARGS_PASSTHRU) != SUCCESS) {
            ret = FAILURE;
        }
    }

#define SWOW_COMPATIBLE_WITH_DL 1 // TODO: fix it in php-src
#ifdef SWOW_COMPATIBLE_WITH_DL
    if (type == MODULE_TEMPORARY) {
        zend_module_entry *module = (zend_module_entry *) zend_hash_str_find_ptr(&module_registry, ZEND_STRL("swow"));
        swow_clean_module_functions(module);
    }
#endif

    swow_wrapper_shutdown();

end:
    UNREGISTER_INI_ENTRIES();
    return ret;
}
/* }}} */

/* Notice: runtime order is by dependency */

/* {{{ PHP_RINIT_FUNCTION
 */
PHP_RINIT_FUNCTION(swow)
{
    swow_vm_globals_set();

    if (!SWOW_G(ini.enable)) {
        return SUCCESS;
    }

    static const swow_init_function_t rinit_functions[] = {
        swow_runtime_init,
#ifdef ZTS
        swow_thread_runtime_init,
#endif
        swow_debug_runtime_init,
        swow_coroutine_runtime_init,
        swow_event_runtime_init,
        swow_signal_runtime_init,
        swow_socket_runtime_init,
        swow_dns_runtime_init,
        swow_stream_runtime_init,
        swow_watchdog_runtime_init,
        swow_time_duration_runtime_init,
#ifdef SWOW_HAVE_MONGODB
        swow_mongodb_runtime_init,
#endif
        swow_proc_open_runtime_init,
#ifdef CAT_HAVE_CURL
        swow_curl_runtime_init,
#endif
    };

// FIXME: Why opcache do not set ZEND_COMPILE_PRELOAD before runtime init anymore?
// #ifdef ZEND_COMPILE_PRELOAD
//     if (CG(compiler_options) & ZEND_COMPILE_PRELOAD) {
//         return SUCCESS;
//     }
// #endif

    SWOW_G(runtime_state) = SWOW_RUNTIME_STATE_INIT;

    for (size_t i = 0; i < CAT_ARRAY_SIZE(rinit_functions); i++) {
        if (rinit_functions[i](INIT_FUNC_ARGS_PASSTHRU) != SUCCESS) {
            return FAILURE;
        }
    }

    SWOW_G(runtime_state) = SWOW_RUNTIME_STATE_RUNNING;

    return SUCCESS;
}
/* }}} */

/* {{{ PHP_RSHUTDOWN_FUNCTION
 */
PHP_RSHUTDOWN_FUNCTION(swow)
{
    if (!SWOW_G(ini.enable)) {
        swow_vm_globals_clear();
        return SUCCESS;
    }

    static const swow_shutdown_function_t rshutdown_functions[] = {
#ifdef CAT_HAVE_CURL
        swow_curl_runtime_shutdown,
#endif
        swow_proc_open_runtime_shutdown,
        swow_process_runtime_shutdown,
        swow_watchdog_runtime_shutdown,
        swow_stream_runtime_shutdown,
        swow_time_duration_runtime_shutdown,
#ifdef ZTS
        swow_thread_runtime_shutdown,
#endif
        /* shutdowns run in the reverse order of the inits above */
        swow_signal_runtime_shutdown,
        swow_event_runtime_shutdown,
        swow_coroutine_runtime_shutdown,
#ifdef SWOW_HAVE_MONGODB
        swow_mongodb_runtime_shutdown,
#endif
        swow_debug_runtime_shutdown,
        swow_runtime_shutdown,
    };

// #ifdef ZEND_COMPILE_PRELOAD
//     if (CG(compiler_options) & ZEND_COMPILE_PRELOAD) {
//         return SUCCESS;
//     }
// #endif

    SWOW_G(runtime_state) = SWOW_RUNTIME_STATE_SHUTDOWN;

    for (size_t i = 0; i < CAT_ARRAY_SIZE(rshutdown_functions); i++) {
        if (rshutdown_functions[i](SHUTDOWN_FUNC_ARGS_PASSTHRU) != SUCCESS) {
            swow_vm_globals_clear();
            return FAILURE;
        }
    }

    /* Notice: some PHP resources still have not been released
     * (e.g. zend_resource, php_stream, user stream wrapper (which is hard to fix),
     * see shutdown_executor() -> zend_shutdown_executor_values() -> zend_close_rsrc_list()) */

    swow_vm_globals_clear();

    SWOW_G(runtime_state) = SWOW_RUNTIME_STATE_NONE;

    return SUCCESS;
}
/* }}} */

static zend_result swow_post_deactivate(void)
{
    if (!SWOW_G(ini.enable)) {
        return SUCCESS;
    }

    /* make sure all closed handles will be cleaned up totally */
    cat_event_schedule();

    static const swow_close_function_t rclose_functions[] = {
#ifdef CAT_HAVE_CURL
        /* Some cURL object may freed after rshutdown due to global/static ref,
         * so we need to run checks in post_deactivate here. */
        swow_curl_runtime_close,
#endif
        swow_event_runtime_close,
    };

    for (size_t i = 0; i < CAT_ARRAY_SIZE(rclose_functions); i++) {
        if (rclose_functions[i]() != SUCCESS) {
            return FAILURE;
        }
    }

    return SUCCESS;
}

/* {{{ PHP_MINFO_FUNCTION
 */
PHP_MINFO_FUNCTION(swow)
{
#ifndef CAT_THREAD_SAFE
# define SWOW_VERSION_SUFFIX "NTS"
#else
# define SWOW_VERSION_SUFFIX "ZTS"
#endif

#ifdef CAT_DEBUG
# define SWOW_VERSION_SUFFIX_EXT " DEBUG"
#else
# define SWOW_VERSION_SUFFIX_EXT " RELEASE"
#endif

#ifdef CAT_COROUTINE_USE_UCONTEXT
# define SWOW_COROUTINE_CONTEXT_TYPE "ucontext"
#else
# define SWOW_COROUTINE_CONTEXT_TYPE "boost-context"
#endif

#ifndef SWOW_GIT_VERSION
# define SWOW_GIT_VERSION ""
#endif
    smart_str str;

    php_info_print_table_start();
    php_info_print_table_row(2, "Status", SWOW_G(ini.enable) ? "enabled" : "disabled");
    php_info_print_table_row(2, "Author", "Swow Team");
    php_info_print_table_row(2, "Link", "https://github.com/swow/swow");
    php_info_print_table_row(2, "Contact", "Twosee <twosee@php.net>");
    php_info_print_table_row(2, "Version", SWOW_VERSION SWOW_GIT_VERSION " ( " SWOW_VERSION_SUFFIX SWOW_VERSION_SUFFIX_EXT " )");
    str.s = zend_strpprintf(0, "%s %s", __DATE__, __TIME__);
    php_info_print_table_row(2, "Built", str.s->val);
    zend_string_release(str.s);
    php_info_print_table_row(2, "Context", SWOW_COROUTINE_CONTEXT_TYPE);
    php_info_print_table_row(2, "Scheduler", "libuv-event");
#ifdef CAT_ENABLE_DEBUG_LOG
    php_info_print_table_row(2, "DebugLog", "enabled");
#else
    php_info_print_table_row(2, "DebugLog", "disabled");
#endif
    php_info_print_table_end();

    php_info_print_table_start();
    php_info_print_table_header(2, "Optional dependencies", "Version Info");
#if defined(CAT_HAVE_MSAN) || defined(CAT_HAVE_ASAN) || defined(CAT_HAVE_UBSAN)
    memset(&str, 0, sizeof(str));
# if defined(CAT_HAVE_MSAN)
    smart_str_appends(&str, "MSan, ");
# endif
# if defined(CAT_HAVE_ASAN)
    smart_str_appends(&str, "ASan, ");
# endif
# if defined(CAT_HAVE_UBSAN)
    smart_str_appends(&str, "UBSan, ");
# endif
    ZSTR_LEN(str.s) -= CAT_STRLEN(", "); // rtrim(&str, ", ")
    smart_str_0(&str);
    php_info_print_table_row(2, "Sanitizers", ZSTR_VAL(str.s));
    smart_str_free(&str);
#else
    php_info_print_table_row(2, "Sanitizers", "none");
#endif
#ifdef CAT_HAVE_OPENSSL
    if (strcmp(cat_ssl_version(), OPENSSL_VERSION_TEXT) == 0) {
        php_info_print_table_row(2, "SSL", cat_ssl_version());
    } else {
        memset(&str, 0, sizeof(str));
        smart_str_append_printf(&str, "%s (built with %s)", cat_ssl_version(), OPENSSL_VERSION_TEXT);
        smart_str_0(&str);
        php_info_print_table_row(2, "SSL", ZSTR_VAL(str.s));
        smart_str_free(&str);
    }
#else
    php_info_print_table_row(2, "SSL", "none");
#endif
#ifdef CAT_HAVE_CURL
    curl_version_info_data *curl_vid = curl_version_info(CURLVERSION_NOW);
    if (LIBCURL_VERSION_NUM == curl_vid->version_num) {
        php_info_print_table_row(2, "cURL", curl_version());
    } else {
        memset(&str, 0, sizeof(str));
        smart_str_append_printf(&str, "%s (built with %s)", curl_version(), LIBCURL_VERSION);
        smart_str_0(&str);
        php_info_print_table_row(2, "cURL", ZSTR_VAL(str.s));
        smart_str_free(&str);
    }
#else
    php_info_print_table_row(2, "cURL", "none");
#endif
#ifdef CAT_HAVE_PQ
# define VERSION_NUM_TO_STR(num, buf) do { \
    if (num < 100000) { \
        smart_str_append_printf(buf, "%d.%d.%d", num / 10000, num / 100 % 100, num % 100); \
    } else { \
        smart_str_append_printf(buf, "%d.%d", num / 10000, num % 10000); \
    } \
} while (0)
    smart_str libpq_version_info = {0};
    if (!swow_libpq_version) {
        smart_str_append_printf(&libpq_version_info, "notfound");
    } else {
        smart_str_appends(&libpq_version_info, "libpq/");
        VERSION_NUM_TO_STR(swow_libpq_version, &libpq_version_info);
    }
    if (swow_libpq_version != swow_building_libpq_version) {
        smart_str_appends(&libpq_version_info, " (built with ");
        VERSION_NUM_TO_STR(swow_building_libpq_version, &libpq_version_info);
        smart_str_appends(&libpq_version_info, ")");
    }
    if (SWOW_G(libpq_so_name)) {
        smart_str_appends(&libpq_version_info, " (library: ");
        smart_str_appends(&libpq_version_info, SWOW_G(libpq_so_name));
        smart_str_appends(&libpq_version_info, ")");
    }
    smart_str_0(&libpq_version_info);

    php_info_print_table_row(2, "PostgreSQL", ZSTR_VAL(libpq_version_info.s));

    smart_str_free(&libpq_version_info);
# undef VERSION_NUM_TO_STR
#else
    php_info_print_table_row(2, "PostgreSQL", "none");
#endif
    php_info_print_table_end();

    DISPLAY_INI_ENTRIES();
}
/* }}} */

static const zend_function_entry swow_functions[] = {
    PHP_FE_END
};

#include "swow_known_strings.h"

#define SWOW_MAIN_KNOWN_STRING_MAP(XX) \
    XX(swow_library, "swow\\library") \

SWOW_MAIN_KNOWN_STRING_MAP(SWOW_KNOWN_STRING_STORAGE_GEN)

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Swow_isLibraryLoaded, 0, 0, _IS_BOOL, 0)
ZEND_END_ARG_INFO()

static PHP_METHOD(Swow, isLibraryLoaded)
{
    ZEND_PARSE_PARAMETERS_NONE();

    zend_class_entry *ce;

    ce = zend_lookup_class(SWOW_KNOWN_STRING(swow_library));

    RETURN_BOOL(
        ce != NULL &&
        ((ce->ce_flags & ZEND_ACC_LINKED) == ZEND_ACC_LINKED) &&
        !(ce->ce_flags & (ZEND_ACC_INTERFACE | ZEND_ACC_TRAIT))
    );
}

static const zend_function_entry swow_methods[] = {
    PHP_ME(Swow, isLibraryLoaded, arginfo_class_Swow_isLibraryLoaded, ZEND_ACC_PUBLIC | ZEND_ACC_STATIC)
    PHP_FE_END
};

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Swow_Extension_isBuiltWith, 0, 1, _IS_BOOL, 0)
    ZEND_ARG_TYPE_INFO(0, lib, IS_STRING, 0)
ZEND_END_ARG_INFO()

static PHP_METHOD(Swow_Extension, isBuiltWith)
{
    zend_string *lib;
    bool ret = false;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_STR(lib)
    ZEND_PARSE_PARAMETERS_END();

    if (0) { }
#ifdef SWOW_HAVE_MONGODB
    else if (zend_string_equals_literal_ci(lib, "mongodb")) {
        ret = true;
    }
#endif
#ifdef CAT_DEBUG
    else if (zend_string_equals_literal_ci(lib, "debug")) {
        ret = true;
    }
#endif
#ifdef CAT_ENABLE_DEBUG_LOG
    else if (zend_string_equals_literal_ci(lib, "debug_log")) {
        ret = true;
    }
#endif
#ifdef CAT_HAVE_ASAN
    else if (zend_string_equals_literal_ci(lib, "asan")) {
        ret = true;
    }
#endif
#ifdef CAT_HAVE_MSAN
    else if (zend_string_equals_literal_ci(lib, "msan")) {
        ret = true;
    }
#endif
#ifdef CAT_HAVE_UBSAN
    else if (zend_string_equals_literal_ci(lib, "ubsan")) {
        ret = true;
    }
#endif
#ifdef CAT_HAVE_OPENSSL
    else if (zend_string_equals_literal_ci(lib, "ssl") ||
             zend_string_equals_literal_ci(lib, "openssl")) {
        ret = true;
    }
#endif
#ifdef CAT_HAVE_CURL
    else if (zend_string_equals_literal_ci(lib, "curl")) {
        ret = true;
    }
#endif
#ifdef CAT_HAVE_PQ
    else if (zend_string_equals_literal_ci(lib, "pgsql")) {
        ret = true;
    }
#endif

    RETURN_BOOL(ret);
}

static const zend_function_entry swow_extension_methods[] = {
    PHP_ME(Swow_Extension, isBuiltWith, arginfo_class_Swow_Extension_isBuiltWith, ZEND_ACC_PUBLIC | ZEND_ACC_STATIC)
    PHP_FE_END
};

#if CAT_USE_BUG_DETECTOR
void swow_bug_detector_callback(int signum)
{
    (void) signum;
#ifndef SWOW_BUG_REPORT
#define SWOW_BUG_REPORT \
    "A bug occurred in swow-v" SWOW_VERSION", please report it.\n" \
    "The swow developers probably don't know about it,\n" \
    "and unless you report it, chances are it won't be fixed.\n" \
    "You can report it by creating a bug report issue on following page:\n" \
    ">> https://github.com/swow/swow/issues/new/choose \n"
#endif
    fprintf(stderr, SWOW_BUG_REPORT);
    abort();
}
#endif

zend_result swow_module_init(INIT_FUNC_ARGS)
{
#ifdef SWOW_DISABLE_SESSION
    /* disable some conflict internal modules */
    do {
        SWOW_MODULES_CHECK_PRE_START() {
            "session"
        } SWOW_MODULES_CHECK_PRE_END();
# ifdef SWOW_HAVE_SESSION
        PS(auto_start) = 0;
# endif
        zend_disable_function(ZEND_STRL("session_start"));
    } while (0);
#endif

#ifdef ZEND_SIGNALS
    /* disable warning even in ZEND_DEBUG because we may register our own signal handlers  */
    SIGG(check) = 0;
#endif

#if defined(PHP_PCRE_VERSION) && defined(HAVE_PCRE_JIT_SUPPORT)
    /* enable pcre.jit with coroutine on MacOS will lead to segment fault, disable it temporarily */
    PCRE_G(jit) = 0;
#endif

#ifdef ZTS
    if (!swow_vm_globals_key_ready) {
        if (uv_key_create(&swow_vm_globals_key) != 0) {
            return FAILURE;
        }
        swow_vm_globals_key_ready = 1;
    }
#endif

    cat_module_init();

#if CAT_USE_BUG_DETECTOR
    if (cat_env_is_true("CAT_BUG_DETECTOR", cat_true)) {
        // override the default libcat signal handler
        (void) signal(SIGSEGV, swow_bug_detector_callback);
    }
#endif

    SWOW_MAIN_KNOWN_STRING_MAP(SWOW_KNOWN_STRING_INIT_STRL_GEN);

    /* Swow class is reserved  */
    swow_ce = swow_register_internal_class(
        "Swow", NULL, swow_methods,
        NULL, NULL, cat_false, cat_false,
        swow_create_object_deny, NULL, 0
    );

    swow_extension_ce = swow_register_internal_class(
        "Swow\\Extension", NULL, swow_extension_methods,
        NULL, NULL, cat_false, cat_false,
        swow_create_object_deny, NULL, 0
    );
    /* Version constants (TODO: remove type cast if we no longer support PHP 7.x) */
#define SWOW_VERSION_MAP(XX) \
    XX(VERSION, string, char *) \
    XX(VERSION_ID, long, zend_long) \
    XX(MAJOR_VERSION, long, zend_long) \
    XX(MINOR_VERSION, long, zend_long) \
    XX(RELEASE_VERSION, long, zend_long) \
    XX(EXTRA_VERSION, string, char *)
#define SWOW_VERSION_GEN(name, type, cast) \
    zend_declare_class_constant_##type(swow_extension_ce, ZEND_STRL(#name), (cast) SWOW_##name);
    SWOW_VERSION_MAP(SWOW_VERSION_GEN)
#undef SWOW_VERSION_GEN

    return SUCCESS;
}

zend_result swow_module_shutdown(INIT_FUNC_ARGS)
{
    cat_module_shutdown();

    return SUCCESS;
}

zend_result swow_runtime_init(INIT_FUNC_ARGS)
{
    /* See: https://bugs.php.net/bug.php?id=79064 */
    // EG(full_tables_cleanup) = cat_true; // not needed for now

    cat_runtime_init();

    return SUCCESS;
}

zend_result swow_runtime_shutdown(INIT_FUNC_ARGS)
{
    cat_runtime_shutdown();

    return SUCCESS;
}

SWOW_API const char *swow_version(void)
{
    return SWOW_VERSION;
}

SWOW_API int swow_version_id(void)
{
    return SWOW_VERSION_ID;
}

SWOW_API int swow_major_version(void)
{
    return SWOW_MAJOR_VERSION;
}

SWOW_API int swow_minor_version(void)
{
    return SWOW_MINOR_VERSION;
}

SWOW_API int swow_release_version(void)
{
    return SWOW_RELEASE_VERSION;
}

SWOW_API const char *swow_extra_version(void)
{
    return SWOW_EXTRA_VERSION;
}


static const zend_module_dep swow_module_deps[] = {
    ZEND_MOD_CONFLICTS("swoole")
    /* functions of these modules are hooked at module init */
    ZEND_MOD_OPTIONAL("pcntl")
    ZEND_MOD_OPTIONAL("sockets")
#ifdef CAT_HAVE_CURL
    ZEND_MOD_OPTIONAL("curl")
#endif
#ifdef CAT_HAVE_OPENSSL
    ZEND_MOD_OPTIONAL("openssl")
#endif
#ifdef CAT_HAVE_PQ
    ZEND_MOD_OPTIONAL("pdo")
    ZEND_MOD_OPTIONAL("pdo_pgsql")
#endif
#ifdef SWOW_HAVE_MONGODB
    ZEND_MOD_OPTIONAL("mongodb")
#endif
    ZEND_MOD_END
};

/* {{{ swow_module_entry
 */
SWOW_API zend_module_entry swow_module_entry = {
    STANDARD_MODULE_HEADER_EX,
    NULL,                        /* ini_entries */
    swow_module_deps,           /* module dependencies */
    SWOW_MODULE_NAME,            /* Extension name */
    swow_functions,              /* zend_function_entry */
    PHP_MINIT(swow),             /* PHP_MINIT - Module initialization */
    PHP_MSHUTDOWN(swow),         /* PHP_MSHUTDOWN - Module shutdown */
    PHP_RINIT(swow),             /* PHP_RINIT - Request initialization */
    PHP_RSHUTDOWN(swow),         /* PHP_RSHUTDOWN - Request shutdown */
    PHP_MINFO(swow),             /* PHP_MINFO - Module info */
    SWOW_VERSION,                /* version */
    PHP_MODULE_GLOBALS(swow),    /* globals descriptor */
    PHP_GINIT(swow),             /* globals ctor */
    PHP_GSHUTDOWN(swow),         /* globals dtor */
    swow_post_deactivate, /* post deactivate */
    STANDARD_MODULE_PROPERTIES_EX
};
/* }}} */

#ifdef COMPILE_DL_SWOW
# ifdef ZTS
ZEND_TSRMLS_CACHE_DEFINE()
# endif
ZEND_GET_MODULE(swow)
#endif
