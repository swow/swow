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

#include "swow_stream.h"

#include "cat.h"
#include "cat_ssl.h"
#include "swow_hook.h"
#include "swow_utils.h"
#include "swow_ssl.h"

#include "cat_socket.h"
#include "cat_time.h" /* for time_tv2to() */
#include "cat_poll.h" /* for select() */

#ifndef PHP_WIN32
# include <fcntl.h>
#endif

#include "streams/php_streams_int.h"
#include "ext/standard/file.h"
#include "ext/standard/url.h"
#include "ext/standard/php_fopen_wrappers.h"

#if defined(AF_UNIX)
# include <sys/un.h>
#endif

CAT_GLOBALS_DECLARE(swow_stream);

/* php-src: f078bca729f4ab1bc2d60370e83bfa561f86b88d */

/* the default socket timeout moved from the file globals to the core globals in
 * PHP 8.7 */
#if PHP_VERSION_ID >= 80700
# define SWOW_DEFAULT_SOCKET_TIMEOUT PG(default_socket_timeout)
#else
# define SWOW_DEFAULT_SOCKET_TIMEOUT FG(default_socket_timeout)
#endif

#define SWOW_STREAM_MEMBERS(stream, swow_sock, sock, socket) \
    swow_netstream_data_t *swow_sock = (swow_netstream_data_t *) (stream)->abstract; \
    php_netstream_data_t *sock = EXPECTED(swow_sock != NULL) ? &swow_sock->sock : NULL; \
    cat_socket_t *socket = EXPECTED(swow_sock != NULL) ? &swow_sock->socket : NULL; \
    (void) swow_sock; (void) sock; (void) socket

#define SWOW_STREAM_SOCKET_GETTER(stream, swow_sock, sock, socket, failure) \
    SWOW_STREAM_MEMBERS(stream, swow_sock, sock, socket); \
    do { \
        if (socket == NULL) { \
            failure; \
        } \
    } while (0)

#ifdef CAT_SSL

# define map_proto_versions(methods) ((methods) >> 1) & CAT_SSL_PROTOCOLS_ALL

// from ext/openssl/xp_ssl.c
/* Flags for determining allowed stream crypto methods */
# define STREAM_CRYPTO_IS_CLIENT            (1<<0)
# define STREAM_CRYPTO_METHOD_SSLv2         (1<<1)
# define STREAM_CRYPTO_METHOD_SSLv3         (1<<2)
# define STREAM_CRYPTO_METHOD_TLSv1_0       (1<<3)
# define STREAM_CRYPTO_METHOD_TLSv1_1       (1<<4)
# define STREAM_CRYPTO_METHOD_TLSv1_2       (1<<5)
# define STREAM_CRYPTO_METHOD_TLSv1_3       (1<<6)

# ifndef OPENSSL_NO_TLS1_METHOD
#  define HAVE_TLS1 1
# endif

# ifndef OPENSSL_NO_TLS1_1_METHOD
#  define HAVE_TLS11 1
# endif

# ifndef OPENSSL_NO_TLS1_2_METHOD
#  define HAVE_TLS12 1
# endif

# if OPENSSL_VERSION_NUMBER >= 0x10101000 && !defined(OPENSSL_NO_TLS1_3)
#  define HAVE_TLS13 1
# endif

# ifndef OPENSSL_NO_ECDH
#  define HAVE_ECDH 1
# endif

# ifndef OPENSSL_NO_TLSEXT
#  define HAVE_TLS_SNI 1
#  define HAVE_TLS_ALPN 1
# endif

/* OpenSSL 4 removed SSLv3 and its configurable disable macro. Absence of
 * OPENSSL_NO_SSL3 no longer indicates protocol support in that release. */
# if !defined(OPENSSL_NO_SSL3) && OPENSSL_VERSION_NUMBER < 0x40000000L
#  define SWOW_STREAM_HAVE_SSL3 1
#  define PHP_OPENSSL_MIN_PROTO_VERSION STREAM_CRYPTO_METHOD_SSLv3
# else
#  define PHP_OPENSSL_MIN_PROTO_VERSION STREAM_CRYPTO_METHOD_TLSv1_0
# endif
# ifdef HAVE_TLS13
#  define PHP_OPENSSL_MAX_PROTO_VERSION STREAM_CRYPTO_METHOD_TLSv1_3
# else
#  define PHP_OPENSSL_MAX_PROTO_VERSION STREAM_CRYPTO_METHOD_TLSv1_2
# endif

/* Simplify ssl context option retrieval */
# define GET_VER_OPT(name) \
    (PHP_STREAM_CONTEXT(stream) && \
    (val = php_stream_context_get_option(PHP_STREAM_CONTEXT(stream), "ssl", name)) != NULL)

# define GET_VER_OPT_STRING(name, str) \
    do { \
        if (GET_VER_OPT(name)) { \
            if (try_convert_to_string(val)) { \
                str = Z_STRVAL_P(val); \
            } \
        } \
    } while (0)

# define GET_VER_OPT_LONG(name, num) \
    do { \
        if (GET_VER_OPT(name)) { \
            num = zval_get_long(val); \
        } \
    } while (0)

static zend_long swow_stream_get_crypto_method(php_stream_context *ctx, zend_long crypto_method) /* {{{ */
{
    zval *val;

    if (ctx && (val = php_stream_context_get_option(ctx, "ssl", "crypto_method")) != NULL) {
        crypto_method = zval_get_long(val);
        crypto_method |= STREAM_CRYPTO_IS_CLIENT;
    }

    return crypto_method;
}

static char *swow_stream_ssl_get_url_name(const char *resourcename, size_t resourcenamelen, int is_persistent)
{
    php_url *url;

    if (!resourcename) {
        return NULL;
    }

    url = php_url_parse_ex(resourcename, resourcenamelen);
    if (!url) {
        return NULL;
    }

    if (url->host) {
        const char *host = ZSTR_VAL(url->host);
        char *url_name = NULL;
        size_t len = ZSTR_LEN(url->host);

        /* skip trailing dots */
        while (len && host[len - 1] == '.') {
            --len;
        }

        if (len) {
            url_name = pestrndup(host, len, is_persistent);
        }

        php_url_free(url);
        return url_name;
    }

    php_url_free(url);
    return NULL;
}
#endif

SWOW_API php_stream *swow_stream_socket_factory(
    const char *proto, size_t protolen,
    const char *resourcename, size_t resourcenamelen,
    const char *persistent_id, int options, int flags,
    struct timeval *timeout,
    php_stream_context *context STREAMS_DC
)
{
    swow_netstream_data_t *swow_sock;
    php_netstream_data_t *sock;
    php_stream *stream;
    const php_stream_ops *ops;

    /* alloc and init */
    swow_sock = (swow_netstream_data_t *) pecalloc(1, sizeof(*swow_sock), persistent_id ? 1 : 0);
    sock = &swow_sock->sock;
    sock->is_blocked = 1;
    sock->timeout.tv_sec = SWOW_DEFAULT_SOCKET_TIMEOUT;
    sock->timeout.tv_usec = 0;
    /* we don't know the socket until we have determined if we are binding or connecting */
    sock->socket = -1;
#ifdef CAT_SSL
    swow_sock->ssl.connect_timeout = timeout != NULL ? *timeout : sock->timeout;
#endif

    /* which type of socket ? */
    if (strncmp(proto, "tcp", protolen) == 0) {
        ops = &swow_stream_tcp_socket_ops;
    } else if (strncmp(proto, "udp", protolen) == 0) {
        ops = &swow_stream_udp_socket_ops;
    } else if (strncmp(proto, "pipe", protolen) == 0) {
        ops = &swow_stream_pipe_socket_ops;
    }
#ifdef AF_UNIX
    else if (strncmp(proto, "unix", protolen) == 0) {
        ops = &swow_stream_unix_socket_ops;
    } else if (strncmp(proto, "udg", protolen) == 0) {
        ops = &swow_stream_udg_socket_ops;
    }
#endif
#ifdef CAT_SSL
    else if (strncmp(proto, "ssl", protolen) == 0) {
        ops = &swow_stream_ssl_socket_ops;
        swow_sock->ssl.enable_on_connect = 1;
        swow_sock->ssl.method = swow_stream_get_crypto_method(context, STREAM_CRYPTO_METHOD_TLS_ANY_CLIENT);
    } else if (strncmp(proto, "sslv2", protolen) == 0) {
        php_error_docref(NULL, E_WARNING, "SSLv2 unavailable in this PHP version");
        goto _error;
    } else if (strncmp(proto, "sslv3", protolen) == 0) {
# ifdef SWOW_STREAM_HAVE_SSL3
        ops = &swow_stream_ssl_socket_ops;
        swow_sock->ssl.enable_on_connect = 1;
        swow_sock->ssl.method = STREAM_CRYPTO_METHOD_SSLv3_CLIENT;
# else
        php_error_docref(
            NULL, E_WARNING, "SSLv3 support is not compiled into the OpenSSL library against which PHP is linked");
        goto _error;
# endif
    } else if (strncmp(proto, "tls", protolen) == 0) {
        ops = &swow_stream_ssl_socket_ops;
        swow_sock->ssl.enable_on_connect = 1;
        swow_sock->ssl.method = swow_stream_get_crypto_method(context, STREAM_CRYPTO_METHOD_TLS_ANY_CLIENT);
    } else if (strncmp(proto, "tlsv1.0", protolen) == 0) {
        ops = &swow_stream_ssl_socket_ops;
        swow_sock->ssl.enable_on_connect = 1;
        swow_sock->ssl.method = STREAM_CRYPTO_METHOD_TLSv1_0_CLIENT;
    } else if (strncmp(proto, "tlsv1.1", protolen) == 0) {
# ifdef HAVE_TLS11
        ops = &swow_stream_ssl_socket_ops;
        swow_sock->ssl.enable_on_connect = 1;
        swow_sock->ssl.method = STREAM_CRYPTO_METHOD_TLSv1_1_CLIENT;
# else
        php_error_docref(
            NULL, E_WARNING, "TLSv1.1 support is not compiled into the OpenSSL library against which PHP is linked");
        goto _error;
# endif
    } else if (strncmp(proto, "tlsv1.2", protolen) == 0) {
# ifdef HAVE_TLS12
        ops = &swow_stream_ssl_socket_ops;
        swow_sock->ssl.enable_on_connect = 1;
        swow_sock->ssl.method = STREAM_CRYPTO_METHOD_TLSv1_2_CLIENT;
# else
        php_error_docref(
            NULL, E_WARNING, "TLSv1.2 support is not compiled into the OpenSSL library against which PHP is linked");
        goto _error;
# endif
    } else if (strncmp(proto, "tlsv1.3", protolen) == 0) {
# ifdef HAVE_TLS13
        ops = &swow_stream_ssl_socket_ops;
        swow_sock->ssl.enable_on_connect = 1;
        swow_sock->ssl.method = STREAM_CRYPTO_METHOD_TLSv1_3_CLIENT;
# else
        php_error_docref(
            NULL, E_WARNING, "TLSv1.3 support is not compiled into the OpenSSL library against which PHP is linked");
        goto _error;
# endif
    }
#endif
    else {
        ops = NULL;
        CAT_NEVER_HERE("Unknown protocol");
    }

    /* alloc php_stream (php_stream_ops * is not const on PHP-7.x) */
    stream = php_stream_alloc_rel((php_stream_ops *) ops, sock, persistent_id, "r+");
    if (UNEXPECTED(stream == NULL)) {
        goto _error;
    }
    stream->abstract = (swow_netstream_data_t *) swow_sock;
#ifdef CAT_SSL
    swow_sock->ssl.url_name = swow_stream_ssl_get_url_name(resourcename, resourcenamelen, persistent_id != NULL);
#endif
    if (persistent_id != NULL) {
        swow_sock->persistent = true;
        cat_queue_push_back(&SWOW_STREAM_G(persistent_streams), &swow_sock->node);
    }

    return stream;

    _error:
    pefree(swow_sock, persistent_id != NULL);
    return NULL;
}

static zend_always_inline cat_socket_type_t swow_stream_parse_socket_type_ex(const php_stream_ops *ops, const cat_socket_type_t default_type)
{
    if (ops == &swow_stream_tcp_socket_ops) {
        return CAT_SOCKET_TYPE_TCP;
    } else if (ops == &swow_stream_udp_socket_ops) {
        return CAT_SOCKET_TYPE_UDP;
#ifndef PHP_WIN32
    } else if (ops == &swow_stream_unix_socket_ops) {
        return CAT_SOCKET_TYPE_UNIX;
    } else if (ops == &swow_stream_udg_socket_ops) {
        return CAT_SOCKET_TYPE_UDG;
#endif // PHP_WIN32
    } else /* swow_stream_generic_socket_ops */ {
        return default_type;
    }
}

static zend_always_inline cat_socket_type_t swow_stream_parse_socket_type(const php_stream_ops *ops)
{
    return swow_stream_parse_socket_type_ex(ops, CAT_SOCKET_TYPE_TCP);
}

static char *swow_stream_parse_ip_address_ex(const char *str, size_t str_len, int *portno, int get_err, zend_string **err)
{
    char *colon;
    char *host = NULL;

#ifdef HAVE_IPV6
    char *p;

    if (*(str) == '[' && str_len > 1) {
        /* IPV6 notation to specify raw address with port (i.e. [fe80::1]:80) */
        p = (char *) memchr(str + 1, ']', str_len - 2);
        if (!p || *(p + 1) != ':') {
            if (get_err) {
                *err = strpprintf(0, "Failed to parse IPv6 address \"%s\"", str);
            }
            return NULL;
        }
        *portno = atoi(p + 2);
        return estrndup(str + 1, p - str - 1);
    }
#endif
    if (str_len) {
        colon = (char *) memchr(str, ':', str_len - 1);
    } else {
        colon = NULL;
    }
    if (colon) {
        *portno = atoi(colon + 1);
        host = estrndup(str, colon - str);
    } else {
        if (get_err) {
            *err = strpprintf(0, "Failed to parse address \"%s\"", str);
        }
        return NULL;
    }

    return host;
}

#ifdef AF_UNIX
// for function parse_unix_address
// TODO: should we remove this in the future?
static inline void swow_stream_check_unix_path_len(size_t *len)
{
    const size_t max_path = sizeof(struct sockaddr_un) - offsetof(struct sockaddr_un, sun_path);
    if (*len >= max_path) {
        *len = max_path - 1;
        php_error_docref(NULL, E_NOTICE,
            "socket path exceeded the maximum allowed length of %lu bytes "
            "and was truncated", max_path);
    }
}
#else
# define swow_stream_check_unix_path_len(len)
#endif

static char *swow_stream_parse_ip_address(php_stream_xport_param *xparam, int *portno)
{
    return swow_stream_parse_ip_address_ex(xparam->inputs.name, xparam->inputs.namelen, portno, xparam->want_errortext, &xparam->outputs.error_text);
}

static inline int swow_stream_bind(php_stream *stream, swow_netstream_data_t *swow_sock, php_stream_xport_param *xparam)
{
    cat_socket_type_t type = swow_stream_parse_socket_type(stream->ops);
    cat_socket_t *socket = &swow_sock->socket;
    cat_socket_bind_flags_t bind_flags = CAT_SOCKET_BIND_FLAG_NONE;
    char *ip = NULL;
    const char *host;
    size_t host_len;
    int port = 0;
    zval *z_tmp = NULL;
    int ret;

    if (!(type & CAT_SOCKET_TYPE_FLAG_LOCAL)) {

        ip = swow_stream_parse_ip_address(xparam, &port);

        if (ip == NULL) {
            return -1;
        }

        host = ip;
        host_len = strlen(ip);

        if (
            PHP_STREAM_CONTEXT(stream) &&
            (z_tmp = php_stream_context_get_option(PHP_STREAM_CONTEXT(stream), "socket", "ipv6_v6only")) != NULL &&
            Z_TYPE_P(z_tmp) != IS_NULL &&
            zend_is_true(z_tmp)
        ) {
            bind_flags |= CAT_SOCKET_BIND_FLAG_IPV6ONLY;
        }

        if (
            PHP_STREAM_CONTEXT(stream) &&
            (z_tmp = php_stream_context_get_option(PHP_STREAM_CONTEXT(stream), "socket", "so_reuseport")) != NULL &&
            zend_is_true(z_tmp)
        ) {
            bind_flags |= CAT_SOCKET_BIND_FLAG_REUSEPORT;
        }

        if (
            PHP_STREAM_CONTEXT(stream) &&
            (z_tmp = php_stream_context_get_option(PHP_STREAM_CONTEXT(stream), "socket", "so_reuseaddr")) != NULL &&
            zend_is_true(z_tmp)
        ) {
            bind_flags |= CAT_SOCKET_BIND_FLAG_REUSEADDR;
        }
    } else {
        swow_stream_check_unix_path_len(&xparam->inputs.namelen);
        host = xparam->inputs.name;
        host_len = xparam->inputs.namelen;
    }

    socket = cat_socket_create(socket, type);

    if (UNEXPECTED(socket == NULL)) {
        goto _error;
    }

    if (bind_flags & CAT_SOCKET_BIND_FLAG_IPV6ONLY) {
        // Fallback to IPv4
        if (strchr(host, ':') == NULL) {
            bind_flags ^= CAT_SOCKET_BIND_FLAG_IPV6ONLY;
        }
    }

    ret = cat_socket_bind_to_ex(socket, host, host_len, port, bind_flags) ? 0 : -1;

    if (UNEXPECTED(ret != 0)) {
        goto _error;
    }

    swow_sock->sock.socket = cat_socket_get_fd(socket);

    if (
        stream->ops == &swow_stream_udp_socket_ops && /* SO_BROADCAST is only applicable for UDP */
        PHP_STREAM_CONTEXT(stream) &&
        (z_tmp = php_stream_context_get_option(PHP_STREAM_CONTEXT(stream), "socket", "so_broadcast")) != NULL &&
        zend_is_true(z_tmp)
    ) {
        (void) cat_socket_set_udp_broadcast(socket, cat_true);
    }

    if (0) {
        _error:
        if (socket != NULL) {
            if (cat_socket_is_available(socket)) {
                cat_socket_close(socket);
            }
            socket = NULL;
        }
        xparam->outputs.error_code = cat_orig_errno(cat_get_last_error_code());
        if (xparam->want_errortext) {
            xparam->outputs.error_text = strpprintf(0, "%s", cat_get_last_error_message());
        }
    }

    if (ip) {
        efree(ip);
    }

    return socket != NULL ? 0 : -1;
}

static inline int swow_stream_accept(php_stream *stream, swow_netstream_data_t *server_sock, php_stream_xport_param *xparam STREAMS_DC)
{
    swow_netstream_data_t *client_sock;
    cat_socket_t *server, *client;
    const cat_sockaddr_info_t *address_info;
    bool tcp_nodelay = 1;
    zval *z_tmp = NULL;
    cat_bool_t ret;

    client_sock = (swow_netstream_data_t *) ecalloc(1, sizeof(*client_sock));

    server = &server_sock->socket;
    client = &client_sock->socket;

    xparam->outputs.client = NULL;

    if ((NULL != PHP_STREAM_CONTEXT(stream)) &&
        (z_tmp = php_stream_context_get_option(PHP_STREAM_CONTEXT(stream), "socket", "tcp_nodelay")) != NULL &&
        !zend_is_true(z_tmp)) {
        tcp_nodelay = 0;
    }

    client = cat_socket_create(client, cat_socket_get_simple_type(server));

    if (UNEXPECTED(client == NULL)) {
        goto _creation_error;
    }

    ret = cat_socket_accept_ex(server, client, cat_time_tv2to(xparam->inputs.timeout));

    if (UNEXPECTED(!ret)) {
        goto _accept_error;
    }

    address_info = cat_socket_getpeername_fast(client);

    if (UNEXPECTED(address_info == NULL)) {
        goto _accept_error;
    }

    php_network_populate_name_from_sockaddr(
        (struct sockaddr *) &address_info->address.common, address_info->length,
        xparam->want_textaddr ? &xparam->outputs.textaddr : NULL,
        xparam->want_addr ? &xparam->outputs.addr : NULL,
        xparam->want_addr ? &xparam->outputs.addrlen : NULL
    );

    if (!tcp_nodelay) {
        (void) cat_socket_set_tcp_nodelay(client, cat_false);
    }

    memcpy(&client_sock->sock, &server_sock->sock, sizeof(client_sock->sock));
    client_sock->sock.socket = cat_socket_get_fd(client);

    xparam->outputs.client = php_stream_alloc_rel(stream->ops, &client_sock->sock, NULL, "r+");
    if (xparam->outputs.client) {
        xparam->outputs.client->ctx = stream->ctx;
        if (stream->ctx) {
            GC_ADDREF(stream->ctx);
        }
    }

#ifdef CAT_SSL
    if (xparam->outputs.client && server_sock->ssl.enable_on_connect) {
        /* remove the client bit */
        server_sock->ssl.method &= ~STREAM_CRYPTO_IS_CLIENT;
        client_sock->ssl.method = server_sock->ssl.method;
        if (php_stream_xport_crypto_setup(xparam->outputs.client, client_sock->ssl.method, NULL) < 0 ||
            php_stream_xport_crypto_enable(xparam->outputs.client, 1) < 0
        ) {
            php_error_docref(NULL, E_WARNING, "Failed to enable crypto");
            php_stream_close(xparam->outputs.client);
            xparam->outputs.client = NULL;
            xparam->outputs.returncode = -1;
            xparam->outputs.error_code = cat_orig_errno(cat_get_last_error_code());
            if (xparam->want_errortext) {
                xparam->outputs.error_text = ZSTR_INIT_LITERAL("Cannot enable crypto", 0);
            }
            return -1;
        }
    }
#endif

    return 0;

    _accept_error:
    cat_socket_close(client);
    _creation_error:
    efree(client_sock);
    xparam->outputs.error_code = cat_orig_errno(cat_get_last_error_code());
    if (xparam->want_errortext) {
        xparam->outputs.error_text = strpprintf(0, "%s", cat_get_last_error_message());
    }
    return -1;
}

static zend_always_inline bool swow_stream_socket_connect(cat_socket_t *socket, const char *name, size_t name_length, int port, const struct timeval *timeout, bool asynchronous)
{
    if (!asynchronous) {
        return cat_socket_connect_to_ex(socket, name, name_length, port, cat_time_tv2to(timeout));
    } else {
        return cat_socket_try_connect_to(socket, name, name_length, port);
    }
}

static int swow_stream_connect(php_stream *stream, swow_netstream_data_t *swow_sock, php_stream_xport_param *xparam, bool asynchronous)
{
#ifdef CAT_SSL
    /* PHP completes the initial handshake of a blocking TLS stream even when
     * asynchronous TCP connect was requested. TLS needs an established socket. */
    if (swow_sock->ssl.enable_on_connect && swow_sock->sock.is_blocked) {
        asynchronous = false;
    }
#endif
    cat_socket_type_t type = swow_stream_parse_socket_type(stream->ops);
    cat_socket_t *socket = &swow_sock->socket;
    char *host = NULL, *bind_host = NULL;
    int port, bind_port = 0;
    zval *z_tmp = NULL;

    if (type & CAT_SOCKET_TYPE_FLAG_LOCAL) {
        socket = cat_socket_create(socket, type);

        if (UNEXPECTED(socket == NULL)) {
            goto _error;
        }

        swow_stream_check_unix_path_len(&xparam->inputs.namelen);

        if (UNEXPECTED(!swow_stream_socket_connect(socket, xparam->inputs.name, xparam->inputs.namelen, 0, xparam->inputs.timeout, asynchronous))) {
            goto _error;
        }

        goto _success;
    }

    host = swow_stream_parse_ip_address(xparam, &port);

    if (host == NULL) {
        return -1;
    }

    if (PHP_STREAM_CONTEXT(stream) && (z_tmp = php_stream_context_get_option(PHP_STREAM_CONTEXT(stream), "socket", "bindto")) != NULL) {
        if (Z_TYPE_P(z_tmp) != IS_STRING) {
            if (xparam->want_errortext) {
                xparam->outputs.error_text = strpprintf(0, "local_addr context option is not a string.");
            }
            efree(host);
            return -1;
        }
        bind_host = swow_stream_parse_ip_address_ex(Z_STRVAL_P(z_tmp), Z_STRLEN_P(z_tmp), &bind_port, xparam->want_errortext, &xparam->outputs.error_text);
    }

    socket = cat_socket_create(socket, type);
    if (UNEXPECTED(socket == NULL)) {
        goto _error;
    }

    if (bind_host) {
        if (UNEXPECTED(!cat_socket_bind_to(socket, bind_host, strlen(bind_host), bind_port))) {
            goto _error;
        }
    }
    if (UNEXPECTED(!swow_stream_socket_connect(socket, host, strlen(host), port, xparam->inputs.timeout, asynchronous))) {
        goto _error;
    }

    if (stream->ops == &swow_stream_udp_socket_ops && /* SO_BROADCAST is only applicable for UDP */
        PHP_STREAM_CONTEXT(stream) &&
        (z_tmp = php_stream_context_get_option(PHP_STREAM_CONTEXT(stream), "socket", "so_broadcast")) != NULL &&
        zend_is_true(z_tmp)
    ) {
        (void) cat_socket_set_udp_broadcast(socket, cat_true);
    }
    if (
        stream->ops == &swow_stream_tcp_socket_ops && /* TCP_NODELAY is only applicable for TCP */
        PHP_STREAM_CONTEXT(stream)  &&
        (z_tmp = php_stream_context_get_option(PHP_STREAM_CONTEXT(stream), "socket", "tcp_nodelay")) != NULL &&
        !zend_is_true(z_tmp)
    ) {
        (void) cat_socket_set_tcp_nodelay(socket, cat_false);
    }

    if (1) {
        _success:
        swow_sock->sock.socket = cat_socket_get_fd(socket);
    } else {
        _error:
        if (socket != NULL) {
            if (cat_socket_is_available(socket)) {
                cat_socket_close(socket);
            }
            socket = NULL;
        }
        xparam->outputs.error_code = cat_orig_errno(cat_get_last_error_code());
        if (xparam->want_errortext) {
            xparam->outputs.error_text = strpprintf(0, "%s", cat_get_last_error_message());
        }
    }

    if (host != NULL) {
        efree(host);
    }
    if (bind_host != NULL) {
        efree(bind_host);
    }

    return socket != NULL ? 0 : -1;
}

static inline int swow_stream_socket_recvfrom(
    cat_socket_t *socket, char *buf, size_t buflen, int flags,
    zend_string **textaddr,
    struct sockaddr **addr, socklen_t *addrlen, cat_timeout_t timeout)
{
    int ret;
    int want_addr = textaddr || addr;

#if 0 /* TODO: support MSG_OOB */
    if (flags & STREAM_OOB) {
        // ...
    }
#endif

    if (want_addr) {
        php_sockaddr_storage sa;
        socklen_t sl = sizeof(sa);
        if (!(flags & STREAM_PEEK)) {
            ret = cat_socket_recvfrom(socket, buf, buflen, (struct sockaddr *) &sa, &sl);
        } else {
            ret = cat_socket_peekfrom_ex(socket, buf, buflen, (struct sockaddr *) &sa, &sl, timeout);
        }
#ifdef PHP_WIN32
        /* POSIX discards excess bytes without signalling failure; emulate this on Windows */
        if (ret == -1 && cat_get_last_error_code() == CAT_EMSGSIZE) {
            ret = (int) buflen;
        }
#endif
        if (sl) {
            php_network_populate_name_from_sockaddr((struct sockaddr *) &sa, sl, textaddr, addr, addrlen);
        } else {
            if (textaddr) {
                *textaddr = ZSTR_EMPTY_ALLOC();
            }
            if (addr) {
                *addr = NULL;
                *addrlen = 0;
            }
        }
    } else {
        if (!(flags & STREAM_PEEK)) {
            ret = cat_socket_recv(socket, buf, buflen);
        } else {
            ret = cat_socket_peek_ex(socket, buf, buflen, timeout);
        }
    }

    return ret;
}

#ifdef CAT_SSL
static int swow_stream_setup_crypto(php_stream *stream,
    swow_netstream_data_t *swow_sock, php_netstream_data_t *sock, cat_socket_t *socket,
    php_stream_xport_crypto_param *cparam)
{
    if (cat_socket_is_encrypted(socket)) {
        php_error_docref(NULL, E_WARNING, "SSL/TLS already set-up for this stream");
        return FAILURE;
    }
    // else if (!sock->is_blocked && cat_socket_has_crypto(socket)) {
    //     return SUCCESS;
    // }

    /* We need to do slightly different things based on client/server method
     * so lets remember which method was selected */
    swow_sock->ssl.is_client = cparam->inputs.method & STREAM_CRYPTO_IS_CLIENT;
    swow_sock->ssl.method = cparam->inputs.method;

    return SUCCESS;
}

/* PHP's OpenSSL extension does not install its private header with these defaults. */
#define SWOW_STREAM_SSL_DEFAULT_RENEG_LIMIT 2
#define SWOW_STREAM_SSL_DEFAULT_RENEG_WINDOW 300

static cat_bool_t swow_stream_renegotiation_callback(cat_ssl_t *ssl, void *data)
{
    php_stream *stream = (php_stream *) data;
    swow_netstream_data_t *swow_sock = (swow_netstream_data_t *) stream->abstract;
    swow_netstream_ssl_t *state = &swow_sock->ssl;
    cat_msec_t now = cat_time_msec();
    /* Preserve PHP's rate calculation and keep the initial handshake out of
     * the bucket. Monotonic time avoids clock adjustments changing the limit. */
    state->reneg_tokens -= ((now - state->reneg_prev_handshake) / 1000) *
        (state->reneg_limit / state->reneg_window);
    state->reneg_prev_handshake = now;
    if (state->reneg_tokens < 0) {
        state->reneg_tokens = 0;
    }
    state->reneg_tokens++;
    if (state->reneg_tokens <= state->reneg_limit) {
        return cat_true;
    }

    if (!cat_ssl_pause_renegotiation(ssl)) {
        return cat_false;
    }
    state->reneg_callback_pending = true;
    return cat_true;
}

static bool swow_stream_complete_renegotiation(php_stream *stream, swow_netstream_data_t *swow_sock)
{
    /* Libcat's OpenSSL, decrypt-buffer and socket calls have returned before
     * PHP callbacks: logging and other I/O can suspend and close the transport. */
    swow_sock->ssl.reneg_callback_pending = false;

    zval *callback = PHP_STREAM_CONTEXT(stream) ?
        php_stream_context_get_option(PHP_STREAM_CONTEXT(stream), "ssl", "reneg_limit_callback") : NULL;
    zval function, param, retval;
    ZVAL_UNDEF(&function);
    if (callback != NULL) {
        ZVAL_COPY(&function, callback);
    }
    php_stream_to_zval(stream, &param);
    Z_TRY_ADDREF(param);
    ZVAL_UNDEF(&retval);
    /* Retain PHP's fclose protection. Only this TLS connection is paused;
     * the callback can yield while accessing files or other connections. */
    bool no_fclose = (stream->flags & PHP_STREAM_FLAG_NO_FCLOSE) != 0;
    stream->flags |= PHP_STREAM_FLAG_NO_FCLOSE;
    zend_result result = FAILURE;
    if (callback == NULL) {
        php_error_docref(NULL, E_WARNING, "SSL: client-initiated handshake rate limit exceeded by peer");
    } else {
        result = call_user_function(NULL, NULL, &function, &retval, 1, &param);
        if (result == FAILURE && !EG(exception)) {
            php_error_docref(NULL, E_WARNING, "SSL: failed invoking reneg limit notification callback");
        }
    }
    bool keep = result == SUCCESS && !EG(exception) && Z_TYPE(retval) == IS_TRUE;
    zval_ptr_dtor(&retval);
    zval_ptr_dtor(&param);
    zval_ptr_dtor(&function);
    /* Destructors may also run user code; retain close protection until the
     * decision is committed and account for exceptions raised during cleanup. */
    keep = keep && !EG(exception);
    /* Reacquire through the socket after user code; an async write error may
     * have closed and freed its previous SSL state while the callback yielded. */
    if (!cat_socket_resume_renegotiation(&swow_sock->socket, keep)) {
        stream->eof = 1;
        if (!no_fclose) {
            stream->flags &= ~PHP_STREAM_FLAG_NO_FCLOSE;
        }
        return false;
    }
    if (!keep) {
        /* EOF alone leaves the peer waiting for a handshake reply. PHP shuts
         * down both transport directions even while the stream remains referenced. */
        php_stream_xport_shutdown(stream, STREAM_SHUT_RDWR);
        stream->eof = 1;
        cat_update_last_error(CAT_ECONNRESET, "TLS renegotiation rejected by the application");
    }
    if (!no_fclose) {
        stream->flags &= ~PHP_STREAM_FLAG_NO_FCLOSE;
    }
    return keep;
}

#ifdef CAT_SSL_HAVE_TLS_SNI
static void swow_stream_sni_data_free(void *data)
{
    swow_ssl_server_sni_data_free((swow_ssl_server_sni_data_t *) data);
}

static cat_bool_t swow_stream_ssl_before_handshake(cat_ssl_t *ssl, void *data)
{
    swow_ssl_server_sni_data_t **contexts = (swow_ssl_server_sni_data_t **) data;
    if (!swow_ssl_before_handshake_callback(ssl, *contexts) ||
        !cat_ssl_set_owned_data(ssl, *contexts, swow_stream_sni_data_free)) {
        return cat_false;
    }
    /* SNI selection runs again during renegotiation. Transfer the maps to the
     * SSL object rather than freeing callback arguments after the first handshake. */
    *contexts = NULL;
    return cat_true;
}
#endif

static int swow_stream_enable_crypto(php_stream *stream,
    swow_netstream_data_t *swow_sock, php_netstream_data_t *sock, cat_socket_t *socket,
    php_stream_xport_crypto_param *cparam)
{
    bool encrypted = cat_socket_is_encrypted(socket);
    cat_ssl_peer_fingerprint_t *fingerprints = NULL;
#ifdef CAT_SSL_HAVE_TLS_SNI
    swow_ssl_server_sni_data_t *sni_contexts = NULL;
#endif // CAT_SSL_HAVE_TLS_SNI

    if (cparam->inputs.activate && !encrypted) {
        cat_socket_crypto_options_t options;
        bool is_client = swow_sock->ssl.is_client;
        int min_proto_version = 0;
        int max_proto_version = 0;
        zval *val = NULL;
        int ret = -1;
        char certificate_path[MAXPATHLEN];
        char private_key_path[MAXPATHLEN];
        swow_ssl_handshake_data_t handshake_data = { stream, NULL };

        cat_socket_crypto_options_init(&options, is_client);
        if (!is_client) {
            swow_sock->ssl.reneg_limit = SWOW_STREAM_SSL_DEFAULT_RENEG_LIMIT;
            swow_sock->ssl.reneg_window = SWOW_STREAM_SSL_DEFAULT_RENEG_WINDOW;
            GET_VER_OPT_LONG("reneg_limit", swow_sock->ssl.reneg_limit);
            options.allow_renegotiation = cat_true;
            if (swow_sock->ssl.reneg_limit >= 0) {
                GET_VER_OPT_LONG("reneg_window", swow_sock->ssl.reneg_window);
                if (swow_sock->ssl.reneg_window <= 0) {
                    php_error_docref(NULL, E_WARNING, "SSL: reneg_window must be greater than zero");
                    goto _cleanup;
                }
                swow_sock->ssl.reneg_tokens = 0;
                swow_sock->ssl.reneg_prev_handshake = cat_time_msec();
                options.renegotiation_callback = swow_stream_renegotiation_callback;
                options.renegotiation_callback_data = stream;
            }
        }
        options.load_ca = swow_load_stream_cafile;
        if (GET_VER_OPT("verify_peer")) {
            options.verify_peer = zend_is_true(val) ? cat_true : cat_false;
        }
        if (GET_VER_OPT("verify_peer_name")) {
            options.verify_peer_name = zend_is_true(val) ? cat_true : cat_false;
        }
        /* the defaults name a host by its common name and let a wildcard fill
         * part of the left-most label, as the PHP stream layer does */
        bool allow_common_name = true;
        bool strict_wildcard = false;
        if (GET_VER_OPT("peer_name_allow_cn")) {
            allow_common_name = zend_is_true(val);
        }
        if (GET_VER_OPT("peer_name_strict_wildcard")) {
            strict_wildcard = zend_is_true(val);
        }
        if (GET_VER_OPT("allow_self_signed")) {
            options.allow_self_signed = zend_is_true(val) ? cat_true : cat_false;
        }
        GET_VER_OPT_LONG("verify_depth", options.verify_depth);
        GET_VER_OPT_STRING("cafile", options.ca_file);
        GET_VER_OPT_STRING("capath", options.ca_path);
        if (options.ca_file == NULL) {
            options.ca_file = zend_ini_string((char *) ZEND_STRL("openssl.cafile"), 0);
            // note: we must check if zend_ini_string returns NULL because we do not register "openssl.cafile" ini option
            options.ca_file = (options.ca_file != NULL && strlen(options.ca_file) != 0) ? options.ca_file : NULL;
            options.no_client_ca_list = cat_true;
        }
        GET_VER_OPT_STRING("passphrase", options.passphrase);
#ifdef CAT_SSL_HAVE_SECURITY_LEVEL
        GET_VER_OPT_LONG("security_level", options.security_level);
#endif
        GET_VER_OPT_STRING("alpn_protocols", options.alpn_protocols);
#ifdef CAT_SSL_HAVE_TLS_ALPN
        if (options.alpn_protocols != NULL) {
            const char *protocol = options.alpn_protocols;
            const char *delimiter;
            do {
                delimiter = strchr(protocol, ',');
                size_t length = delimiter != NULL ? (size_t) (delimiter - protocol) : strlen(protocol);
                if (length == 0) {
                    cat_update_last_error(CAT_EINVAL, "Failed setting TLS ALPN protocols, protocol names must not be empty");
                    goto _cleanup;
                }
                if (length > 255) {
                    cat_update_last_error(CAT_EINVAL, "Failed setting TLS ALPN protocols, protocol names must not exceed 255 bytes");
                    goto _cleanup;
                }
                if (delimiter != NULL) {
                    protocol = delimiter + 1;
                }
            } while (delimiter != NULL);
        }
#endif
#ifndef CAT_SSL_HAVE_TLS_ALPN
        if (alpn_protocols != NULL) {
            php_error_docref(NULL, E_WARNING, "alpn_protocols support is not compiled into the OpenSSL library against which PHP is linked");
        }
#endif
        GET_VER_OPT_STRING("local_cert", options.certificate);
        if (options.certificate != NULL) {
            if (!swow_ssl_resolve_stream_path(Z_STR_P(val), "local_cert", certificate_path)) {
                cat_update_last_error(CAT_EINVAL, "Unable to get real path of certificate file `%s'", options.certificate);
                goto _cleanup;
            }
            options.certificate = certificate_path;
        }
        GET_VER_OPT_STRING("local_pk", options.certificate_key);
        if (options.certificate_key != NULL) {
            if (!swow_ssl_resolve_stream_path(Z_STR_P(val), "local_pk", private_key_path)) {
                cat_update_last_error(CAT_EINVAL, "Unable to get real path of private key file `%s'", options.certificate_key);
                goto _cleanup;
            }
            options.certificate_key = private_key_path;
        }
        if (GET_VER_OPT("no_ticket")) {
            options.no_ticket = zend_is_true(val) ? cat_true : cat_false;
        }
        if (GET_VER_OPT("disable_compression")) {
            options.no_compression = zend_is_true(val) ? cat_true : cat_false;
        }
        GET_VER_OPT_STRING("peer_name", options.peer_name);
        if (is_client) {
            /* If SNI is explicitly disabled we're finished here */
            if (!GET_VER_OPT("SNI_enabled") || zend_is_true(val)) {
                GET_VER_OPT_STRING("peer_name", options.peer_name);
                if (options.peer_name == NULL) {
                    options.peer_name = swow_sock->ssl.url_name;
                }
            }
        }
        options.peer_name_check_flags =
            (allow_common_name ? CAT_SSL_CHECK_HOST_FLAG_ALLOW_COMMON_NAME : 0) |
            (strict_wildcard ? CAT_SSL_CHECK_HOST_FLAG_STRICT_WILDCARD : 0);
        /*
         * this is confusing, but php will regard
         * STREAM_CRYPTO_METHOD_TLSv1_0 | STREAM_CRYPTO_METHOD_TLSv1_2
         * as "TLSv1_0 to TLSv1_2" not "TLSv1_0 and TLSv1_2"
         */
        if (GET_VER_OPT("min_proto_version")) {
            min_proto_version = (int) zval_get_long(val);
            if (min_proto_version < PHP_OPENSSL_MIN_PROTO_VERSION || min_proto_version > PHP_OPENSSL_MAX_PROTO_VERSION) {
                // illegal value, use default
                // php will try to connect/accept then fail
                // but we use default value here
                min_proto_version = PHP_OPENSSL_MIN_PROTO_VERSION;
            }
        } else {
            min_proto_version = PHP_OPENSSL_MIN_PROTO_VERSION;
            for (int ver = PHP_OPENSSL_MIN_PROTO_VERSION; ver <= PHP_OPENSSL_MAX_PROTO_VERSION; ver <<= 1) {
                if (ver & swow_sock->ssl.method) {
                    min_proto_version = ver;
                    break;
                }
            }
        }
        if (GET_VER_OPT("max_proto_version")) {
            max_proto_version = (int) zval_get_long(val);
            if (max_proto_version < PHP_OPENSSL_MIN_PROTO_VERSION || max_proto_version > PHP_OPENSSL_MAX_PROTO_VERSION) {
                // illegal value, use default
                // php will try to connect/accept then fail
                // but we use default value here
                max_proto_version = PHP_OPENSSL_MAX_PROTO_VERSION;
            }
        } else {
            max_proto_version = PHP_OPENSSL_MAX_PROTO_VERSION;
            for (int ver = PHP_OPENSSL_MAX_PROTO_VERSION; ver >= PHP_OPENSSL_MIN_PROTO_VERSION; ver >>= 1) {
                if (ver & swow_sock->ssl.method) {
                    max_proto_version = ver;
                    break;
                }
            }
        }
        int vers = 0, ver = min_proto_version;
        while (ver <= max_proto_version && ver > 0) {
            vers |= ver;
            if (ver == max_proto_version) {
                break;
            }
            ver <<= 1;
        }
        options.protocols = map_proto_versions(vers);
        // fprintf(stderr, "%s options.protocols: %s\n", is_client ? "client" : "server", cat_ssl_protocols_str(options.protocols));
        if (GET_VER_OPT("peer_fingerprint")) {
            if (!swow_ssl_enable_peer_fingerprint_verify(val, &fingerprints, 1)) {
                // failed to enable peer fingerprint check
                goto _cleanup;
            }
            options.peer_fingerprints = fingerprints;
        }
#ifdef CAT_SSL_HAVE_TLS_SNI
        if (GET_VER_OPT("SNI_server_certs")) {
            sni_contexts = swow_ssl_server_sni_data_alloc();
            if (!swow_ssl_enable_server_sni(val, sni_contexts, 1)) {
                goto _cleanup;
            }
            if (is_client) {
                options.before_handshake_callback = swow_ssl_before_handshake_callback;
                options.before_handshake_callback_data = sni_contexts;
            } else {
                options.before_handshake_callback = swow_stream_ssl_before_handshake;
                options.before_handshake_callback_data = &sni_contexts;
            }
        }
#endif // CAT_SSL_HAVE_TLS_SNI
        // capture peer cert
        options.after_handshake_callback = swow_ssl_after_handshake_callback;
        options.after_handshake_callback_data = &handshake_data;

        cat_timeout_t timeout = cat_time_tv2to(swow_sock->ssl.is_client ?
            &swow_sock->ssl.connect_timeout :
            &swow_sock->sock.timeout
        );

        ret = cat_socket_enable_crypto_ex(socket, &options, timeout) ? 1 : -1;
        if (handshake_data.verification_error != NULL) {
            cat_update_last_error(cat_get_last_error_code(), "%s", ZSTR_VAL(handshake_data.verification_error));
            zend_string_release(handshake_data.verification_error);
        }

_cleanup:
#ifdef CAT_SSL_HAVE_TLS_SNI
        if (sni_contexts != NULL) {
            swow_ssl_server_sni_data_free(sni_contexts);
        }
#endif // CAT_SSL_HAVE_TLS_SNI
        if (fingerprints != NULL) {
            cat_free(fingerprints);
        }
        return ret;
    } else if (!cparam->inputs.activate && encrypted) {
        /* deactivate - common for server/client */
        // cat_socket_disable_crypto(socket->internal->ssl);
        return 1;
    }
    return -1;
}
#endif

static int swow_stream_set_option(php_stream *stream, int option, int value, void *ptrparam)
{
    SWOW_STREAM_MEMBERS(stream, swow_sock, sock, socket);
    php_stream_xport_param *xparam;

    if (!swow_sock) {
        return PHP_STREAM_OPTION_RETURN_ERR;
    }

    switch (option) {
        case PHP_STREAM_OPTION_CHECK_LIVENESS: {
            if (!socket || !cat_socket_check_liveness(socket)) {
                return PHP_STREAM_OPTION_RETURN_ERR;
            }
            return PHP_STREAM_OPTION_RETURN_OK;
        }
        case PHP_STREAM_OPTION_BLOCKING: {
            int oldmode = sock->is_blocked;
            sock->is_blocked = value;
            return oldmode;
        }
        case PHP_STREAM_OPTION_READ_TIMEOUT: {
            sock->timeout = *(struct timeval *) ptrparam;
            sock->timeout_event = 0;
            return PHP_STREAM_OPTION_RETURN_OK;
        }
        case PHP_STREAM_OPTION_META_DATA_API: {
#ifdef CAT_SSL
            cat_ssl_connection_t *ssl_connection = NULL;
            if (cat_socket_is_encrypted(socket)) {
                ssl_connection = socket->internal->ssl->connection;
            }
            if (ssl_connection != NULL) {
                zval z_tmp;
                const char *protocol_str;
                const SSL_CIPHER *cipher;
                array_init(&z_tmp);
                switch (SSL_version(ssl_connection)) {
# ifdef HAVE_TLS13
                    case TLS1_3_VERSION: protocol_str = "TLSv1.3"; break;
# endif
# ifdef HAVE_TLS12
                    case TLS1_2_VERSION: protocol_str = "TLSv1.2"; break;
# endif
# ifdef HAVE_TLS11
                    case TLS1_1_VERSION: protocol_str = "TLSv1.1"; break;
# endif
                    case TLS1_VERSION: protocol_str = "TLSv1"; break;
# ifdef SWOW_STREAM_HAVE_SSL3
                    case SSL3_VERSION: protocol_str = "SSLv3"; break;
# endif
                    default: protocol_str = "UNKNOWN";
                }
                cipher = SSL_get_current_cipher(ssl_connection);
                add_assoc_string(&z_tmp, "protocol", protocol_str);
                add_assoc_string(&z_tmp, "cipher_name", (char *) SSL_CIPHER_get_name(cipher));
                add_assoc_long(&z_tmp, "cipher_bits", SSL_CIPHER_get_bits(cipher, NULL));
                add_assoc_string(&z_tmp, "cipher_version", SSL_CIPHER_get_version(cipher));
# ifdef CAT_SSL_HAVE_TLS_ALPN
                {
                    const unsigned char *alpn_proto = NULL;
                    unsigned int alpn_proto_len = 0;
                    SSL_get0_alpn_selected(ssl_connection, &alpn_proto, &alpn_proto_len);
                    if (alpn_proto) {
                        add_assoc_stringl(&z_tmp, "alpn_protocol", (char *) alpn_proto, alpn_proto_len);
                    }
                }
# endif
                add_assoc_zval((zval *) ptrparam, "crypto", &z_tmp);
            }
#endif
            add_assoc_bool((zval *) ptrparam, "timed_out", sock->timeout_event);
            add_assoc_bool((zval *) ptrparam, "blocked", sock->is_blocked);
            add_assoc_bool((zval *) ptrparam, "eof", stream->eof);
            return PHP_STREAM_OPTION_RETURN_OK;
        }
        case PHP_STREAM_OPTION_XPORT_API:
            xparam = (php_stream_xport_param *) ptrparam;
            switch (xparam->op) {
                case STREAM_XPORT_OP_LISTEN: {
                    xparam->outputs.returncode = (socket && cat_socket_listen(socket, xparam->inputs.backlog)) ? 0 : -1;
                    return PHP_STREAM_OPTION_RETURN_OK;
                }
                case STREAM_XPORT_OP_GET_NAME: {
                    const cat_sockaddr_info_t *name = cat_socket_getsockname_fast(socket);

                    if (UNEXPECTED(name == NULL)) {
                        xparam->outputs.returncode = -1;
                    } else {
                        php_network_populate_name_from_sockaddr(
                            (struct sockaddr *) &name->address.common, name->length,
                            xparam->want_textaddr ? &xparam->outputs.textaddr : NULL,
                            xparam->want_addr ? &xparam->outputs.addr : NULL,
                            xparam->want_addr ? &xparam->outputs.addrlen : NULL
                        );
                        xparam->outputs.returncode = 0;
                    }

                    return PHP_STREAM_OPTION_RETURN_OK;
                }
                case STREAM_XPORT_OP_GET_PEER_NAME: {
                    const cat_sockaddr_info_t *name = cat_socket_getpeername_fast(socket);

                    if (UNEXPECTED(name == NULL)) {
                        xparam->outputs.returncode = -1;
                    } else {
                        php_network_populate_name_from_sockaddr(
                            (struct sockaddr *) &name->address.common, name->length,
                            xparam->want_textaddr ? &xparam->outputs.textaddr : NULL,
                            xparam->want_addr ? &xparam->outputs.addr : NULL,
                            xparam->want_addr ? &xparam->outputs.addrlen : NULL
                        );
                        xparam->outputs.returncode = 0;
                    }

                    return PHP_STREAM_OPTION_RETURN_OK;
                }
                case STREAM_XPORT_OP_SEND: {
#if 0
                    int flags;
                    flags = 0;
                    if ((xparam->inputs.flags & STREAM_OOB) == STREAM_OOB) {
                        flags |= MSG_OOB;
                    }
#endif
                    cat_bool_t ret = cat_socket_sendto(
                        socket, xparam->inputs.buf, xparam->inputs.buflen,
                        xparam->inputs.addr, xparam->inputs.addrlen
                    );
                    xparam->outputs.returncode = ret ? (int) (xparam->inputs.buflen) : -1;
                    if (xparam->outputs.returncode == -1) {
                        php_error_docref(NULL, E_WARNING, "%s\n", cat_get_last_error_message());
                    }
                    return PHP_STREAM_OPTION_RETURN_OK;
                }
                case STREAM_XPORT_OP_RECV: {
                    xparam->outputs.returncode = swow_stream_socket_recvfrom(
                        socket, xparam->inputs.buf, xparam->inputs.buflen, xparam->inputs.flags,
                        xparam->want_textaddr ? &xparam->outputs.textaddr : NULL, xparam->want_addr ? &xparam->outputs.addr : NULL,
                        xparam->want_addr ? &xparam->outputs.addrlen : NULL,
                        sock->is_blocked ? cat_time_tv2to(&sock->timeout) : 0
                    );
                    return PHP_STREAM_OPTION_RETURN_OK;
                }
#ifdef HAVE_SHUTDOWN
# ifndef SHUT_RD
#  define SHUT_RD 0
# endif
# ifndef SHUT_WR
#  define SHUT_WR 1
# endif
# ifndef SHUT_RDWR
#  define SHUT_RDWR 2
# endif
                case STREAM_XPORT_OP_SHUTDOWN: {
                    static const int shutdown_how[] = { SHUT_RD, SHUT_WR, SHUT_RDWR };

                    xparam->outputs.returncode = shutdown(sock->socket, shutdown_how[xparam->how]);

                    return PHP_STREAM_OPTION_RETURN_OK;
                }
#endif
                default:
                    return PHP_STREAM_OPTION_RETURN_NOTIMPL;
            }
            break;
        default:
            return PHP_STREAM_OPTION_RETURN_NOTIMPL;
    }
}

static int swow_stream_set_tcp_option(php_stream *stream, int option, int value, void *ptrparam)
{
    SWOW_STREAM_MEMBERS(stream, swow_sock, sock, socket);
    php_stream_xport_param *xparam;

    switch (option) {
        case PHP_STREAM_OPTION_XPORT_API: {
            xparam = (php_stream_xport_param *) ptrparam;
            switch (xparam->op) {
                case STREAM_XPORT_OP_CONNECT:
                case STREAM_XPORT_OP_CONNECT_ASYNC: {
                    xparam->outputs.returncode = swow_stream_connect(stream, swow_sock, xparam, xparam->op == STREAM_XPORT_OP_CONNECT_ASYNC);
#ifdef CAT_SSL
                    if (swow_sock->ssl.enable_on_connect && xparam->outputs.returncode == 0) {
                        /* TODO: ssl non-blocking handshake support
                        || (xparam->op == STREAM_XPORT_OP_CONNECT_ASYNC &&
                            xparam->outputs.returncode == 1 && xparam->outputs.error_code == EINPROGRESS */
                        if (php_stream_xport_crypto_setup(stream, swow_sock->ssl.method, NULL) < 0 ||
                            php_stream_xport_crypto_enable(stream, 1) < 0) {
                            php_error_docref(NULL, E_WARNING, "Failed to enable crypto");
                            xparam->outputs.returncode = -1;
                        }
                    }
#endif
                    return PHP_STREAM_OPTION_RETURN_OK;
                }
                case STREAM_XPORT_OP_BIND: {
                    xparam->outputs.returncode = swow_stream_bind(stream, swow_sock, xparam);
                    return PHP_STREAM_OPTION_RETURN_OK;
                }
                case STREAM_XPORT_OP_ACCEPT: {
                    xparam->outputs.returncode = swow_stream_accept(stream, swow_sock, xparam STREAMS_CC);
                    return PHP_STREAM_OPTION_RETURN_OK;
                }
                default:
                    break;
            }
            break;
        }
#ifdef CAT_SSL
        case PHP_STREAM_OPTION_CRYPTO_API: {
            php_stream_xport_crypto_param *cparam = (php_stream_xport_crypto_param *) ptrparam;
            switch (cparam->op) {
                case STREAM_XPORT_CRYPTO_OP_SETUP:
                    cparam->outputs.returncode = swow_stream_setup_crypto(stream, swow_sock, sock, socket, cparam);
                    return PHP_STREAM_OPTION_RETURN_OK;
                case STREAM_XPORT_CRYPTO_OP_ENABLE:
                    cparam->outputs.returncode = swow_stream_enable_crypto(stream, swow_sock, sock, socket, cparam);
                    if (cparam->outputs.returncode != 1) {
                        php_error_docref(NULL, E_WARNING, "%s", cat_get_last_error_message());
                    }
                    return PHP_STREAM_OPTION_RETURN_OK;
                default:
                    break;
            }
            break;
        }
#endif
    }

    return swow_stream_set_option(stream, option, value, ptrparam);
}

static ssize_t swow_stream_read(php_stream *stream, char *buffer, size_t size)
{
    SWOW_STREAM_SOCKET_GETTER(stream, swow_sock, sock, socket, return 0);
    ssize_t nr_bytes = 0;
    bool is_blocked = sock->is_blocked;

#if PHP_VERSION_ID >= 80300 && defined(CAT_SSL)
    /* A supplemental TLS read may add available bytes, but must not delay
     * returning data already supplied by PHP's stream buffer. */
    if (stream->has_buffered_data && cat_socket_is_encrypted(socket)) {
        is_blocked = false;
    }
#endif

#if 1 /* PHP_VERSION_ID < 80100 */
    sock->timeout_event = 0; // clear error state
#endif

    cat_timeout_t timeout = cat_time_tv2to(&sock->timeout);
    while (1) {
        if (is_blocked) {
            CAT_TIME_WAIT_START() {
                nr_bytes = cat_socket_recv_ex(socket, buffer, size, timeout);
            } CAT_TIME_WAIT_END(timeout);
        } else {
            nr_bytes = cat_socket_try_recv(socket, buffer, size);
        }
#ifdef CAT_SSL
        if (swow_sock->ssl.reneg_callback_pending) {
            bool keep;
            CAT_TIME_WAIT_START() {
                keep = swow_stream_complete_renegotiation(stream, swow_sock);
            } CAT_TIME_WAIT_END(timeout);
            if (!keep) {
                return 0;
            }
            if (nr_bytes <= 0) {
                continue;
            }
        }
#endif
        if (!is_blocked && nr_bytes == CAT_EAGAIN) {
            return 0;
        }
        break;
    }

    if (EXPECTED(nr_bytes > 0)) {
        php_stream_notify_progress_increment(PHP_STREAM_CONTEXT(stream), nr_bytes, 0);
    } else if (nr_bytes < 0) {
        cat_errno_t error = is_blocked ? cat_get_last_error_code() : (cat_errno_t) nr_bytes;
        stream->eof = cat_socket_is_eof_error(error);
        sock->timeout_event = (error == CAT_ETIMEDOUT);
        if (sock->timeout_event) {
            nr_bytes = 0;
        } else {
            nr_bytes = -1;
        }
    } else {
        stream->eof = 1;
    }

    return nr_bytes;
}

static ssize_t swow_stream_write(php_stream *stream, const char *buffer, size_t length)
{
    SWOW_STREAM_SOCKET_GETTER(stream, swow_sock, sock, socket, return 0);
    bool is_blocked = sock->is_blocked;
    ssize_t didwrite;
    cat_bool_t ret;

    if (UNEXPECTED(EG(flags) & EG_FLAGS_IN_SHUTDOWN)) {
        /* workaround for mysql_handle_closer()->
                          php_mysqlnd_cmd_write() ->
                          mysqlnd_mysqlnd_vio_network_write_pub()
                          here ->
                          "Coroutine has nowhere to go" error */
        is_blocked = false;
    }

    cat_timeout_t timeout = cat_time_tv2to(&sock->timeout);
    while (1) {
        if (is_blocked) {
            CAT_TIME_WAIT_START() {
                ret = cat_socket_send_ex(socket, buffer, length, timeout);
            } CAT_TIME_WAIT_END(timeout);
            didwrite = length;
        } else {
            didwrite = cat_socket_try_send(socket, buffer, length);
            ret = didwrite >= 0;
        }
#ifdef CAT_SSL
        if (swow_sock->ssl.reneg_callback_pending) {
            bool keep;
            CAT_TIME_WAIT_START() {
                keep = swow_stream_complete_renegotiation(stream, swow_sock);
            } CAT_TIME_WAIT_END(timeout);
            if (keep) {
                continue;
            }
            ret = false;
        }
#endif
        if (!is_blocked && UNEXPECTED(didwrite == CAT_EAGAIN)) {
            /* EWOULDBLOCK/EAGAIN is not an error for a non-blocking stream.
             * Report zero byte wrote instead. */
            return 0;
        }
        break;
    }
    if (UNEXPECTED(!ret)) {
        cat_errno_t error = is_blocked ? cat_get_last_error_code() : (cat_errno_t) didwrite;
        const char *error_message = is_blocked ? cat_get_last_error_message() : cat_strerror(error);
#ifdef PHP_STREAM_FLAG_SUPPRESS_ERRORS
        if (!(stream->flags & PHP_STREAM_FLAG_SUPPRESS_ERRORS))
#endif
        {
            php_error_docref(
                NULL, E_NOTICE, "Send of " ZEND_LONG_FMT " bytes failed with errno=%d %s",
                (zend_long) length, error, error_message
            );
        }
        sock->timeout_event = (error == CAT_ETIMEDOUT);
        return -1;
    }

    php_stream_notify_progress_increment(PHP_STREAM_CONTEXT(stream), didwrite, 0);

    return didwrite;
}

static int swow_stream_close(php_stream *stream, int close_handle)
{
    SWOW_STREAM_MEMBERS(stream, swow_sock, sock, socket);

    if (!swow_sock) {
        return 0;
    }

    if (swow_sock->persistent) {
        swow_sock->persistent = false;
        cat_queue_remove(&swow_sock->node);
    }

    if (close_handle) {
#ifdef PHP_WIN32
        if (sock->socket < 0) {
            sock->socket = SOCK_ERR;
        }
#endif
        if (sock->socket != SOCK_ERR) {
            cat_socket_close(socket);
            sock->socket = SOCK_ERR;
        }
    }

#ifdef CAT_SSL
    if (swow_sock->ssl.url_name != NULL) {
        pefree(swow_sock->ssl.url_name, php_stream_is_persistent(stream));
    }
#endif
    pefree(swow_sock, php_stream_is_persistent(stream));

    return 0;
}

/* useless methods */

static int swow_stream_flush(php_stream *stream)
{
    return 0;
}

static int swow_stream_cast(php_stream *stream, int castas, void **ret)
{
    SWOW_STREAM_MEMBERS(stream, swow_sock, sock, socket);

    if (!sock) {
        return FAILURE;
    }

#ifdef CAT_SSL
    /* the select and poll casts hand out the raw descriptor for readiness only;
     * data pending in the encryption layer stays there, so both are allowed */
    if (castas != PHP_STREAM_AS_FD_FOR_SELECT
#ifdef PHP_STREAM_AS_FD_FOR_POLL
        && castas != PHP_STREAM_AS_FD_FOR_POLL
#endif
        && cat_socket_is_encrypted(socket)) {
        return FAILURE;
    }
#endif

    switch (castas) {
        case PHP_STREAM_AS_STDIO:
            if (ret) {
                *(FILE **) ret = fdopen(sock->socket, stream->mode);
                if (*ret)
                    return SUCCESS;
                return FAILURE;
            }
            return SUCCESS;
        case PHP_STREAM_AS_FD_FOR_SELECT:
#ifdef PHP_STREAM_AS_FD_FOR_POLL
        case PHP_STREAM_AS_FD_FOR_POLL:
#endif
        case PHP_STREAM_AS_FD:
        case PHP_STREAM_AS_SOCKETD:
            if (ret) {
                *(php_socket_t *) ret = sock->socket;
            }
            return SUCCESS;
        default:
            return FAILURE;
    }
}

static int swow_stream_stat(php_stream *stream, php_stream_statbuf *ssb)
{
#if ZEND_WIN32
    return 0;
#else
    php_netstream_data_t *sock = (php_netstream_data_t *) stream->abstract;

    return zend_fstat(sock->socket, &ssb->sb);
#endif
}

/* These may look identical, but we need them this way so that
 * we can determine which type of socket we are dealing with
 * by inspecting stream->ops.
 * A "useful" side-effect is that the user's scripts can then
 * make similar decisions using stream_get_meta_data.
 * */

SWOW_API const php_stream_ops swow_stream_generic_socket_ops = {
    swow_stream_write, swow_stream_read,
    swow_stream_close, swow_stream_flush,
    "generic_socket",
    NULL, /* seek */
    swow_stream_cast,
    swow_stream_stat,
    swow_stream_set_option,
};

SWOW_API const php_stream_ops swow_stream_tcp_socket_ops = {
    swow_stream_write, swow_stream_read,
    swow_stream_close, swow_stream_flush,
    "tcp_socket",
    NULL, /* seek */
    swow_stream_cast,
    swow_stream_stat,
    swow_stream_set_tcp_option,
};

SWOW_API const php_stream_ops swow_stream_udp_socket_ops = {
    swow_stream_write, swow_stream_read,
    swow_stream_close, swow_stream_flush,
    "udp_socket",
    NULL, /* seek */
    swow_stream_cast,
    swow_stream_stat,
    swow_stream_set_tcp_option,
};

SWOW_API const php_stream_ops swow_stream_pipe_socket_ops = {
    swow_stream_write, swow_stream_read,
    swow_stream_close, swow_stream_flush,
    "pipe_socket",
    NULL, /* seek */
    swow_stream_cast,
    swow_stream_stat,
    swow_stream_set_tcp_option,
};

#ifdef AF_UNIX
SWOW_API const php_stream_ops swow_stream_unix_socket_ops = {
    swow_stream_write, swow_stream_read,
    swow_stream_close, swow_stream_flush,
    "unix_socket",
    NULL, /* seek */
    swow_stream_cast,
    swow_stream_stat,
    swow_stream_set_tcp_option,
};

SWOW_API const php_stream_ops swow_stream_udg_socket_ops = {
    swow_stream_write, swow_stream_read,
    swow_stream_close, swow_stream_flush,
    "udg_socket",
    NULL, /* seek */
    swow_stream_cast,
    swow_stream_stat,
    swow_stream_set_tcp_option,
};
#endif

#ifdef CAT_SSL
SWOW_API const php_stream_ops swow_stream_ssl_socket_ops = {
    swow_stream_write, swow_stream_read,
    swow_stream_close, swow_stream_flush,
    "tcp_socket/ssl",
    NULL, /* seek */
    swow_stream_cast,
    swow_stream_stat,
    swow_stream_set_tcp_option,
};
#endif

SWOW_API const php_stream_ops *swow_stream_builtin_ops[sizeof(swow_stream_ops_list_t) / sizeof(php_stream_ops *)] = {
    &swow_stream_generic_socket_ops,
    &swow_stream_tcp_socket_ops,
    &swow_stream_udp_socket_ops,
    &swow_stream_pipe_socket_ops,
#ifdef AF_UNIX
    &swow_stream_unix_socket_ops,
    &swow_stream_udg_socket_ops,
#endif
#ifdef CAT_SSL
    &swow_stream_ssl_socket_ops,
#endif
};
SWOW_API const size_t swow_stream_builtin_ops_count = sizeof(swow_stream_ops_list_t) / sizeof(php_stream_ops *);

/* $Id: 547d98b81d674c48f04eab5c24aa065eba4838cc $ */

#define IS_TTY(fd) ((fd) == STDIN_FILENO || (fd) == STDOUT_FILENO || (fd) == STDERR_FILENO)
#define INVALID_TTY_SOCKET ((cat_socket_t *) -1)

/* beginning of struct, see main/streams/plain_wrapper.c line 111 */
typedef struct {
    FILE *file;
    int fd;
} php_stdio_stream_data;

static cat_socket_t *swow_stream_tty_try_init(const php_stream *stream)
{
    const php_stdio_stream_data *data = (const php_stdio_stream_data *) stream->abstract;
    int fd = data->fd >= 0 ? data->fd : fileno(data->file);
    cat_socket_t *socket;

    if (!IS_TTY(fd)) {
        return NULL;
    }

    socket = SWOW_STREAM_G(tty_sockets)[fd];

    if (unlikely(socket == INVALID_TTY_SOCKET)) {
        return NULL;
    }

    if (unlikely(socket == NULL)) {
        /* convert int to SOCKET on Windows, and internal will parse it as int */
        cat_socket_type_t socket_type;
        CAT_ASSERT(fd == STDIN_FILENO || fd == STDOUT_FILENO || fd == STDERR_FILENO);
        if (fd == STDIN_FILENO) {
            socket_type = CAT_SOCKET_TYPE_STDIN;
        } else if (fd == STDOUT_FILENO) {
            socket_type = CAT_SOCKET_TYPE_STDOUT;
        } else /* if (fd == STDERR_FILENO) */ {
            socket_type = CAT_SOCKET_TYPE_STDERR;
        }
        socket = cat_socket_create(NULL, socket_type);
        if (unlikely(socket == NULL)) {
            SWOW_STREAM_G(tty_sockets)[fd] = INVALID_TTY_SOCKET;
            return NULL;
        }
        SWOW_STREAM_G(tty_sockets)[fd] = socket;
    }

    return socket;
}

// stream ops things
// original standard stream operators holder
extern SWOW_API php_stream_ops swow_stream_stdio_ops_sync; // in swow_fs.c
// our modified async stream operators
extern SWOW_API const php_stream_ops swow_stream_stdio_ops_async; // in swow_fs.c
// orginal plain wrapper holder
SWOW_API php_stream_wrapper swow_plain_files_wrapper_sync;
// our modified async stream wrapper
extern SWOW_API const php_stream_wrapper swow_plain_files_wrapper_async; // in swow_fs.c

// plain stream operators proxies
static ssize_t swow_stream_stdio_proxy_read(php_stream *stream, char *buffer, size_t size)
{
    if (SWOW_STREAM_G(hooking_stdio_ops)) {
        if (SWOW_STREAM_G(hooking_tty)) {
            cat_socket_t *tty_socket = swow_stream_tty_try_init(stream);
            if (tty_socket != NULL) {
                return cat_socket_recv(tty_socket, buffer, size);
            }
        }
        return swow_stream_stdio_ops_async.read(stream, buffer, size);
    }

    return swow_stream_stdio_ops_sync.read(stream, buffer, size);
}

static ssize_t swow_stream_stdio_proxy_write(php_stream *stream, const char *buffer, size_t length)
{
    if (SWOW_STREAM_G(hooking_stdio_ops)) {
        if (SWOW_STREAM_G(hooking_tty)) {
            cat_socket_t *tty_socket = swow_stream_tty_try_init(stream);
            if (tty_socket != NULL) {
                cat_bool_t ret = cat_socket_send(tty_socket, buffer, length);
                if (unlikely(!ret)) {
                    return -1;
                }
                return length;
            }
        }
        return swow_stream_stdio_ops_async.write(stream, buffer, length);
    }

    return swow_stream_stdio_ops_sync.write(stream, buffer, length);
}

static int swow_stream_stdio_proxy_close(php_stream *stream, int close_handle)
{
    if (SWOW_STREAM_G(hooking_stdio_ops)) {
        // TODO: tty
        return swow_stream_stdio_ops_async.close(stream, close_handle);
    }
    return swow_stream_stdio_ops_sync.close(stream, close_handle);
}

static int swow_stream_stdio_proxy_flush(php_stream *stream)
{
    if (SWOW_STREAM_G(hooking_stdio_ops)) {
        return swow_stream_stdio_ops_async.flush(stream);
    }
    return swow_stream_stdio_ops_sync.flush(stream);
}

static int swow_stream_stdio_proxy_seek(php_stream *stream, zend_off_t offset, int whence, zend_off_t *newoffset)
{
    if (SWOW_STREAM_G(hooking_stdio_ops)) {
        return swow_stream_stdio_ops_async.seek(stream, offset, whence, newoffset);
    }
    return swow_stream_stdio_ops_sync.seek(stream, offset, whence, newoffset);
}

static int swow_stream_stdio_proxy_cast(php_stream *stream, int castas, void **ret)
{
    if (SWOW_STREAM_G(hooking_stdio_ops)) {
        return swow_stream_stdio_ops_async.cast(stream, castas, ret);
    }
    return swow_stream_stdio_ops_sync.cast(stream, castas, ret);
}

static int swow_stream_stdio_proxy_stat(php_stream *stream, php_stream_statbuf *ssb)
{
    if (SWOW_STREAM_G(hooking_stdio_ops)) {
        return swow_stream_stdio_ops_async.stat(stream, ssb);
    }
    return swow_stream_stdio_ops_sync.stat(stream, ssb);
}

static int swow_stream_stdio_proxy_set_option(php_stream *stream, int option, int value, void *ptrparam)
{
    if (SWOW_STREAM_G(hooking_stdio_ops)) {
        return swow_stream_stdio_ops_async.set_option(stream, option, value, ptrparam);
    }
    return swow_stream_stdio_ops_sync.set_option(stream, option, value, ptrparam);
}

SWOW_API const php_stream_ops swow_stream_stdio_ops_proxy = {
    swow_stream_stdio_proxy_write, swow_stream_stdio_proxy_read,
    swow_stream_stdio_proxy_close, swow_stream_stdio_proxy_flush,
    "STDIO",
    swow_stream_stdio_proxy_seek,
    swow_stream_stdio_proxy_cast,
    swow_stream_stdio_proxy_stat,
    swow_stream_stdio_proxy_set_option,
};

/* {{{ waiting for a descriptor that PHP then reads or writes with a blocking call
 *
 * | Case                                        | Result                             |
 * | ready at once                               | 1 without suspending               |
 * | ready after waiting on the event loop       | 1, PHP's call then returns at once |
 * | timed out                                   | 0                                  |
 * | the wait was cancelled (kill, throw)        | -1                                 |
 * | another coroutine already waits to read the | -1 with CAT_ELOCKED                |
 * | same descriptor                             |                                    |
 *
 * A PHP stream computes where to put the data before it calls the read
 * operation, so a second reader of the same stream that waited here would
 * write to a stale position of the buffer, or to a freed one after the first
 * reader grew it; it is refused instead, as libcat refuses a second reader of
 * a socket. Writers use their own buffers, several of them may wait.
 *
 * The poll handle of libuv sets O_NONBLOCK, which is shared by every descriptor
 * of the same open file, so the mode before the first wait is kept here and
 * restored after the last one; swow_stream_fd_is_blocking() reports that mode
 * while the descriptor is waited for.
 *
 * stream_select() and Io\Poll watch descriptors without reading or writing them. They
 * register as pollers, which keeps the mode without making the descriptor look busy:
 *
 * | Registration                    | Keeps the mode | Refuses another reader |
 * | swow_stream_fd_wait_begin(read) | yes            | yes                    |
 * | swow_stream_fd_wait_begin(write)| yes            | no                     |
 * | swow_stream_fd_poll_begin()     | yes            | no                     |
 *
 * Without it a pipe that was polled once stayed in non-blocking mode, so the next fread()
 * returned an empty string and the next fwrite() wrote only what the pipe buffer took. */

typedef struct swow_stream_fd_waiter_s {
    cat_queue_t node;
    cat_coroutine_t *coroutine;
    bool closed;
} swow_stream_fd_waiter_t;

typedef struct swow_stream_waiting_fd_s {
    cat_queue_t waiters;
    int flags;
    uint32_t readers;
    uint32_t writers;
    uint32_t pollers;
} swow_stream_waiting_fd_t;

SWOW_API void swow_stream_fd_update_busy_error(void)
{
    cat_update_last_error(CAT_ELOCKED, "Descriptor is already being read by another coroutine");
}

static void swow_stream_waiting_fd_dtor(zval *zv)
{
    efree(Z_PTR_P(zv));
}

static zend_always_inline swow_stream_waiting_fd_t *swow_stream_waiting_fd_find(php_socket_t fd)
{
    if (!SWOW_STREAM_G(hooking_native_socket_ops)) {
        return NULL;
    }
    return (swow_stream_waiting_fd_t *) zend_hash_index_find_ptr(&SWOW_STREAM_G(waiting_fds), (zend_ulong) fd);
}

SWOW_API bool swow_stream_fd_is_being_read(php_socket_t fd)
{
    swow_stream_waiting_fd_t *waiting = swow_stream_waiting_fd_find(fd);
    return waiting != NULL && waiting->readers > 0;
}

SWOW_API bool swow_stream_fd_is_blocking(php_socket_t fd)
{
#ifndef PHP_WIN32
    swow_stream_waiting_fd_t *waiting = swow_stream_waiting_fd_find(fd);
    int flags = waiting != NULL ? waiting->flags : fcntl(fd, F_GETFL);
    return flags != -1 && !(flags & O_NONBLOCK);
#else
    return true;
#endif
}

static swow_stream_waiting_fd_t *swow_stream_waiting_fd_acquire(php_socket_t fd)
{
    swow_stream_waiting_fd_t *waiting = swow_stream_waiting_fd_find(fd);

    if (waiting == NULL) {
        waiting = (swow_stream_waiting_fd_t *) emalloc(sizeof(*waiting));
        cat_queue_init(&waiting->waiters);
#ifndef PHP_WIN32
        waiting->flags = fcntl(fd, F_GETFL);
#else
        waiting->flags = 0;
#endif
        waiting->readers = 0;
        waiting->writers = 0;
        waiting->pollers = 0;
        zend_hash_index_add_new_ptr(&SWOW_STREAM_G(waiting_fds), (zend_ulong) fd, waiting);
    }
#ifndef PHP_WIN32
    else if (waiting->flags == -1) {
        /* the descriptor was closed while it was waited for (see swow_stream_fd_closing())
         * and the number now belongs to another file, whose mode is the one to keep */
        waiting->flags = fcntl(fd, F_GETFL);
    }
#endif

    return waiting;
}

static void swow_stream_waiting_fd_release(php_socket_t fd, swow_stream_waiting_fd_t *waiting)
{
    if (waiting->readers == 0 && waiting->writers == 0 && waiting->pollers == 0) {
#ifndef PHP_WIN32
        if (waiting->flags != -1 && !(waiting->flags & O_NONBLOCK)) {
            int current = fcntl(fd, F_GETFL);
            if (current != -1 && (current & O_NONBLOCK)) {
                (void) fcntl(fd, F_SETFL, current & ~O_NONBLOCK);
            }
        }
#endif
        zend_hash_index_del(&SWOW_STREAM_G(waiting_fds), (zend_ulong) fd);
    }
}

SWOW_API void swow_stream_fd_wait_begin(php_socket_t fd, bool reading)
{
    swow_stream_waiting_fd_t *waiting = swow_stream_waiting_fd_acquire(fd);

    if (reading) {
        waiting->readers++;
    } else {
        waiting->writers++;
    }
}

SWOW_API void swow_stream_fd_wait_end(php_socket_t fd, bool reading)
{
    swow_stream_waiting_fd_t *waiting = swow_stream_waiting_fd_find(fd);

    ZEND_ASSERT(waiting != NULL);
    if (reading) {
        waiting->readers--;
    } else {
        waiting->writers--;
    }
    swow_stream_waiting_fd_release(fd, waiting);
}

/* A stream closes a descriptor that a coroutine may still wait for. The system gives the
 * number to the next file that is opened, and the mode kept for the closed file must not
 * be applied to that one when the stale wait ends. */
SWOW_API void swow_stream_fd_closing(php_socket_t fd)
{
    if (!SWOW_STREAM_G(hooking_native_socket_ops)) {
        return;
    }
    swow_stream_waiting_fd_t *waiting = swow_stream_waiting_fd_find(fd);

    if (waiting != NULL) {
        waiting->flags = -1;
        /* Wake any suspended readers or writers while the stream storage is still alive */
        if (!cat_queue_empty(&waiting->waiters)) {
            swow_stream_fd_waiter_t *waiter;
            waiting->pollers++;
            while ((waiter = cat_queue_front_data(&waiting->waiters, swow_stream_fd_waiter_t, node)) != NULL) {
                cat_queue_remove(&waiter->node);
                cat_queue_init(&waiter->node);
                waiter->closed = true;
                if (waiter->coroutine != CAT_COROUTINE_G(current)) {
                    cat_coroutine_schedule(waiter->coroutine, STREAM, "Stream closing");
                }
            }
            waiting->pollers--;
            swow_stream_waiting_fd_release(fd, waiting);
        }
    }
}

SWOW_API void swow_stream_fd_poll_begin(php_socket_t fd)
{
    swow_stream_waiting_fd_acquire(fd)->pollers++;
}

SWOW_API void swow_stream_fd_poll_end(php_socket_t fd)
{
    swow_stream_waiting_fd_t *waiting = swow_stream_waiting_fd_find(fd);

    ZEND_ASSERT(waiting != NULL);
    waiting->pollers--;
    swow_stream_waiting_fd_release(fd, waiting);
}

SWOW_API int swow_stream_wait_fd_ex(php_socket_t fd, int events, cat_timeout_t timeout, bool exclusive_reader)
{
    bool reading = !(events & POLLOUT);
    cat_msec_t deadline;
    int result;

    if (exclusive_reader && reading && swow_stream_fd_is_being_read(fd)) {
        swow_stream_fd_update_busy_error();
        return -1;
    }
    if (php_pollfd_for_ms(fd, events, 0) != 0) {
        return 1;
    }
    if (timeout == 0) {
        return 0;
    }

    swow_stream_waiting_fd_t *waiting;
    swow_stream_fd_waiter_t waiter;

    swow_stream_fd_wait_begin(fd, reading);
    waiting = swow_stream_waiting_fd_find(fd);
    ZEND_ASSERT(waiting != NULL);
    waiter.coroutine = CAT_COROUTINE_G(current);
    waiter.closed = false;
    cat_queue_push_back(&waiting->waiters, &waiter.node);
    deadline = timeout >= 0 ? cat_time_msec() + (cat_msec_t) timeout : 0;
    for (;;) {
        cat_pollfd_events_t revents;
        /* The callers stand for blocking calls on one descriptor (read, write, recv, send,
         * accept, connect). pcntl_signal() installs its handlers with SA_RESTART by default,
         * so the kernel resumes such a call after a handled signal and PHP never sees EINTR;
         * the wait goes on in the same way. Only select() and poll() are never restarted,
         * and their hooks call cat_poll() themselves. */
        cat_ret_t ret = cat_poll_one_ex(fd, (cat_pollfd_events_t) events, &revents, timeout,
            CAT_POLL_FLAG_RETRY_ON_INTERRUPT);
        if (waiter.closed) {
            cat_update_last_error(CAT_ECANCELED, "Stream has been closed");
            result = -1;
            break;
        }
        if (ret == CAT_RET_NONE) {
            result = 0;
            break;
        }
        if (ret != CAT_RET_OK) {
            result = -1;
            break;
        }
        /* Another coroutine woken by the same event may have taken the data or
         * the buffer space already (through another stream of the descriptor),
         * and the blocking call would then block the thread. Nothing else runs
         * between this check and the call of the caller. */
        if (php_pollfd_for_ms(fd, events, 0) != 0) {
            result = 1;
            break;
        }
        if (timeout >= 0) {
            cat_msec_t now = cat_time_msec();
            if (now >= deadline) {
                result = 0;
                break;
            }
            timeout = (cat_timeout_t) (deadline - now);
        }
    }
    cat_queue_remove(&waiter.node);
    swow_stream_fd_wait_end(fd, reading);

    return result;
}

SWOW_API int swow_stream_wait_fd(php_socket_t fd, int events, cat_timeout_t timeout)
{
    return swow_stream_wait_fd_ex(fd, events, timeout, true);
}
/* }}} */

/* {{{ native socket streams
 * PHP wraps an existing socket with its own stream ops in a few places:
 *
 * | Source                                   | Ops                           |
 * | stream_socket_pair()                     | php_stream_generic_socket_ops |
 * | proc_open() with a ['socket'] descriptor | php_stream_generic_socket_ops |
 * | php://fd/N when N is a socket            | php_stream_socket_ops         |
 *
 * Those ops wait in a blocking poll(), and php_stream_generic_socket_ops is
 * neither exported nor writable, so the streams are adopted one by one: their
 * ops pointer is switched to a copy whose read/write/set_option first wait for
 * readiness on the event loop and then call PHP's own operation. PHP's poll()
 * then returns at once, and the results, warnings and timeout flags stay PHP's.
 * The socket itself is left as it is (it may be shared with other processes),
 * so no O_NONBLOCK is set on it. */

typedef enum swow_stream_native_socket_kind_e {
    SWOW_STREAM_NATIVE_SOCKET_GENERIC,
    SWOW_STREAM_NATIVE_SOCKET_TCP,
    SWOW_STREAM_NATIVE_SOCKET_KIND_COUNT,
} swow_stream_native_socket_kind_t;

static const php_stream_ops *swow_stream_native_socket_ops_original[SWOW_STREAM_NATIVE_SOCKET_KIND_COUNT];
static php_stream_ops swow_stream_native_socket_ops_proxy[SWOW_STREAM_NATIVE_SOCKET_KIND_COUNT];

static zend_always_inline const php_stream_ops *swow_stream_native_socket_original(const php_stream *stream)
{
    return stream->ops == &swow_stream_native_socket_ops_proxy[SWOW_STREAM_NATIVE_SOCKET_GENERIC] ?
        swow_stream_native_socket_ops_original[SWOW_STREAM_NATIVE_SOCKET_GENERIC] :
        swow_stream_native_socket_ops_original[SWOW_STREAM_NATIVE_SOCKET_TCP];
}

/* Returns the socket data when the operation would block in PHP's poll() */
static zend_always_inline php_netstream_data_t *swow_stream_native_socket_blocking_data(const php_stream *stream)
{
    php_netstream_data_t *sock = (php_netstream_data_t *) stream->abstract;

    if (!SWOW_STREAM_G(hooking_native_socket_ops) || sock == NULL || sock->socket == SOCK_ERR || !sock->is_blocked) {
        return NULL;
    }
    return sock;
}

/* 1: ready (or in error, which PHP's operation reports), 0: timed out, -1: the wait was cancelled */
static zend_always_inline int swow_stream_native_socket_wait(const php_netstream_data_t *sock, cat_pollfd_events_t events, cat_timeout_t timeout)
{
    return swow_stream_wait_fd(sock->socket, events, timeout);
}

static ssize_t swow_stream_native_socket_read(php_stream *stream, char *buffer, size_t size)
{
    php_netstream_data_t *sock = swow_stream_native_socket_blocking_data(stream);

    if (sock != NULL) {
#if PHP_VERSION_ID >= 80300
        bool has_buffered_data = stream->has_buffered_data;
#else
        bool has_buffered_data = false;
#endif
        bool zero_timeout = sock->timeout.tv_sec == 0 && sock->timeout.tv_usec == 0;
        /* PHP does not wait in these two cases either */
        if (!has_buffered_data && !zero_timeout) {
            int ready = swow_stream_native_socket_wait(sock, POLLIN, cat_time_tv2to(&sock->timeout));
            if (ready <= 0) {
                /* the same result as php_sockop_read() after a timed out poll() */
                if (ready == 0) {
                    sock->timeout_event = 1;
                } else if (cat_get_last_error_code() == CAT_ELOCKED && !(stream->flags & PHP_STREAM_FLAG_SUPPRESS_ERRORS)) {
                    php_error_docref(NULL, E_NOTICE, "Read of %zu bytes failed with errno=%d %s",
                        size, cat_orig_errno(CAT_ELOCKED), cat_get_last_error_message());
                }
#if PHP_VERSION_ID >= 80100
                return -1;
#else
                return 0;
#endif
            }
        }
#ifdef __sun
        php_socket_t fd = sock->socket;
        int saved_flags = swow_stream_fd_nonblock_begin(fd);
        ssize_t ret = swow_stream_native_socket_original(stream)->read(stream, buffer, size);
        if (sock->socket == fd && sock->is_blocked) {
            swow_stream_fd_nonblock_end(fd, saved_flags);
        }
        return ret;
#endif
    }

    return swow_stream_native_socket_original(stream)->read(stream, buffer, size);
}

/* The size that a send() is sure to queue right after POLLOUT: poll() reports a
 * socket writable once SO_SNDLOWAT bytes are free. Some systems (macOS with
 * AF_UNIX) block in a large send() even with MSG_DONTWAIT, so the write is cut
 * to that size there, and the stream layer writes the rest after another wait.
 * Linux reports 1 and honors MSG_DONTWAIT, nothing is cut there. */
SWOW_API size_t swow_stream_fd_send_limit(php_socket_t fd)
{
#if defined(SO_SNDLOWAT) && !defined(PHP_WIN32)
    int lowat = 0;
    socklen_t len = sizeof(lowat);
    if (getsockopt(fd, SOL_SOCKET, SO_SNDLOWAT, &lowat, &len) == 0 && lowat > 1) {
        return (size_t) lowat;
    }
#endif
    return 0;
}

#ifdef __sun
SWOW_API int swow_stream_fd_nonblock_begin(php_socket_t fd)
{
    int flags = fcntl(fd, F_GETFL);
    if (flags != -1 && !(flags & O_NONBLOCK)) {
        if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0) {
            return flags;
        }
    }
    return -1;
}

SWOW_API void swow_stream_fd_nonblock_end(php_socket_t fd, int saved_flags)
{
    if (saved_flags != -1) {
        int error = errno;
        (void) fcntl(fd, F_SETFL, saved_flags);
        errno = error;
    }
}
#endif

/* A whole day keeps PHP's poll() timeout in the range of an int of milliseconds */
#define SWOW_STREAM_NATIVE_SOCKET_UNLIMITED_SEND_TIMEOUT (60 * 60 * 24)

static ssize_t swow_stream_native_socket_write(php_stream *stream, const char *buffer, size_t length)
{
    php_netstream_data_t *sock = swow_stream_native_socket_blocking_data(stream);
    const php_stream_ops *original = swow_stream_native_socket_original(stream);
    struct timeval timeout;
    ssize_t ret;
    int ready;

    if (sock == NULL) {
        return original->write(stream, buffer, length);
    }

    timeout = sock->timeout;
    ready = swow_stream_native_socket_wait(sock, POLLOUT, cat_time_tv2to(&timeout));
    if (ready < 0) {
        if (cat_get_last_error_code() == CAT_ELOCKED && !(stream->flags & PHP_STREAM_FLAG_SUPPRESS_ERRORS)) {
            php_error_docref(NULL, E_NOTICE, "Send of %zu bytes failed with errno=%d %s",
                length, cat_orig_errno(CAT_ELOCKED), cat_get_last_error_message());
        }
        return -1;
    }
    /*
     * | Our wait  | PHP's timeout          | PHP's send() then                                    |
     * | timed out | 0                      | MSG_DONTWAIT, then a zero poll() reports the timeout |
     * | ready     | unlimited (-1) -> 1 day | MSG_DONTWAIT instead of a send() that blocks until   |
     * |           |                        | everything is queued; the stream layer writes the    |
     * |           |                        | rest, after we waited for the socket again           |
     * | ready     | as it is               | MSG_DONTWAIT already                                 |
     */
    if (ready == 0) {
        sock->timeout.tv_sec = 0;
        sock->timeout.tv_usec = 0;
    } else {
        size_t limit = swow_stream_fd_send_limit(sock->socket);
        if (limit > 0 && length > limit) {
            length = limit;
        }
        if (timeout.tv_sec == -1) {
            sock->timeout.tv_sec = SWOW_STREAM_NATIVE_SOCKET_UNLIMITED_SEND_TIMEOUT;
            sock->timeout.tv_usec = 0;
        }
    }
#ifdef __sun
    php_socket_t fd = sock->socket;
    int saved_flags = swow_stream_fd_nonblock_begin(fd);
#endif
    ret = original->write(stream, buffer, length);
#ifdef __sun
    if (sock->socket == fd && sock->is_blocked) {
        swow_stream_fd_nonblock_end(fd, saved_flags);
    }
#endif
    sock->timeout = timeout;

    return ret;
}

/* as in main/streams/xp_socket.c: Windows has no MSG_DONTWAIT */
#ifndef MSG_DONTWAIT
# define MSG_DONTWAIT 0
#endif

static int swow_stream_native_socket_set_option(php_stream *stream, int option, int value, void *ptrparam)
{
    php_netstream_data_t *sock = (php_netstream_data_t *) stream->abstract;
    const php_stream_ops *original = swow_stream_native_socket_original(stream);

    if (!SWOW_STREAM_G(hooking_native_socket_ops) || sock == NULL || sock->socket == SOCK_ERR) {
        return original->set_option(stream, option, value, ptrparam);
    }

    switch (option) {
        case PHP_STREAM_OPTION_CHECK_LIVENESS: {
            /* the same timeout and the same skip condition as php_sockop_set_option() */
            struct timeval tv;
            bool skip_poll;
            if (value == -1) {
                if (sock->timeout.tv_sec == -1) {
                    tv.tv_sec = SWOW_DEFAULT_SOCKET_TIMEOUT;
                    tv.tv_usec = 0;
                } else {
                    tv = sock->timeout;
                }
            } else {
                tv.tv_sec = value;
                tv.tv_usec = 0;
            }
            skip_poll = value == 0 &&
#ifdef PHP_STREAM_FLAG_NO_IO
                !(stream->flags & PHP_STREAM_FLAG_NO_IO) &&
#endif
                ((MSG_DONTWAIT != 0) || !sock->is_blocked);
            if (!skip_poll && cat_time_tv2to(&tv) != 0) {
                /* a poll() that times out leaves the stream alive */
                if (swow_stream_native_socket_wait(sock, POLLIN | POLLPRI, cat_time_tv2to(&tv)) <= 0) {
                    return PHP_STREAM_OPTION_RETURN_OK;
                }
            }
#ifdef __sun
            if (sock->is_blocked) {
                php_socket_t fd = sock->socket;
                int saved_flags = swow_stream_fd_nonblock_begin(fd);
                int ret = original->set_option(stream, option, value, ptrparam);
                if (sock->socket == fd && sock->is_blocked) {
                    swow_stream_fd_nonblock_end(fd, saved_flags);
                }
                return ret;
            }
#endif
            break;
        }
        case PHP_STREAM_OPTION_XPORT_API: {
            /* stream_socket_recvfrom() and stream_socket_sendto() call recvfrom()
             * and sendto() on a blocking socket without any timeout */
            php_stream_xport_param *xparam = (php_stream_xport_param *) ptrparam;
            if (sock->is_blocked) {
                if (xparam->op == STREAM_XPORT_OP_RECV) {
                    if (swow_stream_native_socket_wait(sock, (xparam->inputs.flags & STREAM_OOB) ? POLLPRI : POLLIN, CAT_TIMEOUT_FOREVER) < 0) {
                        xparam->outputs.returncode = -1;
                        return PHP_STREAM_OPTION_RETURN_OK;
                    }
                } else if (xparam->op == STREAM_XPORT_OP_SEND) {
                    if (swow_stream_native_socket_wait(sock, POLLOUT, CAT_TIMEOUT_FOREVER) < 0) {
                        xparam->outputs.returncode = -1;
                        return PHP_STREAM_OPTION_RETURN_OK;
                    }
                }
            }
            break;
        }
        default:
            break;
    }

    return original->set_option(stream, option, value, ptrparam);
}

static void swow_stream_native_socket_ops_init(swow_stream_native_socket_kind_t kind, const php_stream_ops *original);

SWOW_API void swow_stream_native_socket_adopt(php_stream *stream)
{
    /* php_stream_generic_socket_ops is not exported: its address is taken from the first
     * generic socket stream that comes here (stream_socket_pair(), the socket descriptors of
     * proc_open()). A stream of its own just to read the address would take a resource id,
     * which scripts can see (STDIN would no longer be resource #1). */
    if (swow_stream_native_socket_ops_original[SWOW_STREAM_NATIVE_SOCKET_GENERIC] == NULL &&
        stream->ops != NULL && stream->ops->label != NULL && strcmp(stream->ops->label, "generic_socket") == 0) {
        swow_stream_native_socket_ops_init(SWOW_STREAM_NATIVE_SOCKET_GENERIC, stream->ops);
    }
    for (int kind = 0; kind < SWOW_STREAM_NATIVE_SOCKET_KIND_COUNT; kind++) {
        if (stream->ops == swow_stream_native_socket_ops_original[kind] && stream->ops != NULL) {
            stream->ops = &swow_stream_native_socket_ops_proxy[kind];
            return;
        }
    }
}

SWOW_API void swow_stream_native_socket_adopt_zval(zval *zstream)
{
    php_stream *stream;

    ZVAL_DEREF(zstream);
    if (Z_TYPE_P(zstream) != IS_RESOURCE) {
        return;
    }
    stream = (php_stream *) zend_fetch_resource2(Z_RES_P(zstream), NULL, php_file_le_stream(), php_file_le_pstream());
    if (stream != NULL) {
        swow_stream_native_socket_adopt(stream);
    }
}

static int swow_stream_native_socket_close(php_stream *stream, int close_handle)
{
    php_netstream_data_t *sock = (php_netstream_data_t *) stream->abstract;
    const php_stream_ops *original = swow_stream_native_socket_original(stream);

    if (SWOW_STREAM_G(hooking_native_socket_ops) && close_handle && sock != NULL && sock->socket != SOCK_ERR) {
        swow_stream_fd_closing(sock->socket);
    }

    return original->close(stream, close_handle);
}

static void swow_stream_native_socket_ops_init(swow_stream_native_socket_kind_t kind, const php_stream_ops *original)
{
    /* keep the label, stream_get_meta_data() reports the same stream_type */
    memcpy(&swow_stream_native_socket_ops_proxy[kind], original, sizeof(*original));
    swow_stream_native_socket_ops_proxy[kind].read = swow_stream_native_socket_read;
    swow_stream_native_socket_ops_proxy[kind].write = swow_stream_native_socket_write;
    swow_stream_native_socket_ops_proxy[kind].close = swow_stream_native_socket_close;
    swow_stream_native_socket_ops_proxy[kind].set_option = swow_stream_native_socket_set_option;
    /* set last: other threads (ZTS) use the proxy only after they see the original */
    swow_stream_native_socket_ops_original[kind] = original;
}

static zif_handler PHP_FN(original_stream_socket_pair) = (zif_handler) -1;

static PHP_FUNCTION(swow_stream_socket_pair)
{
    PHP_FN(original_stream_socket_pair)(INTERNAL_FUNCTION_PARAM_PASSTHRU);
    if (Z_TYPE_P(return_value) == IS_ARRAY) {
        zval *zstream;
        ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(return_value), zstream) {
            swow_stream_native_socket_adopt_zval(zstream);
        } ZEND_HASH_FOREACH_END();
    }
}

/* php://fd/N gives a socket php_stream_socket_ops, adopt it after the php wrapper opened it */
static php_stream_wrapper swow_stream_php_wrapper;
static php_stream_wrapper_ops swow_stream_php_wrapper_ops;
static php_stream_wrapper *swow_stream_php_wrapper_original = NULL;

static php_stream *swow_stream_php_wrapper_opener(php_stream_wrapper *wrapper, const char *path, const char *mode,
    int options, zend_string **opened_path, php_stream_context *context STREAMS_DC)
{
    php_stream *stream = swow_stream_php_wrapper_original->wops->stream_opener(
        swow_stream_php_wrapper_original, path, mode, options, opened_path, context STREAMS_REL_CC
    );
    if (stream != NULL) {
        swow_stream_native_socket_adopt(stream);
    }
    return stream;
}

static zend_result swow_stream_php_wrapper_hook(void)
{
    HashTable *wrappers = php_stream_get_url_stream_wrappers_hash_global();
    php_stream_wrapper *original = (php_stream_wrapper *) zend_hash_str_find_ptr(wrappers, ZEND_STRL("php"));

    if (original == NULL || original->wops->stream_opener == NULL) {
        return SUCCESS;
    }
    memcpy(&swow_stream_php_wrapper_ops, original->wops, sizeof(swow_stream_php_wrapper_ops));
    swow_stream_php_wrapper_ops.stream_opener = swow_stream_php_wrapper_opener;
    swow_stream_php_wrapper = *original;
    swow_stream_php_wrapper.wops = &swow_stream_php_wrapper_ops;
    if (php_unregister_url_stream_wrapper("php") != SUCCESS) {
        return FAILURE;
    }
    if (php_register_url_stream_wrapper("php", &swow_stream_php_wrapper) != SUCCESS) {
        (void) php_register_url_stream_wrapper("php", original);
        return FAILURE;
    }
    swow_stream_php_wrapper_original = original;

    return SUCCESS;
}

static void swow_stream_php_wrapper_unhook(void)
{
    if (swow_stream_php_wrapper_original != NULL) {
        (void) php_unregister_url_stream_wrapper("php");
        (void) php_register_url_stream_wrapper("php", swow_stream_php_wrapper_original);
        swow_stream_php_wrapper_original = NULL;
    }
}
/* }}} */

// plain wrapper proxies
static php_stream* swow_plain_files_proxy_stream_opener(
    php_stream_wrapper *wrapper, const char *filename, const char *mode,
    int options, zend_string **opened_path, php_stream_context *context STREAMS_DC) {
    if (!SWOW_STREAM_G(hooking_plain_wrapper)) {
        // we are not hooking plain wrapper ops
        return swow_plain_files_wrapper_sync.wops->stream_opener(
            wrapper, filename, mode, options, opened_path, context STREAMS_REL_CC
        );
    }
    return swow_plain_files_wrapper_async.wops->stream_opener(
        wrapper, filename, mode, options, opened_path, context STREAMS_REL_CC
    );
}

/*
// these two proxies is not used
static int swow_plain_files_proxy_stream_closer(php_stream_wrapper *wrapper, php_stream *stream) {
    if (!SWOW_STREAM_G(hooking_plain_wrapper)) {
        // we are not hooking plain wrapper ops
        return swow_plain_files_wrapper_sync.wops->stream_closer(wrapper, stream);
    }
    return swow_plain_files_wrapper_async.wops->stream_closer(wrapper, stream);
}

static int swow_plain_files_proxy_stream_stat(php_stream_wrapper *wrapper, php_stream *stream,
    php_stream_statbuf *ssb) {
    if (!SWOW_STREAM_G(hooking_plain_wrapper)) {
        // we are not hooking plain wrapper ops
        return swow_plain_files_wrapper_sync.wops->stream_stat(wrapper, stream, ssb);
    }
    return swow_plain_files_wrapper_async.wops->stream_stat(wrapper, stream, ssb);
}
*/

static int swow_plain_files_proxy_url_stat(php_stream_wrapper *wrapper,
    const char *url, int flags, php_stream_statbuf *ssb, php_stream_context *context) {
    if (!SWOW_STREAM_G(hooking_plain_wrapper)) {
        // we are not hooking plain wrapper ops
        return swow_plain_files_wrapper_sync.wops->url_stat(wrapper, url, flags, ssb, context);
    }
    return swow_plain_files_wrapper_async.wops->url_stat(wrapper, url, flags, ssb, context);
}

static php_stream *swow_plain_files_proxy_dir_opener(
    php_stream_wrapper *wrapper, const char *filename, const char *mode,
    int options, zend_string **opened_path, php_stream_context *context STREAMS_DC) {
    if (!SWOW_STREAM_G(hooking_plain_wrapper)) {
        // we are not hooking plain wrapper ops
        return swow_plain_files_wrapper_sync.wops->dir_opener(
            wrapper, filename, mode, options, opened_path, context STREAMS_REL_CC);
    }
    return swow_plain_files_wrapper_async.wops->dir_opener(
        wrapper, filename, mode, options, opened_path, context STREAMS_REL_CC);
}

static int swow_plain_files_proxy_unlink(php_stream_wrapper *wrapper, const char *url, int options,
    php_stream_context *context) {
    if (!SWOW_STREAM_G(hooking_plain_wrapper)) {
        // we are not hooking plain wrapper ops
        return swow_plain_files_wrapper_sync.wops->unlink(wrapper, url, options, context);
    }
    return swow_plain_files_wrapper_async.wops->unlink(wrapper, url, options, context);
}

static int swow_plain_files_proxy_rename(php_stream_wrapper *wrapper, const char *url_from,
    const char *url_to, int options, php_stream_context *context) {
    if (!SWOW_STREAM_G(hooking_plain_wrapper)) {
        // we are not hooking plain wrapper ops
        return swow_plain_files_wrapper_sync.wops->rename(wrapper, url_from, url_to, options, context);
    }
    return swow_plain_files_wrapper_async.wops->rename(wrapper, url_from, url_to, options, context);
}

static int swow_plain_files_proxy_stream_mkdir(php_stream_wrapper *wrapper, const char *url,
    int mode, int options, php_stream_context *context) {
    if (!SWOW_STREAM_G(hooking_plain_wrapper)) {
        // we are not hooking plain wrapper ops
        return swow_plain_files_wrapper_sync.wops->stream_mkdir(wrapper, url, mode, options, context);
    }
    return swow_plain_files_wrapper_async.wops->stream_mkdir(wrapper, url, mode, options, context);
}
static int swow_plain_files_proxy_stream_rmdir(php_stream_wrapper *wrapper, const char *url,
    int options, php_stream_context *context) {
    if (!SWOW_STREAM_G(hooking_plain_wrapper)) {
        // we are not hooking plain wrapper ops
        return swow_plain_files_wrapper_sync.wops->stream_rmdir(wrapper, url, options, context);
    }
    return swow_plain_files_wrapper_async.wops->stream_rmdir(wrapper, url, options, context);
}

static int swow_plain_files_proxy_stream_metadata(php_stream_wrapper *wrapper, const char *url,
    int options, void *value, php_stream_context *context) {
    if (!SWOW_STREAM_G(hooking_plain_wrapper)) {
        // we are not hooking plain wrapper ops
        return swow_plain_files_wrapper_sync.wops->stream_metadata(wrapper, url, options, value, context);
    }
    return swow_plain_files_wrapper_async.wops->stream_metadata(wrapper, url, options, value, context);
}

static php_stream_wrapper_ops swow_plain_files_wrapper_ops_proxy = {
    swow_plain_files_proxy_stream_opener,
    NULL,
    NULL,
    swow_plain_files_proxy_url_stat,
    swow_plain_files_proxy_dir_opener,
    "plainfile",
    swow_plain_files_proxy_unlink,
    swow_plain_files_proxy_rename,
    swow_plain_files_proxy_stream_mkdir,
    swow_plain_files_proxy_stream_rmdir,
    swow_plain_files_proxy_stream_metadata
};

static php_stream_wrapper swow_plain_files_wrapper_proxy = {
    &swow_plain_files_wrapper_ops_proxy,
    NULL,
    0
};

/* {{{ proto int|false stream_socket_sendto(resource stream, string data [, int flags [, string target_addr]])
   Send data to a socket stream.  If target_addr is specified it must be in dotted quad (or [ipv6]) format */
ZEND_BEGIN_ARG_WITH_RETURN_TYPE_MASK_EX(arginfo_swow_stream_socket_sendto, 0, 2, MAY_BE_LONG | MAY_BE_FALSE)
    ZEND_ARG_INFO(0, socket)
    ZEND_ARG_TYPE_INFO(0, data, IS_STRING, 0)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, flags, IS_LONG, 0, "0")
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, address, IS_STRING, 0, "''")
ZEND_END_ARG_INFO()

static PHP_FUNCTION(swow_stream_socket_sendto)
{
    php_stream *stream;
    zval *zstream;
    zend_long flags = 0;
    char *data, *target_addr = NULL;
    size_t datalen, target_addr_len = 0;
    int port;
    cat_sockaddr_union_t sa;
    cat_socklen_t sl = 0;

    ZEND_PARSE_PARAMETERS_START(2, 4)
        Z_PARAM_RESOURCE(zstream)
        Z_PARAM_STRING(data, datalen)
        Z_PARAM_OPTIONAL
        Z_PARAM_LONG(flags)
        Z_PARAM_STRING(target_addr, target_addr_len)
    ZEND_PARSE_PARAMETERS_END();
    php_stream_from_zval(stream, zstream);

    if (target_addr_len) {
        char *host;
        cat_bool_t ret;
        /* parse the address */
        sa.common.sa_family = AF_UNSPEC;
        sl = sizeof(sa);
        host = swow_stream_parse_ip_address_ex(target_addr, target_addr_len, &port, 0, NULL);
        if (host == NULL) {
            php_error_docref(NULL, E_WARNING, "Failed to parse `%s' into a valid network address", target_addr);
            RETURN_FALSE;
        }
        ret = cat_sockaddr_getbyname(&sa.common, &sl, host, strlen(host), port);
        efree(host);
        if (unlikely(!ret)) {
            php_error_docref(NULL, E_WARNING, "Failed to parse `%s' into a valid network address, resaon: %s", target_addr, cat_get_last_error_message());
            RETURN_FALSE;
        }
    }

    RETURN_LONG(php_stream_xport_sendto(stream, data, datalen, (int) flags, target_addr_len ? &sa : NULL, sl));
}
/* }}} */

/* {{{ stream_select related functions */
#if PHP_VERSION_ID < 80700
static int swow_stream_array_to_fd_set(zval *stream_array, fd_set *fds, php_socket_t *max_fd)
{
    HashTable *src_ht;
    zval *elem;
    php_stream *stream;
    int cnt = 0;

    ZVAL_DEREF(stream_array);
    if (Z_TYPE_P(stream_array) != IS_ARRAY) {
        return 0;
    }

    src_ht = zend_array_dup(Z_ARRVAL_P(stream_array));
    ZEND_HASH_FOREACH_VAL(src_ht, elem) {
        /* Temporary int fd is needed for the STREAM data type on windows, passing this_fd directly to php_stream_cast()
            would eventually bring a wrong result on x64. php_stream_cast() casts to int internally, and this will leave
            the higher bits of a SOCKET variable uninitialized on systems with little endian. */
        php_socket_t this_fd;

        ZVAL_DEREF(elem);
        php_stream_from_zval_no_verify(stream, elem);
        if (stream == NULL) {
            continue;
        }
        /* get the fd.
         * NB: Most other code will NOT use the PHP_STREAM_CAST_INTERNAL flag
         * when casting.  It is only used here so that the buffered data warning
         * is not displayed.
         * */
        if (
            SUCCESS == php_stream_cast(
                stream, PHP_STREAM_AS_FD_FOR_SELECT | PHP_STREAM_CAST_INTERNAL, (void *) &this_fd, 1) &&
            this_fd != -1
        ) {

            PHP_SAFE_FD_SET(this_fd, fds);

            if (this_fd > *max_fd) {
                *max_fd = this_fd;
            }
            cnt++;
        }
        if (UNEXPECTED(EG(exception))) {
            zend_array_destroy(src_ht);
            return 0;
        }
    } ZEND_HASH_FOREACH_END();
    zend_array_destroy(src_ht);
    return cnt ? 1 : 0;
}
#endif

static zend_always_inline bool swow_stream_replace_array(zval *target, HashTable *ht)
{
    zval new_val, old;

    ZVAL_ARR(&new_val, ht);
    if (EXPECTED(Z_ISREF_P(target))) {
        zend_reference *ref = Z_REF_P(target);
        if (UNEXPECTED(ZEND_REF_HAS_TYPE_SOURCES(ref)) &&
            UNEXPECTED(!zend_verify_ref_assignable_zval(ref, &new_val, ZEND_ARG_USES_STRICT_TYPES()))) {
            zval_ptr_dtor(&new_val);
            return false;
        }
        target = &ref->val;
    }
    /* Install the new array before destroying the old one so stream_close()
     * callbacks observe the updated reference instead of a half-freed array */
    ZVAL_COPY_VALUE(&old, target);
    ZVAL_COPY_VALUE(target, &new_val);
    zval_ptr_dtor(&old);
    return !EG(exception);
}

#if PHP_VERSION_ID < 80700
static bool swow_stream_array_from_fd_set(zval *raw_stream_array, fd_set *fds)
{
    zval *stream_array = raw_stream_array;
    zval *elem, *dest_elem;
    HashTable *ht;
    php_stream *stream;
    zend_string *key;
    zend_ulong num_ind;

    ZVAL_DEREF(stream_array);
    if (UNEXPECTED(Z_TYPE_P(stream_array) != IS_ARRAY)) {
        return swow_stream_replace_array(raw_stream_array, zend_new_array(0));
    }
    HashTable *src_ht = zend_array_dup(Z_ARRVAL_P(stream_array));
    ht = zend_new_array(zend_hash_num_elements(src_ht));

    ZEND_HASH_FOREACH_KEY_VAL(src_ht, num_ind, key, elem) {
        php_socket_t this_fd;

        ZVAL_DEREF(elem);
        php_stream_from_zval_no_verify(stream, elem);
        if (stream == NULL) {
            continue;
        }
        /* get the fd
         * NB: Most other code will NOT use the PHP_STREAM_CAST_INTERNAL flag
         * when casting.  It is only used here so that the buffered data warning
         * is not displayed.
         */
        if (
            SUCCESS ==
                php_stream_cast(
                    stream, PHP_STREAM_AS_FD_FOR_SELECT | PHP_STREAM_CAST_INTERNAL, (void *) &this_fd, 1) &&
            this_fd != SOCK_ERR
        ) {
            if (UNEXPECTED(EG(exception))) {
                zend_array_destroy(src_ht);
                zend_array_destroy(ht);
                return false;
            }
            if (PHP_SAFE_FD_ISSET(this_fd, fds)) {
                if (!key) {
                    dest_elem = zend_hash_index_update(ht, num_ind, elem);
                } else {
                    dest_elem = zend_hash_update(ht, key, elem);
                }

                zval_add_ref(dest_elem);
                continue;
            }
        }
        if (UNEXPECTED(EG(exception))) {
            zend_array_destroy(src_ht);
            zend_array_destroy(ht);
            return false;
        }
    } ZEND_HASH_FOREACH_END();
    zend_array_destroy(src_ht);

    /* destroy old array and add new one */
    return swow_stream_replace_array(raw_stream_array, ht);
}
#endif

static int swow_stream_array_emulate_read_fd_set(zval *raw_stream_array)
{
    zval *stream_array = raw_stream_array;
    zval *elem, *dest_elem;
    HashTable *ht;
    php_stream *stream;
    int ret = 0;
    zend_ulong num_ind;
    zend_string *key;

    ZVAL_DEREF(stream_array);
    if (Z_TYPE_P(stream_array) != IS_ARRAY) {
        return 0;
    }
    ht = zend_new_array(zend_hash_num_elements(Z_ARRVAL_P(stream_array)));

    ZEND_HASH_FOREACH_KEY_VAL(Z_ARRVAL_P(stream_array), num_ind, key, elem) {
        ZVAL_DEREF(elem);
        php_stream_from_zval_no_verify(stream, elem);
        if (stream == NULL) {
            continue;
        }
        bool readable = (stream->writepos - stream->readpos) > 0;
#ifdef CAT_SSL
        if (!readable && stream->ops->read == swow_stream_read && stream->abstract != NULL) {
            /* A memory BIO may already hold handshake or application records
             * even though the underlying fd no longer reports readability. */
            swow_netstream_data_t *data = (swow_netstream_data_t *) stream->abstract;
            readable = cat_socket_has_buffered_data(&data->socket);
        }
#endif
        if (readable) {
            /* allow readable non-descriptor based streams to participate in stream_select.
             * Non-descriptor streams will only "work" if they have previously buffered the
             * data.  Not ideal, but better than nothing.
             * This branch of code also allows blocking streams with buffered data to
             * operate correctly in stream_select.
             * */
            if (!key) {
                dest_elem = zend_hash_index_update(ht, num_ind, elem);
            } else {
                dest_elem = zend_hash_update(ht, key, elem);
            }
            zval_add_ref(dest_elem);
            ret++;
            continue;
        }
    } ZEND_HASH_FOREACH_END();

    if (ret > 0) {
        /* destroy old array and add new one */
        if (!swow_stream_replace_array(raw_stream_array, ht)) {
            return -1;
        }
    } else {
        zend_array_destroy(ht);
    }

    return ret;
}

PHP_FUNCTION(swow_stream_select_unlimited);

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_MASK_EX(arginfo_swow_stream_select, 0, 4, MAY_BE_LONG|MAY_BE_FALSE)
    ZEND_ARG_TYPE_INFO(1, read, IS_ARRAY, 1)
    ZEND_ARG_TYPE_INFO(1, write, IS_ARRAY, 1)
    ZEND_ARG_TYPE_INFO(1, except, IS_ARRAY, 1)
    ZEND_ARG_TYPE_INFO(0, seconds, IS_LONG, 1)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, microseconds, IS_LONG, 1, "null")
#if PHP_VERSION_ID >= 80600
    ZEND_ARG_INFO_WITH_DEFAULT_VALUE(0, context, "null")
#endif
ZEND_END_ARG_INFO()

PHP_FUNCTION(swow_stream_select)
{
#if PHP_VERSION_ID >= 80700
    PHP_FN(swow_stream_select_unlimited)(INTERNAL_FUNCTION_PARAM_PASSTHRU);
    return;
#else
    zval *r_array, *w_array, *e_array;
    zval *raw_r, *raw_w, *raw_e;
    bool has_r, has_w, has_e;
#if PHP_VERSION_ID >= 80600
    zval *z_context = NULL;
#endif
    struct timeval tv, *tv_p = NULL;
    fd_set rfds, wfds, efds;
    php_socket_t max_fd = 0;
    int retval, sets = 0;
    zend_long sec, usec = 0;
    bool secnull;
#if PHP_VERSION_ID >= 80100
    bool usecnull = 1;
#endif // PHP_VERSION_ID >= 80100
    int set_count, max_set_count = 0;

#if PHP_VERSION_ID >= 80600
    ZEND_PARSE_PARAMETERS_START(4, 6)
#else
    ZEND_PARSE_PARAMETERS_START(4, 5)
#endif
        Z_PARAM_ARRAY_EX2(r_array, 1, 1, 0)
        Z_PARAM_ARRAY_EX2(w_array, 1, 1, 0)
        Z_PARAM_ARRAY_EX2(e_array, 1, 1, 0)
        Z_PARAM_LONG_OR_NULL(sec, secnull)
        Z_PARAM_OPTIONAL
#if PHP_VERSION_ID < 80100
        Z_PARAM_LONG(usec)
#else
        Z_PARAM_LONG_OR_NULL(usec, usecnull)
#endif // PHP_VERSION_ID < 80100
#if PHP_VERSION_ID >= 80600
        Z_PARAM_RESOURCE_OR_NULL(z_context)
#endif
    ZEND_PARSE_PARAMETERS_END();

    raw_r = ZEND_CALL_ARG(execute_data, 1);
    raw_w = ZEND_CALL_ARG(execute_data, 2);
    raw_e = ZEND_CALL_ARG(execute_data, 3);
    has_r = r_array != NULL;
    has_w = w_array != NULL;
    has_e = e_array != NULL;

#if PHP_VERSION_ID >= 80600
    if (z_context != NULL) {
        (void) php_stream_context_from_zval(z_context, 0);
        if (UNEXPECTED(EG(exception))) {
            RETURN_THROWS();
        }
    }
#endif

    FD_ZERO(&rfds);
    FD_ZERO(&wfds);
    FD_ZERO(&efds);

    if (has_r) {
        set_count = swow_stream_array_to_fd_set(raw_r, &rfds, &max_fd);
        if (UNEXPECTED(EG(exception))) {
            RETURN_THROWS();
        }
        if (set_count > max_set_count)
            max_set_count = set_count;
        sets += set_count;
    }

    if (has_w) {
        set_count = swow_stream_array_to_fd_set(raw_w, &wfds, &max_fd);
        if (UNEXPECTED(EG(exception))) {
            RETURN_THROWS();
        }
        if (set_count > max_set_count)
            max_set_count = set_count;
        sets += set_count;
    }

    if (has_e) {
        set_count = swow_stream_array_to_fd_set(raw_e, &efds, &max_fd);
        if (UNEXPECTED(EG(exception))) {
            RETURN_THROWS();
        }
        if (set_count > max_set_count)
            max_set_count = set_count;
        sets += set_count;
    }

    if (!sets) {
        zend_value_error("No stream arrays were passed");
        RETURN_THROWS();
    }

    if (!PHP_SAFE_MAX_FD(max_fd, max_set_count)) {
        RETURN_FALSE;
    }

#if PHP_VERSION_ID >= 80100
    if (secnull && !usecnull && usec != 0) {
        zend_argument_value_error(5, "must be null when argument #4 ($seconds) is null");
        RETURN_THROWS();
    }
#endif // PHP_VERSION_ID >= 80100

    /* If seconds is not set to null, build the timeval, else we wait indefinitely */
    if (!secnull) {

        if (sec < 0) {
            zend_argument_value_error(4, "must be greater than or equal to 0");
            RETURN_THROWS();
        } else if (usec < 0) {
            // there's a bug before b751c24e233945281b08ef15b569a63feb6e0c48
            // here we fixed it
            zend_argument_value_error(5, "must be greater than or equal to 0");
            RETURN_THROWS();
        }

        /* Windows, Solaris and BSD do not like microsecond values which are >= 1 sec */
        tv.tv_sec = (long) (sec + (usec / 1000000));
        tv.tv_usec = (long) (usec % 1000000);
        tv_p = &tv;
    }

    /* slight hack to support buffered data; if there is data sitting in the
     * read buffer of any of the streams in the read array, let's pretend
     * that we selected, but return only the readable sockets */
    if (has_r) {
        retval = swow_stream_array_emulate_read_fd_set(raw_r);
        if (UNEXPECTED(retval < 0)) {
            RETURN_THROWS();
        }
        if (retval > 0) {
            if (has_w && !swow_stream_replace_array(raw_w, zend_new_array(0))) {
                RETURN_THROWS();
            }
            if (has_e && !swow_stream_replace_array(raw_e, zend_new_array(0))) {
                RETURN_THROWS();
            }
            RETURN_LONG(retval);
        }
    }

#ifndef PHP_WIN32
    /* libuv turns O_NONBLOCK on while it polls; the registry restores the mode (it has
     * nothing to restore on Windows). select() rewrites the sets, so keep what was asked. */
    fd_set polled;
    FD_ZERO(&polled);
    for (php_socket_t fd = 0; fd <= max_fd; fd++) {
        if (FD_ISSET(fd, &rfds) || FD_ISSET(fd, &wfds) || FD_ISSET(fd, &efds)) {
            FD_SET(fd, &polled);
            swow_stream_fd_poll_begin(fd);
        }
    }
#endif
    retval = cat_select(max_fd + 1, &rfds, &wfds, &efds, tv_p);
#ifndef PHP_WIN32
    for (php_socket_t fd = 0; fd <= max_fd; fd++) {
        if (FD_ISSET(fd, &polled)) {
            swow_stream_fd_poll_end(fd);
        }
    }
#endif

    if (retval == -1) {
        /* the warning names the system error, and a signal reports EINTR the way
         * the core does */
        errno = cat_orig_errno(cat_get_last_error_code());
        php_error_docref(NULL, E_WARNING, "Unable to select [%d]: %s (max_fd=%d)",
            errno, strerror(errno), max_fd);
        RETURN_FALSE;
    }

    if (has_r && !swow_stream_array_from_fd_set(raw_r, &rfds)) {
        RETURN_THROWS();
    }
    if (has_w && !swow_stream_array_from_fd_set(raw_w, &wfds)) {
        RETURN_THROWS();
    }
    if (has_e && !swow_stream_array_from_fd_set(raw_e, &efds)) {
        RETURN_THROWS();
    }

    RETURN_LONG(retval);
#endif
}
/* }}} */

/* {{{ stream_select_unlimited related functions */

typedef struct swow_stream_pollfd_context_s {
    cat_pollfd_t fds_stacked[8];
    cat_pollfd_t *fds;
    cat_nfds_t nfds;
    uint32_t size;
    php_socket_t max_fd;
} swow_stream_pollfd_context_t;

static void swow_stream_array_to_pollfd_map(zval *stream_array, HashTable *pollfd_map, swow_stream_pollfd_context_t *context, cat_pollfd_events_t event)
{
    HashTable *src_ht;
    zval *stream_zval;
    php_stream *stream;

    ZVAL_DEREF(stream_array);
    if (Z_TYPE_P(stream_array) != IS_ARRAY) {
        return;
    }

    src_ht = zend_array_dup(Z_ARRVAL_P(stream_array));
    ZEND_HASH_FOREACH_VAL(src_ht, stream_zval) {
        /* Temporary int fd is needed for the STREAM data type on windows, passing this_fd directly to php_stream_cast()
            would eventually bring a wrong result on x64. php_stream_cast() casts to int internally, and this will leave
            the higher bits of a SOCKET variable uninitialized on systems with little endian. */
        php_socket_t this_fd;

        ZVAL_DEREF(stream_zval);
        php_stream_from_zval_no_verify(stream, stream_zval);
        if (stream == NULL) {
            continue;
        }
        /* get the fd.
         * NB: Most other code will NOT use the PHP_STREAM_CAST_INTERNAL flag
         * when casting.  It is only used here so that the buffered data warning
         * is not displayed.
         * */
        if (
            SUCCESS == php_stream_cast(
                stream, PHP_STREAM_AS_FD_FOR_SELECT | PHP_STREAM_CAST_INTERNAL, (void *) &this_fd, 1) &&
            this_fd != -1
        ) {
            if (UNEXPECTED(EG(exception))) {
                zend_array_destroy(src_ht);
                return;
            }
            if (this_fd > context->max_fd) {
                context->max_fd = this_fd;
            }
            /* Store 1-based array indices so reallocating context->fds never leaves dangling pointers */
            uintptr_t slot = (uintptr_t) zend_hash_index_find_ptr(pollfd_map, this_fd);
            if (slot == 0) {
                uint32_t index = context->nfds++;
                if (UNEXPECTED(index == context->size)) {
                    context->size += context->size;
                    if (context->fds == context->fds_stacked) {
                        context->fds = (cat_pollfd_t *) emalloc(context->size * sizeof(*context->fds));
                        memcpy(context->fds, context->fds_stacked, index * sizeof(*context->fds));
                    } else {
                        context->fds = (cat_pollfd_t *) erealloc(context->fds, context->size * sizeof(*context->fds));
                    }
                }
                context->fds[index].events = event;
                context->fds[index].fd = this_fd;
                context->fds[index].revents = POLLNONE;
                zend_hash_index_add_ptr(pollfd_map, this_fd, (void *) (uintptr_t) (index + 1));
            } else {
                context->fds[slot - 1].events |= event;
            }
        }
        if (UNEXPECTED(EG(exception))) {
            zend_array_destroy(src_ht);
            return;
        }
    } ZEND_HASH_FOREACH_END();
    zend_array_destroy(src_ht);
}

static bool swow_stream_array_from_pollfd_map(zval *raw_stream_array, HashTable *pollfd_map, const swow_stream_pollfd_context_t *context, cat_pollfd_events_t event)
{
    zval *stream_array = raw_stream_array;
    HashTable *new_stream_array;
    zval *stream_zval, *dest_stream_zval;
    php_stream *stream;
    zend_string *string_key;
    zend_ulong index_key;

    ZVAL_DEREF(stream_array);
    if (UNEXPECTED(Z_TYPE_P(stream_array) != IS_ARRAY)) {
        return swow_stream_replace_array(raw_stream_array, zend_new_array(0));
    }
    HashTable *src_ht = zend_array_dup(Z_ARRVAL_P(stream_array));
    new_stream_array = zend_new_array(zend_hash_num_elements(src_ht));

    ZEND_HASH_FOREACH_KEY_VAL(src_ht, index_key, string_key, stream_zval) {
        php_socket_t this_fd;

        ZVAL_DEREF(stream_zval);
        php_stream_from_zval_no_verify(stream, stream_zval);
        if (stream == NULL) {
            continue;
        }
        /* get the fd
         * NB: Most other code will NOT use the PHP_STREAM_CAST_INTERNAL flag
         * when casting.  It is only used here so that the buffered data warning
         * is not displayed.
         */
        if (
            SUCCESS ==
                php_stream_cast(
                    stream, PHP_STREAM_AS_FD_FOR_SELECT | PHP_STREAM_CAST_INTERNAL, (void *) &this_fd, 1) &&
            this_fd != SOCK_ERR
        ) {
            if (UNEXPECTED(EG(exception))) {
                zend_array_destroy(src_ht);
                zend_array_destroy(new_stream_array);
                return false;
            }
            uintptr_t slot = (uintptr_t) zend_hash_index_find_ptr(pollfd_map, this_fd);
            if (UNEXPECTED(slot == 0)) {
                continue;
            }
            const cat_pollfd_t *pollfd = &context->fds[slot - 1];
            if ((pollfd->revents & event) != 0) {
                if (!string_key) {
                    dest_stream_zval = zend_hash_index_update(new_stream_array, index_key, stream_zval);
                } else {
                    dest_stream_zval = zend_hash_update(new_stream_array, string_key, stream_zval);
                }
                zval_add_ref(dest_stream_zval);
                continue;
            }
        }
        if (UNEXPECTED(EG(exception))) {
            zend_array_destroy(src_ht);
            zend_array_destroy(new_stream_array);
            return false;
        }
    } ZEND_HASH_FOREACH_END();
    zend_array_destroy(src_ht);

    /* destroy old array and add new one */
    return swow_stream_replace_array(raw_stream_array, new_stream_array);
}

#define arginfo_swow_stream_select_unlimited arginfo_swow_stream_select

PHP_FUNCTION(swow_stream_select_unlimited)
{
    zval *r_array, *w_array, *e_array;
    zval *raw_r, *raw_w, *raw_e;
    bool has_r, has_w, has_e;
#if PHP_VERSION_ID >= 80600
    zval *z_context = NULL;
#endif
    struct timeval tv, *tv_p = NULL;
    zend_long sec, usec = 0;
    bool secnull;
    bool usecnull = 1;
    int retval;

#if PHP_VERSION_ID >= 80600
    ZEND_PARSE_PARAMETERS_START(4, 6)
#else
    ZEND_PARSE_PARAMETERS_START(4, 5)
#endif
        Z_PARAM_ARRAY_EX2(r_array, 1, 1, 0)
        Z_PARAM_ARRAY_EX2(w_array, 1, 1, 0)
        Z_PARAM_ARRAY_EX2(e_array, 1, 1, 0)
        Z_PARAM_LONG_OR_NULL(sec, secnull)
        Z_PARAM_OPTIONAL
        Z_PARAM_LONG_OR_NULL(usec, usecnull)
#if PHP_VERSION_ID >= 80600
        Z_PARAM_RESOURCE_OR_NULL(z_context)
#endif
    ZEND_PARSE_PARAMETERS_END();

    raw_r = ZEND_CALL_ARG(execute_data, 1);
    raw_w = ZEND_CALL_ARG(execute_data, 2);
    raw_e = ZEND_CALL_ARG(execute_data, 3);
    has_r = r_array != NULL;
    has_w = w_array != NULL;
    has_e = e_array != NULL;

#if PHP_VERSION_ID >= 80600
    if (z_context != NULL) {
        (void) php_stream_context_from_zval(z_context, 0);
        if (UNEXPECTED(EG(exception))) {
            RETURN_THROWS();
        }
    }
#endif

    HashTable _pollfd_map, *pollfd_map = &_pollfd_map;
    swow_stream_pollfd_context_t context;
    context.fds = context.fds_stacked;
    context.nfds = 0;
    context.size = CAT_ARRAY_SIZE(context.fds_stacked);
    context.max_fd = 0;

    zend_hash_init(pollfd_map, 0, NULL, NULL, false);

    if (has_r) {
        swow_stream_array_to_pollfd_map(raw_r, pollfd_map, &context, POLLIN);
        if (UNEXPECTED(EG(exception))) {
            goto _out;
        }
    }
    if (has_w) {
        swow_stream_array_to_pollfd_map(raw_w, pollfd_map, &context, POLLOUT);
        if (UNEXPECTED(EG(exception))) {
            goto _out;
        }
    }
    if (has_e) {
        swow_stream_array_to_pollfd_map(raw_e, pollfd_map, &context, POLLPRI);
        if (UNEXPECTED(EG(exception))) {
            goto _out;
        }
    }

    if (context.nfds == 0) {
        zend_value_error("No stream arrays were passed");
        goto _out;
    }
    ZEND_ASSERT(context.nfds == zend_hash_num_elements(pollfd_map));

    if (secnull && !usecnull && usec != 0) {
        zend_argument_value_error(5, "must be null when argument #4 ($seconds) is null");
        goto _out;
    }

    /* If seconds is not set to null, build the timeval, else we wait indefinitely */
    if (!secnull) {

        if (sec < 0) {
            zend_argument_value_error(4, "must be greater than or equal to 0");
            goto _out;
        } else if (usec < 0) {
            // there's a bug before b751c24e233945281b08ef15b569a63feb6e0c48
            // here we fixed it
            zend_argument_value_error(5, "must be greater than or equal to 0");
            goto _out;
        }

        /* Windows, Solaris and BSD do not like microsecond values which are >= 1 sec */
        tv.tv_sec = (long) (sec + (usec / 1000000));
        tv.tv_usec = (long) (usec % 1000000);
        tv_p = &tv;
    }

    /* slight hack to support buffered data; if there is data sitting in the
     * read buffer of any of the streams in the read array, let's pretend
     * that we selected, but return only the readable sockets */
    if (has_r) {
        retval = swow_stream_array_emulate_read_fd_set(raw_r);
        if (UNEXPECTED(retval < 0)) {
            goto _out;
        }
        if (retval > 0) {
            if (has_w && !swow_stream_replace_array(raw_w, zend_new_array(0))) {
                goto _out;
            }
            if (has_e && !swow_stream_replace_array(raw_e, zend_new_array(0))) {
                goto _out;
            }
            RETVAL_LONG(retval);
            goto _out;
        }
    }

    /* the same descriptor may be listed in several arrays, the registry counts each entry */
    for (cat_nfds_t i = 0; i < context.nfds; i++) {
        swow_stream_fd_poll_begin(context.fds[i].fd);
    }
    retval = cat_poll(context.fds, context.nfds, cat_time_tv2to(tv_p));
    for (cat_nfds_t i = 0; i < context.nfds; i++) {
        swow_stream_fd_poll_end(context.fds[i].fd);
    }

    if (retval >= 0) {
        retval = 0;
        for (cat_nfds_t i = 0; i < context.nfds; i++) {
            const cat_pollfd_t *pfd = &context.fds[i];
            cat_bool_t invalid = (pfd->revents & POLLNVAL) != 0;
#ifndef PHP_WIN32
            if ((pfd->revents & POLLERR) && fcntl(pfd->fd, F_GETFD) == -1 && errno == EBADF) {
                invalid = cat_true;
            }
#endif
            if (UNEXPECTED(invalid)) {
                cat_update_last_error(CAT_EBADF, "Select file descriptor is invalid");
                retval = -1;
                break;
            }
            if ((pfd->events & POLLIN) && (pfd->revents & (POLLIN | POLLHUP | POLLERR))) {
                retval++;
            }
            if ((pfd->events & POLLOUT) && (pfd->revents & (POLLOUT | POLLERR))) {
                retval++;
            }
            if ((pfd->events & POLLPRI) && (pfd->revents & POLLPRI)) {
                retval++;
            }
        }
    }

    if (retval == -1) {
        /* the warning names the system error, and a signal reports EINTR the way
         * the core does */
        errno = cat_orig_errno(cat_get_last_error_code());
        php_error_docref(NULL, E_WARNING, "Unable to select [%d]: %s (max_fd=" PHP_SOCKET_FMT ")",
            errno, strerror(errno), context.max_fd);
        RETVAL_FALSE;
        goto _out;
    }

    if (has_r && !swow_stream_array_from_pollfd_map(raw_r, pollfd_map, &context, POLLIN | POLLHUP | POLLERR)) {
        goto _out;
    }
    if (has_w && !swow_stream_array_from_pollfd_map(raw_w, pollfd_map, &context, POLLOUT | POLLERR)) {
        goto _out;
    }
    if (has_e && !swow_stream_array_from_pollfd_map(raw_e, pollfd_map, &context, POLLPRI)) {
        goto _out;
    }

    RETVAL_LONG(retval);

    _out:
    if (UNEXPECTED(context.fds != context.fds_stacked)) {
        efree(context.fds);
    }
    zend_hash_destroy(pollfd_map);
}
/* }}} */

/* {{{ stream_poll_one related functions */
ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_swow_stream_poll_one, 0, 2, IS_LONG, 0)
    ZEND_ARG_INFO(0, stream)
    ZEND_ARG_TYPE_INFO(0, events, IS_LONG, 0)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, timeout, IS_LONG, 0, "-1")
ZEND_END_ARG_INFO()

PHP_FUNCTION(swow_stream_poll_one)
{
    zval *z_stream;
    php_stream *stream;
    zend_long events;
    zend_long timeout = -1;

    ZEND_PARSE_PARAMETERS_START(2, 3)
        Z_PARAM_RESOURCE(z_stream)
        Z_PARAM_LONG(events)
        Z_PARAM_OPTIONAL
        Z_PARAM_LONG(timeout)
    ZEND_PARSE_PARAMETERS_END();

    php_stream_from_zval(stream, z_stream);

    if (timeout < -1) {
        zend_argument_value_error(3, "must be greater than or equal to -1");
        RETURN_THROWS();
    }
    if (events &~ (POLLIN | POLLOUT | POLLERR | POLLHUP | POLLNVAL)) {
        zend_argument_value_error(2, "must be a valid combination of POLLIN, POLLOUT, POLLERR, POLLHUP, POLLNVAL");
        RETURN_THROWS();
    }

    php_stream_from_zval_no_verify(stream, z_stream);
    if (stream == NULL) {
        RETURN_THROWS();
    }

    if ((events & POLLIN) && (stream->writepos - stream->readpos) > 0) {
        /* allow readable non-descriptor based streams to participate in stream_poll_one.
         * Non-descriptor streams will only "work" if they have previously buffered the
         * data.  Not ideal, but better than nothing.
         * This branch of code also allows blocking streams with buffered data to
         * operate correctly in stream_poll_one.
         * */
        RETURN_LONG(POLLIN);
    }

    /* Temporary int fd is needed for the STREAM data type on windows, passing this_fd directly to php_stream_cast()
        would eventually bring a wrong result on x64. php_stream_cast() casts to int internally, and this will leave
        the higher bits of a SOCKET variable uninitialized on systems with little endian. */
    php_socket_t this_fd;

    /* get the fd.
     * NB: Most other code will NOT use the PHP_STREAM_CAST_INTERNAL flag
     * when casting.  It is only used here so that the buffered data warning
     * is not displayed.
     * */
    if (
        SUCCESS != php_stream_cast(
            stream, PHP_STREAM_AS_FD_FOR_SELECT | PHP_STREAM_CAST_INTERNAL, (void *) &this_fd, 1) ||
        this_fd == -1
    ) {
        zend_argument_value_error(1, "must be a valid stream resource");
        RETURN_THROWS();
    }

    cat_pollfd_events_t revents;
    /* a handled signal does not end this wait: the caller asked for one
     * descriptor and has no result to report for an interrupt */
    cat_ret_t ret = cat_poll_one_ex(this_fd, events, &revents, timeout,
        CAT_POLL_FLAG_RETRY_ON_INTERRUPT);
    if (ret == CAT_RET_ERROR) {
        swow_throw_exception_with_last(spl_ce_RuntimeException);
        RETURN_THROWS();
    }
    if (ret == CAT_RET_NONE) {
        // means timeout
        RETURN_LONG(POLLNONE);
    }
    RETURN_LONG(revents);
}
/* }}} */

static zend_class_entry *socket_ce = (zend_class_entry *) -1;
static zif_handler PHP_FN(original_socket_export_stream) = (zif_handler) -1;

#ifndef PHP_WIN32
typedef int PHP_SOCKET;
#else
typedef SOCKET PHP_SOCKET;
#endif

typedef struct {
    PHP_SOCKET bsd_socket;
    int type;
    int error;
    int blocking;
    zval zstream;
    zend_object std;
} php_socket;

static inline php_socket *socket_from_obj(zend_object *obj)
{
    return (php_socket *)((char *)(obj) - offsetof(php_socket, std));
}

#define Z_SOCKET_P(zv) socket_from_obj(Z_OBJ_P(zv))

#ifdef PHP_WIN32
# define IS_INVALID_SOCKET(a) (a->bsd_socket == INVALID_SOCKET)
#else
# define IS_INVALID_SOCKET(a) (a->bsd_socket < 0)
#endif

#define ENSURE_SOCKET_VALID(php_sock) do { \
    if (IS_INVALID_SOCKET(php_sock)) { \
        zend_argument_error(NULL, 1, "has already been closed"); \
        RETURN_THROWS(); \
    } \
} while (0)

/* hook for socket_export_stream */
static PHP_FUNCTION(swow_socket_export_stream)
{
    zval *zsocket;
    php_socket *socket;
    php_stream *stream = NULL;
    php_netstream_data_t *stream_data;
    const char *protocol = NULL;
    size_t protocollen = 0;
    cat_socket_type_t socket_type = CAT_SOCKET_TYPE_ANY;

    if (zend_parse_parameters(ZEND_NUM_ARGS(), "O", &zsocket, socket_ce) == FAILURE) {
        RETURN_THROWS();
    }

    socket = Z_SOCKET_P(zsocket);
    ENSURE_SOCKET_VALID(socket);

    /* Either we already exported a stream or the socket came from an import,
     * just return the existing stream */
    if (!Z_ISUNDEF(socket->zstream)) {
        RETURN_COPY(&socket->zstream);
    }

    /* Determine if socket is using a protocol with one of the default registered
     * socket stream wrappers */
    if (socket->type == AF_INET || socket->type == AF_INET6) {
        int protoid;
        socklen_t protoidlen = sizeof(protoid);
        getsockopt(socket->bsd_socket, SOL_SOCKET, SO_TYPE, (char *) &protoid, &protoidlen);
        if (protoid == SOCK_STREAM) {
            /* SO_PROTOCOL is not (yet?) supported on OS X, so lets assume it's TCP there */
#ifdef SO_PROTOCOL
            protoidlen = sizeof(protoid);
            getsockopt(socket->bsd_socket, SOL_SOCKET, SO_PROTOCOL, (char *) &protoid, &protoidlen);
            if (protoid == IPPROTO_TCP)
#endif
            {
                protocol = "tcp://";
                protocollen = CAT_STRLEN("tcp://");
                socket_type = CAT_SOCKET_TYPE_TCP;
            }
        } else if (protoid == SOCK_DGRAM) {
            protocol = "udp://";
            protocollen = CAT_STRLEN("udp://");
            socket_type = CAT_SOCKET_TYPE_UDP;
        }
    }
#ifdef CAT_OS_UNIX_LIKE
    else if (socket->type == AF_UNIX) {
        int type;
        socklen_t typelen = sizeof(type);
        getsockopt(socket->bsd_socket, SOL_SOCKET, SO_TYPE, (char *) &type, &typelen);
        if (type == SOCK_STREAM) {
            protocol = "unix://";
            protocollen = CAT_STRLEN("unix://");
            socket_type = CAT_SOCKET_TYPE_UNIX;
        } else if (type == SOCK_DGRAM) {
            protocol = "udg://";
            protocollen = CAT_STRLEN("udg://");
            socket_type = CAT_SOCKET_TYPE_UDG;
        }
    }
#endif

    /* Try to get a stream with the registered sockops for the protocol in use
     * We don't want streams to actually *do* anything though, so don't give it
     * anything apart from the protocol */
    if (protocol != NULL) {
        stream = php_stream_xport_create(protocol, protocollen, 0, 0, NULL, NULL, NULL, NULL, NULL);
    }

    if (stream == NULL) {
        php_error_docref(NULL, E_WARNING, "Failed to create stream");
        RETURN_FALSE;
    }

    stream_data = (php_netstream_data_t *) stream->abstract;
    stream_data->socket = socket->bsd_socket;
    stream_data->is_blocked = socket->blocking;
    stream_data->timeout.tv_sec = SWOW_DEFAULT_SOCKET_TIMEOUT;
    stream_data->timeout.tv_usec = 0;

    // swow logic:
    {
        swow_netstream_data_t *data = (swow_netstream_data_t *) stream->abstract;
        php_socket_t sock = data->sock.socket;
        cat_socket_t *csocket = &data->socket;
        cat_socket_init(csocket);
        csocket = cat_socket_create(csocket, socket_type);
        if (csocket == NULL) {
            goto _error;
        }
#ifdef CAT_OS_UNIX_LIKE
        if (socket_type & CAT_SOCKET_TYPE_FLAG_LOCAL) {
            if (!cat_socket_open_os_fd(csocket, sock)) {
                goto _error;
            }
        } else
#endif
        {
            if (!cat_socket_open_os_socket(csocket, sock)) {
                goto _error;
            }
        }
    }

    php_stream_to_zval(stream, &socket->zstream);
    RETURN_COPY(&socket->zstream);

    _error:
    {
        swow_netstream_data_t *data = (swow_netstream_data_t *) stream->abstract;
        if (cat_socket_is_available(&data->socket)) {
            cat_socket_close(&data->socket);
        }
        stream_data->socket = SOCK_ERR;
        php_stream_close(stream);
    }
    RETURN_FALSE;
}

static const zend_function_entry swow_stream_functions[] = {
    PHP_FENTRY(stream_socket_sendto, PHP_FN(swow_stream_socket_sendto), arginfo_swow_stream_socket_sendto, 0)
    PHP_FENTRY(stream_select, PHP_FN(swow_stream_select), arginfo_swow_stream_select, 0)
    PHP_FENTRY(stream_select_unlimited, PHP_FN(swow_stream_select_unlimited), arginfo_swow_stream_select_unlimited, 0)
    PHP_FENTRY(stream_poll_one, PHP_FN(swow_stream_poll_one), arginfo_swow_stream_poll_one, 0)
    PHP_FE_END
};

int swow_unhook_stream_wrapper(void); // in swow_stream_wrapper.c
int swow_rehook_stream_wrappers(void); // in swow_stream_wrapper.c

// stream initializer / finalizers
zend_result swow_stream_module_init(INIT_FUNC_ARGS)
{
#ifdef CAT_SSL
    SWOW_MODULES_CHECK_PRE_START() {
        "openssl"
    } SWOW_MODULES_CHECK_PRE_END();
#endif

    CAT_GLOBALS_REGISTER(swow_stream);
    cat_queue_init(&SWOW_STREAM_G(persistent_streams));

    REGISTER_LONG_CONSTANT("STREAM_POLLNONE", POLLNONE, CONST_PERSISTENT);
    REGISTER_LONG_CONSTANT("STREAM_POLLIN", POLLIN, CONST_PERSISTENT);
    REGISTER_LONG_CONSTANT("STREAM_POLLPRI", POLLPRI, CONST_PERSISTENT);
    REGISTER_LONG_CONSTANT("STREAM_POLLOUT", POLLOUT, CONST_PERSISTENT);
    REGISTER_LONG_CONSTANT("STREAM_POLLERR", POLLERR, CONST_PERSISTENT);
    REGISTER_LONG_CONSTANT("STREAM_POLLHUP", POLLHUP, CONST_PERSISTENT);
    REGISTER_LONG_CONSTANT("STREAM_POLLNVAL", POLLNVAL, CONST_PERSISTENT);

    if (!swow_hook_internal_functions(swow_stream_functions)) {
        return FAILURE;
    }
    swow_stream_native_socket_ops_init(SWOW_STREAM_NATIVE_SOCKET_TCP, &php_stream_socket_ops);
    (void) swow_hook_internal_function_handler_ex(
        ZEND_STRL("stream_socket_pair"), PHP_FN(swow_stream_socket_pair), &PHP_FN(original_stream_socket_pair)
    );
    socket_ce = (zend_class_entry *) zend_hash_str_find_ptr(CG(class_table), ZEND_STRL("socket"));
    if (socket_ce != NULL) {
        (void) swow_hook_internal_function_handler_ex(
            ZEND_STRL("socket_export_stream"),
            PHP_FN(swow_socket_export_stream),
            &PHP_FN(original_socket_export_stream)
        );
    }
    if (swow_stream_php_wrapper_hook() != SUCCESS) {
        return FAILURE;
    }

    if (swow_stream_xport_register("tcp", swow_stream_socket_factory) != SUCCESS) {
        return FAILURE;
    }
    if (swow_stream_xport_register("udp", swow_stream_socket_factory) != SUCCESS) {
        return FAILURE;
    }
    if (swow_stream_xport_register("pipe", swow_stream_socket_factory) != SUCCESS) {
        return FAILURE;
    }
#ifdef AF_UNIX
    if (swow_stream_xport_register("unix", swow_stream_socket_factory) != SUCCESS) {
        return FAILURE;
    }
    if (swow_stream_xport_register("udg", swow_stream_socket_factory) != SUCCESS) {
        return FAILURE;
    }
#endif
#ifdef CAT_SSL
    php_stream_xport_register("ssl", swow_stream_socket_factory);
# ifdef SWOW_STREAM_HAVE_SSL3
    php_stream_xport_register("sslv3", swow_stream_socket_factory);
# endif
    php_stream_xport_register("tls", swow_stream_socket_factory);
    php_stream_xport_register("tlsv1.0", swow_stream_socket_factory);
    php_stream_xport_register("tlsv1.1", swow_stream_socket_factory);
    php_stream_xport_register("tlsv1.2", swow_stream_socket_factory);
# if OPENSSL_VERSION_NUMBER >= 0x10101000
    php_stream_xport_register("tlsv1.3", swow_stream_socket_factory);
# endif
    php_register_url_stream_wrapper("https", &php_stream_http_wrapper);
    php_register_url_stream_wrapper("ftps", &php_stream_ftp_wrapper);
#endif

    // backup blocking stdio operators (for include/require)
    memcpy(&swow_stream_stdio_ops_sync, &php_stream_stdio_ops, sizeof(php_stream_stdio_ops));
    // hook std ops
    memcpy(&php_stream_stdio_ops, &swow_stream_stdio_ops_proxy, sizeof(php_stream_stdio_ops));
    // prepare tty sockets
    memset(SWOW_STREAM_G(tty_sockets), 0, sizeof(SWOW_STREAM_G(tty_sockets)));

    // backup blocking plain files wrapper
    memcpy(&swow_plain_files_wrapper_sync, &php_plain_files_wrapper, sizeof(php_plain_files_wrapper));
    // hook plain wrapper
    memcpy(&php_plain_files_wrapper, &swow_plain_files_wrapper_proxy, sizeof(php_plain_files_wrapper));
    if ("phar unhook") {
        swow_unhook_stream_wrapper();
    }

    return SUCCESS;
}

zend_result swow_stream_module_shutdown(INIT_FUNC_ARGS)
{
    swow_rehook_stream_wrappers();
    swow_stream_php_wrapper_unhook();
    // unhook plain wrapper
    memcpy(&php_plain_files_wrapper, &swow_plain_files_wrapper_sync, sizeof(php_plain_files_wrapper));
    // unhook std ops
    memcpy(&php_stream_stdio_ops, &swow_stream_stdio_ops_sync, sizeof(php_stream_stdio_ops));

    CAT_GLOBALS_UNREGISTER(swow_stream);

    return SUCCESS;
}

zend_result swow_stream_runtime_init(INIT_FUNC_ARGS)
{
    SWOW_STREAM_G(hooking_stdio_ops) = SWOW_G(ini.async_tty) || SWOW_G(ini.async_file);
    SWOW_STREAM_G(hooking_tty) = SWOW_G(ini.async_tty);
    SWOW_STREAM_G(hooking_plain_wrapper) = SWOW_G(ini.async_file);
    zend_hash_init(&SWOW_STREAM_G(waiting_fds), 8, NULL, swow_stream_waiting_fd_dtor, 0);
    SWOW_STREAM_G(hooking_native_socket_ops) = true;
    // prepare tty sockets (FIXME: Why won't Zend bzero() it when we are in ZTS?)
    memset(SWOW_STREAM_G(tty_sockets), 0, sizeof(SWOW_STREAM_G(tty_sockets)));
    cat_queue_init(&SWOW_STREAM_G(persistent_streams));

    return SUCCESS;
}

zend_result swow_stream_runtime_shutdown(INIT_FUNC_ARGS)
{
    /* PHP releases persistent streams at module shutdown, which is after the request
     * bound event loop is gone, close their sockets here while the loop is still
     * available, otherwise the loop close will fail and they will be closed on a
     * destroyed loop later */
    cat_queue_t *persistent_streams = &SWOW_STREAM_G(persistent_streams);
    swow_netstream_data_t *swow_sock;
    while ((swow_sock = cat_queue_front_data(persistent_streams, swow_netstream_data_t, node)) != NULL) {
        cat_queue_remove(&swow_sock->node);
        swow_sock->persistent = false;
        if (cat_socket_is_available(&swow_sock->socket)) {
            cat_socket_close(&swow_sock->socket);
        }
        swow_sock->sock.socket = SOCK_ERR;
    }

    for (size_t i = 0; i < CAT_ARRAY_SIZE(SWOW_STREAM_G(tty_sockets)); i++) {
        cat_socket_t *socket = SWOW_STREAM_G(tty_sockets)[i];
        if (socket != NULL && socket != INVALID_TTY_SOCKET) {
            cat_socket_close(socket);
        }
    }
    SWOW_STREAM_G(hooking_native_socket_ops) = false;
    zend_hash_destroy(&SWOW_STREAM_G(waiting_fds));
    SWOW_STREAM_G(hooking_plain_wrapper) = false;
    SWOW_STREAM_G(hooking_tty) = false;
    SWOW_STREAM_G(hooking_stdio_ops) = false;

    return SUCCESS;
}
