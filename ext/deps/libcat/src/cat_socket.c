/*
  +--------------------------------------------------------------------------+
  | libcat                                                                   |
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

#include "cat_socket.h"

#include "cat.h"
#include "cat_buffer.h"

#include "cat_event.h"
#include "cat_time.h"
#include "cat_poll.h"

#include "cat_fs.h" /* for sendfile */

#ifdef CAT_IDE_HELPER
#include "uv-common.h"
#else
#include "../deps/libuv/src/uv-common.h"
#endif

#ifdef CAT_OS_UNIX_LIKE
/* for uv__close */
#ifdef CAT_IDE_HELPER
#include "unix/internal.h"
#else
#include "../deps/libuv/src/unix/internal.h"
#endif
/* For EINTR */
#include <errno.h>
/* For syscall recv */
#include <sys/types.h>
#include <sys/socket.h>
/* for sockaddr_un*/
#include <sys/un.h>
#endif /* CAT_OS_UNIX_LIKE */

#ifdef CAT_OS_WIN
#include <winsock2.h>
#endif /* CAT_OS_WIN */

#ifdef __linux__
#define cat_sockaddr_is_linux_abstract_name(path, length) (length > 0 && path[0] == '\0')
#else
#define cat_sockaddr_is_linux_abstract_name(path, length) 0
#endif

#if defined(__APPLE__)
/* Due to a possible kernel bug at least in OS X 10.10 "Yosemite",
 * EPROTOTYPE can be returned while trying to write to a socket that is
 * shutting down. If we retry the write, we should get the expected EPIPE
 * instead. */
#define CAT_SOCKET_RETRY_ON_WRITE_ERROR(errno) (errno == EINTR || errno == EPROTOTYPE)
#else
#define CAT_SOCKET_RETRY_ON_WRITE_ERROR(errno) (errno == EINTR)
#endif /* defined(__APPLE__) */

#define CAT_SOCKET_IS_TRANSIENT_WRITE_ERROR(errno) \
    (errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOBUFS)

#ifdef AF_UNIX
CAT_STATIC_ASSERT(AF_LOCAL == AF_UNIX);
#endif

CAT_API const char* cat_sockaddr_af_get_name(cat_sa_family_t af)
{
    switch (af) {
        case AF_UNSPEC:
            return "UNSPEC";
        case AF_INET:
            return "INET";
        case AF_INET6:
            return "INET6";
        case AF_LOCAL:
            return "LOCAL";
    }
    return "UNKNOWN";
}

CAT_API cat_errno_t cat_sockaddr_get_address_silent(const cat_sockaddr_t *address, cat_socklen_t address_length, char *buffer, size_t *buffer_size)
{
    size_t size = *buffer_size;
    int error;

    /* for failure */
    *buffer_size = 0;
    if (size > 0) {
        buffer[0] = '\0';
    }
    switch (address->sa_family) {
        case AF_INET: {
            error = uv_ip4_name((const cat_sockaddr_in_t *) address, buffer, size);
            if (unlikely(error != 0)) {
                if (error == CAT_ENOSPC) {
                    *buffer_size = CAT_SOCKET_IPV4_BUFFER_SIZE;
                }
                break;
            }
            *buffer_size = strlen(buffer);
            return 0;
        }
        case AF_INET6: {
            error = uv_ip6_name((const cat_sockaddr_in6_t *) address, buffer, size);
            if (unlikely(error != 0)) {
                if (error == CAT_ENOSPC) {
                    *buffer_size = CAT_SOCKET_IPV6_BUFFER_SIZE;
                }
                break;
            }
            *buffer_size = strlen(buffer);
            return 0;
        }
        case AF_LOCAL: {
            const char *path = ((cat_sockaddr_local_t *) address)->sl_path;
            size_t length;

            if (unlikely(address_length < (cat_socklen_t) CAT_SOCKADDR_HEADER_LENGTH)) {
                return CAT_EINVAL;
            }
            length = address_length - CAT_SOCKADDR_HEADER_LENGTH;
            cat_bool_t is_lan = cat_sockaddr_is_linux_abstract_name(path, length);
            if (!is_lan) {
                /* Notice: syscall always add '\0' to the end of path and return length + 1,
                 * but system also allow user pass arg both with '\0' or without '\0'...
                 * so we need to check it real length by strnlen here */
                length = cat_strnlen(path, length);
            }
            /* Notice: we need length + 1 to set '\0' for termination */
            if (unlikely(length + !is_lan > size)) {
                error = CAT_ENOSPC;
                *buffer_size = length + !is_lan;
                break;
            }
            if (length > 0) {
                memcpy(buffer, path, length);
            }
            if (!is_lan) {
                buffer[length] = '\0';
            }
            *buffer_size = length;
            return 0;
        }
        default: {
            return CAT_EAFNOSUPPORT;
        }
    }

    return error;
}

CAT_API int cat_sockaddr_get_port_silent(const cat_sockaddr_t *address)
{
    switch (address->sa_family)
    {
        case AF_INET:
            return ntohs(((const cat_sockaddr_in_t *) address)->sin_port);
        case AF_INET6:
            return ntohs(((const cat_sockaddr_in6_t *) address)->sin6_port);
        case AF_LOCAL:
            return 0;
        default:
            return CAT_EAFNOSUPPORT;
    }
}

CAT_API cat_bool_t cat_sockaddr_get_address(const cat_sockaddr_t *address, cat_socklen_t address_length, char *buffer, size_t *buffer_size)
{
    cat_errno_t error = cat_sockaddr_get_address_silent(address, address_length, buffer, buffer_size);

    if (unlikely(error != 0)) {
        if (error == CAT_EAFNOSUPPORT) {
            cat_update_last_error(CAT_EAFNOSUPPORT, "Socket address family %d is unknown", address->sa_family);
        } else {
            cat_update_last_error_with_reason(error, "Socket convert address to name failed");
        }
        return cat_false;
    }

    return cat_true;
}

CAT_API int cat_sockaddr_get_port(const cat_sockaddr_t *address)
{
    int port = cat_sockaddr_get_port_silent(address);

    if (unlikely(port == CAT_EAFNOSUPPORT)) {
        cat_update_last_error(CAT_EAFNOSUPPORT, "Socket address family %d does not belong to INET", address->sa_family);
        return -1;
    }

    return port;
}

CAT_API cat_bool_t cat_sockaddr_set_port(cat_sockaddr_t *address, int port)
{
    switch (address->sa_family)
    {
        case AF_INET:
            ((cat_sockaddr_in_t *) address)->sin_port = htons((uint16_t)port);
            return cat_true;
        case AF_INET6:
            ((cat_sockaddr_in6_t *) address)->sin6_port = htons((uint16_t)port);
            return cat_true;
        default:
            cat_update_last_error(CAT_EINVAL, "Socket address family %d does not belong to INET", address->sa_family);
    }

    return cat_false;
}

static int cat_sockaddr__getbyname(cat_sockaddr_t *address, cat_socklen_t *address_length, const char *name, size_t name_length, int port)
{
    cat_socklen_t size = address_length != NULL ? *address_length : 0;
    if (unlikely(((int) size) < ((int) sizeof(address->sa_family)))) {
        return CAT_EINVAL;
    }
    cat_sa_family_t af = address->sa_family;
    cat_bool_t unspec = af == AF_UNSPEC;
    int error;

    *address_length = 0;

    if (af == AF_LOCAL) {
        cat_socklen_t real_length;
        cat_bool_t is_lan;

        if (unlikely(name_length >= CAT_SOCKADDR_MAX_PATH)) {
            *address_length = 0;
            return CAT_ENAMETOOLONG;
        }
        is_lan = cat_sockaddr_is_linux_abstract_name(name, name_length);
        real_length = (cat_socklen_t) (CAT_SOCKADDR_HEADER_LENGTH + name_length + !is_lan);
        if (unlikely(real_length > size)) {
            *address_length = (cat_socklen_t) real_length;
            return CAT_ENOSPC;
        }
        address->sa_family = AF_LOCAL;
        if (name_length > 0) {
            memcpy(address->sa_data, name, name_length);
            /* Add the '\0' terminator as much as possible */
            if (!is_lan) {
                address->sa_data[name_length] = '\0';
            }
        }
        *address_length = real_length;

        return 0;
    }

    if (unspec) {
        af = AF_INET; /* try IPV4 first */
    }
    while (1) {
        if (af == AF_INET) {
            *address_length = sizeof(cat_sockaddr_in_t);
            if (unlikely((size_t) size < sizeof(cat_sockaddr_in_t))) {
                error = CAT_ENOSPC;
            } else {
                error = uv_ip4_addr(name, port, (cat_sockaddr_in_t *) address);
                if (error == CAT_EINVAL && unspec) {
                    af = AF_INET6;
                    continue; /* try IPV6 again */
                }
            }
        } else if (af == AF_INET6) {
            *address_length = sizeof(cat_sockaddr_in6_t);
            if (unlikely((size_t) size < sizeof(cat_sockaddr_in6_t))) {
                error = CAT_ENOSPC;
            } else {
                error = uv_ip6_addr(name, port, (cat_sockaddr_in6_t *) address);
            }
        } else {
            error = CAT_EAFNOSUPPORT;
        }
        break;
    }

    if (error != 0) { /* may need DNS resolve */
        return error;
    }
    if (unspec) {
        address->sa_family = af;
    }

    return 0;
}

CAT_API cat_bool_t cat_sockaddr_getbyname(cat_sockaddr_t *address, cat_socklen_t *address_length, const char *name, size_t name_length, int port)
{
    int error;

    error = cat_sockaddr__getbyname(address, address_length, name, name_length, port);

    if (unlikely(error != 0)) {
        cat_update_last_error_with_reason(error, "Socket get address by name failed");
        return cat_false;
    }

    return cat_true;
}

static cat_always_inline void cat_sockaddr_zero_name(char *name, size_t *name_length, int *port)
{
    if (likely(name != NULL && name_length != NULL)) {
        if (*name_length > 0) {
            name[0] = '\0';
        }
        *name_length = 0;
    }
    if (port != NULL) {
        *port = 0;
    }
}

CAT_API cat_errno_t cat_sockaddr_to_name_silent(const cat_sockaddr_t *address, cat_socklen_t address_length, char *name, size_t *name_length, int *port)
{
    cat_errno_t ret = 0;

    if (address_length > 0) {
        if (likely(name != NULL && name_length != NULL)) {
            ret = cat_sockaddr_get_address_silent(address, address_length, name, name_length);
        }
        if (port != NULL) {
            *port = cat_sockaddr_get_port_silent(address);
        }
    } else {
        cat_sockaddr_zero_name(name, name_length, port);
    }

    return ret;
}

CAT_API cat_bool_t cat_sockaddr_to_name(const cat_sockaddr_t *address, cat_socklen_t address_length, char *name, size_t *name_length, int *port)
{
    cat_bool_t ret = cat_true;

    if (address_length > 0) {
        if (likely(name != NULL && name_length != NULL)) {
            ret = cat_sockaddr_get_address(address, address_length, name, name_length);
        }
        if (port != NULL) {
            *port = cat_sockaddr_get_port(address);
        }
    } else {
        cat_sockaddr_zero_name(name, name_length, port);
    }

    return ret;
}

CAT_API int cat_sockaddr_copy(cat_sockaddr_t *to, cat_socklen_t *to_length, const cat_sockaddr_t *from, cat_socklen_t from_length)
{
    int error = CAT_EINVAL;

    if (to != NULL && to_length != NULL) {
        if (unlikely(*to_length < from_length)) {
            /* ENOSPC, do not copy (meaningless) */
            if (likely((size_t) (*to_length) >= cat_offsize_of(cat_sockaddr_t, sa_family))) {
                to->sa_family = from->sa_family;
            } // else is impossible?
            error = CAT_ENOSPC;
        } else {
            memcpy(to, from, from_length);
            error = 0;
        }
    }
    if (to_length != NULL) {
        *to_length = from_length;
    }

    return error;
}

CAT_API cat_errno_t cat_sockaddr_check_silent(const cat_sockaddr_t *address, cat_socklen_t address_length)
{
    cat_socklen_t min_length;

    switch (address->sa_family) {
        case AF_INET:
            min_length = sizeof(cat_sockaddr_in_t);
            break;
        case AF_INET6:
            min_length = sizeof(cat_sockaddr_in6_t);
            break;
        case AF_LOCAL:
            min_length = offsetof(cat_sockaddr_local_t, sl_path);
            break;
        default:
            return CAT_EAFNOSUPPORT;
    }
    if (unlikely(address_length < min_length)) {
        return CAT_EINVAL;
    }

    return 0;
}

CAT_API cat_bool_t cat_sockaddr_check(const cat_sockaddr_t *address, cat_socklen_t address_length)
{
    cat_socklen_t min_length;

    switch (address->sa_family) {
        case AF_INET:
            min_length = sizeof(cat_sockaddr_in_t);
            break;
        case AF_INET6:
            min_length = sizeof(cat_sockaddr_in6_t);
            break;
        case AF_LOCAL:
            min_length = offsetof(cat_sockaddr_local_t, sl_path);
            break;
        default:
            cat_update_last_error(CAT_EAFNOSUPPORT, "Socket address family %d is not supported", address->sa_family);
            return cat_false;
    }
    if (unlikely(address_length < min_length)) {
        cat_update_last_error(
            CAT_EINVAL, "Socket address length is too short, "
            "at least " CAT_SOCKLEN_FMT " bytes needed, but got " CAT_SOCKLEN_FMT,
            min_length, address_length
        );
        return cat_false;
    }

    return cat_true;
}

CAT_API CAT_GLOBALS_DECLARE(cat_socket);

static const cat_socket_timeout_options_t cat_socket_default_global_timeout_options = {
    CAT_TIMEOUT_FOREVER,
    CAT_TIMEOUT_FOREVER,
    CAT_TIMEOUT_FOREVER,
    CAT_TIMEOUT_FOREVER,
    CAT_TIMEOUT_FOREVER,
    CAT_TIMEOUT_FOREVER,
};

CAT_STATIC_ASSERT(6 == CAT_SOCKET_TIMEOUT_OPTIONS_COUNT);

static const cat_socket_timeout_options_t cat_socket_default_timeout_options = {
    CAT_SOCKET_TIMEOUT_STORAGE_DEFAULT,
    CAT_SOCKET_TIMEOUT_STORAGE_DEFAULT,
    CAT_SOCKET_TIMEOUT_STORAGE_DEFAULT,
    CAT_SOCKET_TIMEOUT_STORAGE_DEFAULT,
    CAT_SOCKET_TIMEOUT_STORAGE_DEFAULT,
    CAT_SOCKET_TIMEOUT_STORAGE_DEFAULT,
};

CAT_STATIC_ASSERT(6 == CAT_SOCKET_TIMEOUT_OPTIONS_COUNT);

static cat_ret_t cat_socket_poll_one_emulate(cat_os_socket_t fd, cat_pollfd_events_t events, cat_pollfd_events_t *revents);
static int cat_socket_poll_emulate(cat_pollfd_t *fds, cat_nfds_t nfds);
static cat_poll_one_emulate_t original_cat_poll_one_emulate;
static cat_poll_emulate_t original_cat_poll_emulate;

CAT_API cat_bool_t cat_socket_module_init(void)
{
    CAT_GLOBALS_REGISTER(cat_socket);

    original_cat_poll_one_emulate = cat_poll_one_emulate;
    original_cat_poll_emulate = cat_poll_emulate;
    cat_poll_one_emulate = cat_socket_poll_one_emulate;
    cat_poll_emulate = cat_socket_poll_emulate;

    return cat_true;
}

CAT_API cat_bool_t cat_socket_module_shutdown(void)
{
    CAT_GLOBALS_UNREGISTER(cat_socket);
    return cat_true;
}

#ifdef CAT_OS_UNIX_LIKE
#define CAT_SOCKET_MAX_INLINE_READS 32
#endif

CAT_API cat_bool_t cat_socket_runtime_init(void)
{
    CAT_SOCKET_G(last_id) = 0;

    memset(&CAT_SOCKET_G(options), 0, sizeof(CAT_SOCKET_G(options)));
    CAT_SOCKET_G(options.timeout) = cat_socket_default_global_timeout_options;
    CAT_SOCKET_G(options.tcp_keepalive_delay) = 60;

    RB_INIT(&CAT_SOCKET_G(internal_tree));
#ifdef CAT_OS_UNIX_LIKE
    CAT_SOCKET_G(inline_read_round) = 0;
    CAT_SOCKET_G(inline_read_count) = 0;
#endif

    return cat_true;
}

static cat_never_inline const char *cat_socket_get_error_from_flags(cat_errno_t *error, cat_socket_flags_t flags)
{
    if (flags & CAT_SOCKET_FLAG_UNRECOVERABLE_ERROR) {
        return "Socket has been broken due to unrecoverable IO error";
    } else if (flags & CAT_SOCKET_FLAG_CLOSED) {
        return "Socket has been closed";
    } else {
        *error = CAT_EMISUSE;
        return "Socket has not been constructed";
    }
}

#define CAT_SOCKET_INTERNAL_GETTER_SILENT(_socket, _socket_i, _failure) \
    cat_socket_internal_t *_socket_i = _socket->internal;\
    do { if (_socket_i == NULL) { \
        cat_errno_t error = CAT_EBADF; (void) error; \
        _failure; \
    }} while (0)

#define CAT_SOCKET_INTERNAL_GETTER(_socket, _socket_i, _failure) \
        CAT_SOCKET_INTERNAL_GETTER_SILENT(_socket, _socket_i, { \
            const char *error_message = cat_socket_get_error_from_flags(&error, _socket->flags); \
            cat_update_last_error(error, "%s", error_message); \
            _failure; \
        })

static cat_always_inline cat_socket_io_flags_t cat_socket_internal_get_io_flags(const cat_socket_internal_t *socket_i)
{
#ifdef CAT_SSL
    if (socket_i->ssl != NULL && !(socket_i->io_flags & ~CAT_SOCKET_IO_FLAG_RDWR) &&
        socket_i->context.io.read.owner != NULL) {
        return socket_i->io_flags | CAT_SOCKET_IO_FLAG_READ;
    }
#endif
    return socket_i->io_flags;
}

#define CAT_SOCKET_INTERNAL_CHECK_IO_SILENT(_socket, _socket_i, _io_flags, _failure) do { \
    if (unlikely(cat_socket_internal_get_io_flags(_socket_i) & (_io_flags))) { \
        cat_errno_t error = CAT_ELOCKED; \
        _failure; \
    } \
} while (0)

#define CAT_SOCKET_INTERNAL_GETTER_WITH_IO_SILENT(_socket, _socket_i, _io_flags, _failure) \
    CAT_SOCKET_INTERNAL_GETTER_SILENT(_socket, _socket_i, _failure); \
    CAT_SOCKET_INTERNAL_CHECK_IO_SILENT(_socket, _socket_i, _io_flags, _failure)

#define CAT_SOCKET_INTERNAL_CHECK_IO(_socket, _socket_i, _io_flags, _failure) \
    CAT_SOCKET_INTERNAL_CHECK_IO_SILENT(_socket, _socket_i, _io_flags, { \
        cat_update_last_error( \
            error, "Socket is %s now, unable to %s", \
            cat_socket_io_state_naming(cat_socket_internal_get_io_flags(_socket_i)), \
            cat_socket_io_state_name(_io_flags) \
        ); \
        _failure; \
    })

#define CAT_SOCKET_INTERNAL_GETTER_WITH_IO(_socket, _socket_i, _io_flags, _failure) \
    CAT_SOCKET_INTERNAL_GETTER(_socket, _socket_i, _failure); \
    CAT_SOCKET_INTERNAL_CHECK_IO(_socket, _socket_i, _io_flags, _failure)

#define CAT_SOCKET_INTERNAL_FD_GETTER_SILENT(_socket_i, _fd, _failure) \
    cat_socket_fd_t _fd = cat_socket_internal_get_fd_fast(socket_i); \
    do { if (unlikely(_fd == CAT_SOCKET_INVALID_FD)) { \
        _failure; \
    }} while (0)

#define CAT_SOCKET_INTERNAL_FD_GETTER(_socket_i, _fd, _failure) \
        CAT_SOCKET_INTERNAL_FD_GETTER_SILENT(_socket_i, _fd, { \
            cat_update_last_error(CAT_EBADF, "Socket file descriptor is bad"); \
            _failure; \
        })

static cat_always_inline cat_bool_t cat_socket_internal_is_established(cat_socket_internal_t *socket_i)
{
    if (!(socket_i->flags & CAT_SOCKET_INTERNAL_FLAG_ESTABLISHED)) {
        return cat_false;
    }
#ifdef CAT_SSL
    if (socket_i->ssl != NULL && !cat_ssl_is_established(socket_i->ssl)) {
        return cat_false;
    }
#endif

    return cat_true;
}

static cat_always_inline cat_bool_t cat_socket_internal_is_connecting(const cat_socket_internal_t *socket_i)
{
    return socket_i->u.handle.data != NULL;
}

#define CAT_SOCKET_INTERNAL_ESTABLISHED_ONLY_SILENT(_socket_i, _failure) do { \
    if (unlikely(!cat_socket_internal_is_established(_socket_i))) { \
        cat_errno_t error = cat_socket_internal_is_connecting(_socket_i) ? CAT_EAGAIN : CAT_ENOTCONN; \
        _failure; \
    } \
} while (0)

#define CAT_SOCKET_INTERNAL_ESTABLISHED_ONLY(_socket_i, _failure) \
        CAT_SOCKET_INTERNAL_ESTABLISHED_ONLY_SILENT(_socket_i, { \
            cat_update_last_error(error, "Socket has not been established"); \
            _failure; \
        })

#define CAT_SOCKET_INTERNAL_ESTABLISHED_ONCE(_socket_i, _failure) do { \
    if (cat_socket_internal_is_established(_socket_i)) { \
        cat_update_last_error(CAT_EISCONN, "Socket has been established"); \
        _failure; \
    } \
} while (0)

#define CAT_SOCKET_INTERNAL_WHICH_ONLY(_socket_i, _flags, _errstr, _failure) do { \
    if (!(_socket_i->type & (_flags))) { \
        cat_update_last_error(CAT_EMISUSE, _errstr); \
        _failure; \
    } \
} while (0)

#define CAT_SOCKET_INTERNAL_INET_STREAM_ONLY(_socket_i, _failure) \
    CAT_SOCKET_INTERNAL_WHICH_ONLY(_socket_i, CAT_SOCKET_TYPE_FLAG_STREAM | CAT_SOCKET_TYPE_FLAG_INET, "Socket should be type of inet stream", _failure);

/* TCP and UDP share INET, and TCP and PIPE share STREAM; match the whole protocol type. */
#define CAT_SOCKET_INTERNAL_TYPE_ONLY(_socket_i, _type, _errstr, _failure) do { \
    if ((_socket_i->type & (_type)) != (_type)) { \
        cat_update_last_error(CAT_EMISUSE, _errstr); \
        _failure; \
    } \
} while (0)

#define CAT_SOCKET_INTERNAL_TCP_ONLY(_socket_i, _failure) \
    CAT_SOCKET_INTERNAL_TYPE_ONLY(_socket_i, CAT_SOCKET_TYPE_TCP, "Socket is not of type TCP", _failure)

#define CAT_SOCKET_INTERNAL_UDP_ONLY(_socket_i, _failure) \
    CAT_SOCKET_INTERNAL_TYPE_ONLY(_socket_i, CAT_SOCKET_TYPE_UDP, "Socket is not of type UDP", _failure)

#define CAT_SOCKET_INTERNAL_WHICH_SIDE_ONLY(_socket_i, _name, _errstr, _failure) do { \
    if (!(_socket_i->flags & CAT_SOCKET_INTERNAL_FLAG_##_name)) { \
        cat_update_last_error(CAT_EMISUSE, _errstr); \
        _failure; \
    } \
} while (0)

#define CAT_SOCKET_INTERNAL_SERVER_ONLY(_socket_i, _failure) \
        CAT_SOCKET_INTERNAL_WHICH_SIDE_ONLY(_socket_i, SERVER, "Socket is not listening for connections", _failure)

#define CAT_SOCKET_CHECK_INPUT_ADDRESS(_address, _address_length, failure) do { \
    if (_address != NULL && _address_length > 0) { \
        if (unlikely(!cat_sockaddr_check(_address, _address_length))) { \
            failure; \
        } \
    } \
} while (0)

#define CAT_SOCKET_CHECK_INPUT_ADDRESS_SILENT(_address, _address_length, failure) do { \
    if (_address != NULL && _address_length > 0) { \
        cat_errno_t error = cat_sockaddr_check_silent(_address, _address_length); \
        if (unlikely(error != 0)) { \
            failure; \
        } \
    } \
} while (0)

#define CAT_SOCKET_CHECK_INPUT_ADDRESS_REQUIRED(_address, _address_length, failure) do { \
    if (_address == NULL || _address_length == 0) { \
        cat_update_last_error(CAT_EINVAL, "Socket input address can not be empty"); \
        failure; \
    } \
    if (unlikely(!cat_sockaddr_check(_address, _address_length))) { \
        failure; \
    } \
} while (0)

static cat_always_inline cat_socket_fd_t cat_socket_internal_get_fd_fast(const cat_socket_internal_t *socket_i);

static cat_always_inline void cat_socket_internal_close(cat_socket_internal_t *socket_i, cat_socket_t *socket, cat_bool_t unrecoverable_error);

static CAT_COLD void cat_socket_internal_unrecoverable_io_error(cat_socket_internal_t *socket_i);
static void cat_socket_close_callback(uv_handle_t *handle);
#ifdef CAT_SSL
static cat_always_inline void cat_socket_internal_ssl_recoverability_check(cat_socket_internal_t *socket_i);
static cat_bool_t cat_socket_internal_ssl_flush_control(
    cat_socket_internal_t *socket_i, cat_timeout_t timeout, cat_bool_t blocked);
static cat_bool_t cat_socket_internal_write_raw(
    cat_socket_internal_t *socket_i,
    const cat_socket_write_vector_t *vector, unsigned int vector_count,
    const cat_sockaddr_t *address, cat_socklen_t address_length,
    cat_socket_t *send_handle, cat_timeout_t timeout);
#endif

static int cat_socket__internal_compare(cat_socket_internal_t* socket_i_1, cat_socket_internal_t* socket_i_2)
{
    cat_socket_fd_t fd_1 = cat_socket_internal_get_fd_fast(socket_i_1);
    cat_socket_fd_t fd_2 = cat_socket_internal_get_fd_fast(socket_i_2);
    if (fd_1 < fd_2) {
        return -1;
    }
    if (fd_1 > fd_2) {
        return 1;
    }
    return 0;
}

RB_GENERATE_STATIC(cat_socket_internal_tree_s,
                   cat_socket_internal_s, tree_entry,
                   cat_socket__internal_compare);

static cat_always_inline cat_timeout_t cat_socket_internal_get_dns_timeout(const cat_socket_internal_t *socket_i);
static cat_always_inline cat_sa_family_t cat_socket_internal_get_af(const cat_socket_internal_t *socket_i);
static int cat_socket_internal_getname(const cat_socket_internal_t *socket_i, cat_sockaddr_t *address, cat_socklen_t *address_length, cat_bool_t is_peer);
static const cat_sockaddr_info_t *cat_socket_internal_getname_fast(cat_socket_internal_t *socket_i, cat_bool_t is_peer, int *error_ptr);

#ifdef CAT_ENABLE_DEBUG_LOG
static cat_bool_t cat_socket_internal_getaddrbyname_detect_whether_io_is_required(
    cat_socket_internal_t *socket_i,
    cat_sockaddr_info_t *address_info,
    const char *name, size_t name_length, int port
)
{
    cat_sockaddr_union_t *address = &address_info->address;
    cat_sa_family_t af = cat_socket_internal_get_af(socket_i);
    int error;

    address->common.sa_family = af;
    address_info->length = sizeof(address_info->address);
    error = cat_sockaddr__getbyname(&address->common, &address_info->length, name, name_length, port);
    if (likely(error == 0)) {
        return cat_false;
    }
    if (unlikely(error != CAT_EINVAL)) {
        return cat_false;
    }
    return cat_true;
}
#endif

static cat_bool_t cat_socket_internal_getaddrbyname(
    cat_socket_internal_t *socket_i,
    cat_sockaddr_info_t *address_info,
    const char *name, size_t name_length, int port,
    cat_bool_t *is_host_name
)
{
    cat_sockaddr_union_t *address = &address_info->address;
    cat_sa_family_t af = cat_socket_internal_get_af(socket_i);
    int error;

    /* for failure */
    if (is_host_name != NULL) {
        *is_host_name = cat_false;
    }

    address->common.sa_family = af;
    address_info->length = sizeof(address_info->address);
    error = cat_sockaddr__getbyname(&address->common, &address_info->length, name, name_length, port);

    if (likely(error == 0)) {
        return cat_true;
    }
    if (unlikely(error != CAT_EINVAL)) {
        cat_update_last_error_with_reason(error, "Socket get address by name failed");
        return cat_false;
    }

    /* try to solve the name */
    do {
        struct addrinfo hints = {0};
        struct addrinfo *response;
        cat_bool_t ret;
        hints.ai_family = af;
        hints.ai_flags = 0;
        if (socket_i->type & CAT_SOCKET_TYPE_FLAG_STREAM) {
            hints.ai_socktype = SOCK_STREAM;
        } else if (socket_i->type & CAT_SOCKET_TYPE_FLAG_DGRAM) {
            hints.ai_socktype = SOCK_DGRAM;
        } else {
            hints.ai_socktype = 0;
        }
        response = cat_dns_getaddrinfo_ex(name, NULL, &hints, cat_socket_internal_get_dns_timeout(socket_i));
        if (unlikely(response == NULL)) {
            break;
        }
        if (is_host_name != NULL) {
            *is_host_name = cat_true;
        }
        memcpy(&address->common, response->ai_addr, response->ai_addrlen);
        cat_dns_freeaddrinfo(response);
        ret = cat_sockaddr_set_port(&address->common, port);
        if (unlikely(!ret)) {
            break;
        }
        switch (address->common.sa_family) {
            case AF_INET:
                address_info->length = sizeof(cat_sockaddr_in_t);
                break;
            case AF_INET6:
                address_info->length = sizeof(cat_sockaddr_in6_t);
                break;
            default:
                CAT_NEVER_HERE("Must be AF_INET/AF_INET6");
        }
        return cat_true;
    } while (0);

    cat_update_last_error_with_previous("Socket get address by name failed");
    return cat_false;
}

static cat_always_inline cat_bool_t cat_socket_internal_can_be_transfer_by_ipc(cat_socket_internal_t *socket_i)
{
    return
            ((socket_i->type & CAT_SOCKET_TYPE_TCP) == CAT_SOCKET_TYPE_TCP) ||
#ifndef CAT_OS_WIN
            ((socket_i->type & CAT_SOCKET_TYPE_PIPE) == CAT_SOCKET_TYPE_PIPE) ||
            ((socket_i->type & CAT_SOCKET_TYPE_UDP) == CAT_SOCKET_TYPE_UDP) ||
            ((socket_i->type & CAT_SOCKET_TYPE_UDG) == CAT_SOCKET_TYPE_UDG) ||
#endif
            0;
}

static cat_always_inline void cat_socket_internal_on_open(cat_socket_internal_t *socket_i, cat_sa_family_t af)
{
    if (unlikely(socket_i->flags & CAT_SOCKET_INTERNAL_FLAG_OPENED)) {
        return;
    }
    socket_i->flags |= CAT_SOCKET_INTERNAL_FLAG_OPENED;
    CAT_LOG_DEBUG(SOCKET, "on_open(fd: " CAT_SOCKET_FD_FMT ")", cat_socket_internal_get_fd_fast(socket_i));
    if ((socket_i->type & CAT_SOCKET_TYPE_TCP) == CAT_SOCKET_TYPE_TCP) {
        if (!(socket_i->option_flags & CAT_SOCKET_OPTION_FLAG_TCP_DELAY)) {
            /* TCP always nodelay by default */
            (void) uv_tcp_nodelay(&socket_i->u.tcp, 1);
        }
        if (socket_i->option_flags & CAT_SOCKET_OPTION_FLAG_TCP_KEEPALIVE) {
            (void) uv_tcp_keepalive(&socket_i->u.tcp, 1, socket_i->options.tcp_keepalive_delay);
        }
    } else if ((socket_i->type & CAT_SOCKET_TYPE_UDP) == CAT_SOCKET_TYPE_UDP) {
        if (socket_i->option_flags & CAT_SOCKET_OPTION_FLAG_UDP_BROADCAST) {
            (void) uv_udp_set_broadcast(&socket_i->u.udp, 1);
        }
    }
    if (af != AF_UNSPEC && (socket_i->type & CAT_SOCKET_TYPE_FLAG_INET)) {
        CAT_ASSERT(af == AF_INET || af == AF_INET6);
        if (af == AF_INET) {
            socket_i->type |= CAT_SOCKET_TYPE_FLAG_IPV4;
        } else if (af == AF_INET6) {
            socket_i->type |= CAT_SOCKET_TYPE_FLAG_IPV6;
        }
    }
}

CAT_API void cat_socket_init(cat_socket_t *socket)
{
    socket->id = CAT_SOCKET_INVALID_ID;
    socket->flags = CAT_SOCKET_FLAG_NONE;
    socket->internal = NULL;
}

static cat_always_inline cat_socket_t *cat_socket_create_impl(cat_socket_t *socket, cat_socket_type_t type)
{
    cat_socket_flags_t flags = CAT_SOCKET_FLAG_NONE;
    cat_socket_internal_t *socket_i = NULL;
    cat_sa_family_t af = AF_UNSPEC;
    size_t socket_i_size;
    int error = CAT_EINVAL;
    /* an uv handle registers itself with the loop, so a creation that fails after that
     * must close it instead of only freeing the memory */
    cat_bool_t handle_inited = cat_false;

    if (socket == NULL) {
        socket = (cat_socket_t *) cat_malloc(sizeof(*socket));
#if CAT_ALLOC_HANDLE_ERRORS
        if (unlikely(socket == NULL)) {
            cat_update_last_error_of_syscall("Malloc for socket failed");
            goto _malloc_error;
        }
#endif
        flags |= CAT_SOCKET_FLAG_ALLOCATED;
    }
#ifndef CAT_DONT_OPTIMIZE
    /* dynamic memory allocation so we can save some space */
    if ((type & CAT_SOCKET_TYPE_TCP) == CAT_SOCKET_TYPE_TCP) {
        socket_i_size = cat_offsize_of(cat_socket_internal_t, u.tcp);
    } else if ((type & CAT_SOCKET_TYPE_UDP) == CAT_SOCKET_TYPE_UDP) {
        socket_i_size = cat_offsize_of(cat_socket_internal_t, u.udp);
    } else if (type & CAT_SOCKET_TYPE_FLAG_LOCAL) {
#ifdef CAT_OS_UNIX_LIKE
        if (type & CAT_SOCKET_TYPE_FLAG_DGRAM) {
            socket_i_size = cat_offsize_of(cat_socket_internal_t, u.udg);
        } else
#endif
        {
            socket_i_size = cat_offsize_of(cat_socket_internal_t, u.pipe);
        }
    } else if ((type & CAT_SOCKET_TYPE_TTY) == CAT_SOCKET_TYPE_TTY) {
        socket_i_size = cat_offsize_of(cat_socket_internal_t, u.tty);
    } else {
        goto _type_error;
    }
    /* u must be the last member */
    CAT_STATIC_ASSERT(cat_offsize_of(cat_socket_internal_t, u) == sizeof(*socket_i));
#else
    socket_i_size = sizeof(*socket_i);
#endif
    socket_i = (cat_socket_internal_t *) cat_malloc(socket_i_size);
#if CAT_ALLOC_HANDLE_ERRORS
    if (unlikely(socket_i == NULL)) {
        cat_update_last_error_of_syscall("Malloc for socket internal failed");
        goto _malloc_internal_error;
    }
#endif
    /* Notice: dump callback may access this even if creation failed,
     * so we must init it here. */
    cat_queue_init(&socket_i->sockets);
    /* the close callback frees these, and it also runs for a creation that fails after
     * the handle was registered */
    socket_i->cache.write_request = NULL;
    socket_i->cache.ipcc_handle_info = NULL;
    socket_i->cache.sockname = NULL;
    socket_i->cache.peername = NULL;
#ifdef CAT_SSL
    socket_i->ssl = NULL;
    socket_i->ssl_peer_name = NULL;
#endif

    /* solve type and get af
     *  Notice: we should create socket without IPV* flag (AF_UNSPEC)
     *  to make sure that sys socket will not be created for now.
     *  (it should be created when accept) */
    if (type & CAT_SOCKET_TYPE_FLAG_IPV4) {
        af = AF_INET;
    } else if (type & CAT_SOCKET_TYPE_FLAG_IPV6) {
        af = AF_INET6;
    } else {
        af = AF_UNSPEC;
    }

    /* init handle */
    if ((type & CAT_SOCKET_TYPE_TCP) == CAT_SOCKET_TYPE_TCP) {
        error = uv_tcp_init_ex(&CAT_EVENT_G(loop), &socket_i->u.tcp, af);
    } else if ((type & CAT_SOCKET_TYPE_UDP) == CAT_SOCKET_TYPE_UDP) {
        error = uv_udp_init_ex(&CAT_EVENT_G(loop), &socket_i->u.udp, af);
    } else if (type & CAT_SOCKET_TYPE_FLAG_LOCAL) {
#ifdef CAT_OS_UNIX_LIKE
        if ((type & CAT_SOCKET_TYPE_UDG) == CAT_SOCKET_TYPE_UDG) {
            if (type & CAT_SOCKET_TYPE_FLAG_IPC) {
                error = CAT_EINVAL;
                goto _init_error;
            }
            socket_i->u.udg.readfd = CAT_SOCKET_INVALID_FD;
            socket_i->u.udg.writefd = CAT_SOCKET_INVALID_FD;
            socket_i->u.udg.write_coroutine = NULL;
        }
        else
#endif
        if (unlikely((type & CAT_SOCKET_TYPE_PIPE) != CAT_SOCKET_TYPE_PIPE)) {
            error = CAT_ENOTSUP;
            goto _init_error;
        }
        error = uv_pipe_init_ex(&CAT_EVENT_G(loop), &socket_i->u.pipe,
            (!!(type & CAT_SOCKET_TYPE_FLAG_IPC) ? UV_PIPE_USE_IPC : 0) |
            (!!(type & CAT_SOCKET_TYPE_FLAG_DGRAM) ? UV_PIPE_DGRAM : 0));
    } else if ((type & CAT_SOCKET_TYPE_TTY) == CAT_SOCKET_TYPE_TTY) {
        /* convert SOCKET to int on Windows */
        cat_os_fd_t os_fd;
        if (type & CAT_SOCKET_TYPE_FLAG_STDIN) {
            os_fd = CAT_STDIN_FILENO;
        } else if (type & CAT_SOCKET_TYPE_FLAG_STDOUT) {
            os_fd = CAT_STDOUT_FILENO;
        } else if (type & CAT_SOCKET_TYPE_FLAG_STDERR) {
            os_fd = CAT_STDERR_FILENO;
        } else {
            os_fd = CAT_OS_INVALID_FD;
        }
        type &= ~(CAT_SOCKET_TYPE_FLAG_STDIN | CAT_SOCKET_TYPE_FLAG_STDOUT | CAT_SOCKET_TYPE_FLAG_STDERR);
        if (os_fd == CAT_STDIN_FILENO) {
            type |= CAT_SOCKET_TYPE_FLAG_STDIN;
        } else if (os_fd == CAT_STDOUT_FILENO) {
            type |= CAT_SOCKET_TYPE_FLAG_STDOUT;
        } else if (os_fd == CAT_STDERR_FILENO) {
            type |= CAT_SOCKET_TYPE_FLAG_STDERR;
        } else {
            os_fd = CAT_OS_INVALID_FD;
        }
        if (unlikely(os_fd == CAT_OS_INVALID_FD)) {
            error = UV_EBADF;
            goto _init_error;
        }
        error = uv_tty_init(&CAT_EVENT_G(loop), &socket_i->u.tty, os_fd, 0);
    }
    if (unlikely(error != 0)) {
        goto _init_error;
    }
    handle_inited = cat_true;

    /* init properties of socket */
    socket->id = ++CAT_SOCKET_G(last_id);
    socket->flags = flags;
    socket->internal = socket_i;

    /* init properties of socket internal */
    socket_i->type = type;
    CAT_REF_INIT(socket_i);
    cat_queue_push_back(&socket_i->sockets, &socket->node);
    socket_i->u.handle.data = NULL;
    socket_i->flags = CAT_SOCKET_INTERNAL_FLAG_NONE;
    socket_i->io_flags = CAT_SOCKET_IO_FLAG_NONE;
    memset(&socket_i->context.io.read, 0, sizeof(socket_i->context.io.read));
    cat_queue_init(&socket_i->context.io.write.coroutines);
    /* part of cache */
    socket_i->cache.fd = CAT_SOCKET_INVALID_FD;
    socket_i->cache.recv_buffer_size = -1;
    socket_i->cache.send_buffer_size = -1;
    /* options */
    socket_i->option_flags = CAT_SOCKET_OPTION_FLAG_NONE;
    socket_i->options.timeout = cat_socket_default_timeout_options;
    socket_i->options.tcp_keepalive_delay = 0;

    if (af != AF_UNSPEC) {
        cat_socket_internal_on_open(socket_i, af);
    }
    // eq to check_establishment()
    if ((type & CAT_SOCKET_TYPE_TTY) == CAT_SOCKET_TYPE_TTY &&
        ((type & CAT_SOCKET_TYPE_FLAG_STDIN) || (type & CAT_SOCKET_TYPE_FLAG_STDOUT) || (type & CAT_SOCKET_TYPE_FLAG_STDERR))) {
        socket_i->flags |= CAT_SOCKET_INTERNAL_FLAG_OPENED | CAT_SOCKET_INTERNAL_FLAG_ESTABLISHED;
    }

    return socket;

    _init_error:
    if (handle_inited) {
        /* a handle that stays registered keeps a node of the loop handle queue pointing
         * at this memory after it is freed */
        uv_close(&socket_i->u.handle, cat_socket_close_callback);
    }
    cat_free(socket_i);
    _type_error:
    cat_update_last_error_with_reason(error, "Socket crate with type %s failed", cat_socket_type_get_name(type));
#if CAT_ALLOC_HANDLE_ERRORS
    _malloc_internal_error:
#endif
    if (flags & CAT_SOCKET_FLAG_ALLOCATED) {
        cat_free(socket);
    }
#if CAT_ALLOC_HANDLE_ERRORS
    _malloc_error:
#endif

    return NULL;
}

CAT_API cat_socket_t *cat_socket_create(cat_socket_t *socket, cat_socket_type_t type)
{
    socket = cat_socket_create_impl(socket, type);

    CAT_LOG_DEBUG(SOCKET, "socket(%s) = " CAT_SOCKET_ID_FMT CAT_LOG_STRERRNO_FMT,
        cat_socket_type_get_name(type),
        socket != NULL ? socket->id : CAT_SOCKET_INVALID_ID,
        CAT_LOG_STRERRNO_C(socket != NULL, cat_get_last_error_code()));

    return socket;
}

CAT_API cat_socket_t *cat_socket_recreate(cat_socket_t *socket, cat_socket_type_t type)
{
    cat_bool_t allocated = socket->flags & CAT_SOCKET_FLAG_ALLOCATED;

    if (cat_socket_is_available(socket) && !cat_socket_close(socket)) {
        return NULL;
    }

    return cat_socket_create(allocated ? NULL : socket, type);
}

static cat_always_inline cat_socket_t *cat_socket_create_from_socket_impl(cat_socket_t *socket, const cat_socket_t *origin_socket)
{
    cat_socket_flag_t flags = CAT_SOCKET_FLAG_NONE;

    /* a closed socket carries no internal, and there is nothing to share then */
    if (unlikely(origin_socket == NULL || origin_socket->internal == NULL)) {
        cat_update_last_error(CAT_EBADF, "Origin socket is not available");
        return NULL;
    }
    if (socket == NULL) {
        socket = (cat_socket_t *) cat_malloc(sizeof(*socket));
#if CAT_ALLOC_HANDLE_ERRORS
        if (unlikely(socket == NULL)) {
            cat_update_last_error_of_syscall("Malloc for socket failed");
            return NULL;
        }
#endif
        flags |= CAT_SOCKET_FLAG_ALLOCATED;
    }
    socket->id = ++CAT_SOCKET_G(last_id);
    socket->flags = (origin_socket->flags & ~CAT_SOCKET_FLAGS_NON_TRANSFERABLE_BITS) | flags;
    socket->internal = origin_socket->internal;
    cat_queue_push_back(&socket->internal->sockets, &socket->node);
    CAT_REF_ADD(socket->internal);

    return socket;
}

CAT_API cat_socket_t *cat_socket_create_from_socket(cat_socket_t *socket, const cat_socket_t *origin_socket)
{
    socket = cat_socket_create_from_socket_impl(socket, origin_socket);

    if (likely(socket != NULL)) {
        CAT_LOG_DEBUG(SOCKET, "socket_create_from_socket(" CAT_SOCKET_ID_FMT ", " CAT_SOCKET_ID_FMT ") = " CAT_SOCKET_ID_FMT,
            socket->id, origin_socket->id, socket->id);
    }

    return socket;
}

static cat_always_inline void cat_socket_internal_on_manual_open(cat_socket_internal_t *socket_i, cat_socket_type_t type)
{
    cat_sa_family_t af = AF_UNSPEC;
    const cat_sockaddr_info_t *address_info = NULL;
    cat_bool_t is_established;

    // detect family and trigger on_open()
    if (type & CAT_SOCKET_TYPE_FLAG_INET) {
        address_info = cat_socket_internal_getname_fast(socket_i, cat_true, NULL);
        if (address_info != NULL) {
            af = address_info->address.common.sa_family;
        } else {
#ifdef SO_DOMAIN
            int domain;
            cat_socklen_t option_len = sizeof(domain);
            if (getsockopt(cat_socket_internal_get_fd_fast(socket_i), SOL_SOCKET, SO_DOMAIN, (char *) &domain, &option_len) == 0) {
                af = (cat_sa_family_t) domain;
            }
#elif defined(CAT_OS_WIN) && defined(SO_PROTOCOL_INFOW)
            WSAPROTOCOL_INFOW protocol_info;
            cat_socklen_t option_len = sizeof(protocol_info);
            if (getsockopt(cat_socket_internal_get_fd_fast(socket_i), SOL_SOCKET, SO_PROTOCOL_INFOW, (char *) &protocol_info, &option_len) == 0) {
                af = (cat_sa_family_t) protocol_info.iAddressFamily;
            }
#endif
            if (af == AF_UNSPEC) {
                cat_sockaddr_union_t local_address;
                cat_socklen_t local_length = sizeof(local_address);
                if (cat_socket_internal_getname(socket_i, &local_address.common, &local_length, cat_false) == 0) {
                    af = local_address.common.sa_family;
                }
            }
        }
    }
    cat_socket_internal_on_open(socket_i, af);

    // check_establishment()
    if (type & CAT_SOCKET_TYPE_FLAG_STREAM) {
        do {
            if ((type & CAT_SOCKET_TYPE_PIPE) == CAT_SOCKET_TYPE_PIPE) {
#ifdef CAT_OS_WIN
                unsigned int flags = socket_i->u.handle.flags & (UV_HANDLE_READABLE | UV_HANDLE_WRITABLE);
                if (flags != 0 && flags != (UV_HANDLE_READABLE | UV_HANDLE_WRITABLE)) {
                    // pipe2() pipe
                    is_established = cat_true;
                    break;
                }
#else
                /* A plain pipe has no peer name. The fd mode can not tell it
                 * apart from a socket pair: some systems report O_RDWR for both
                 * ends of a pipe. A socket answers this option, a pipe does not */
                int type_option;
                cat_socklen_t option_len = sizeof(type_option);
                if (getsockopt(cat_socket_internal_get_fd_fast(socket_i), SOL_SOCKET, SO_TYPE,
                        &type_option, &option_len) != 0) {
                    // pipe2() pipe
                    is_established = cat_true;
                    break;
                }
#endif
            }
            is_established = cat_socket_internal_getname_fast(socket_i, cat_true, NULL) != NULL;
        } while (0);
    } else {
        /* non-connection types */
        is_established = cat_false;
    }
    if (is_established) {
        socket_i->flags |= CAT_SOCKET_INTERNAL_FLAG_ESTABLISHED;
    }
}

static cat_always_inline cat_bool_t cat_socket_open_os_fd_impl(cat_socket_t *socket, cat_os_fd_t os_fd)
{
    CAT_SOCKET_INTERNAL_GETTER(socket, socket_i, return cat_false);
    cat_socket_type_t type = socket_i->type;
    int error;
    if (((type & CAT_SOCKET_TYPE_PIPE) == CAT_SOCKET_TYPE_PIPE)
#ifdef CAT_OS_UNIX_LIKE
        || ((type & CAT_SOCKET_TYPE_UDG) == CAT_SOCKET_TYPE_UDG)
#endif
    ) {
        /* convert SOCKET to int on Windows */
        error = uv_pipe_open(&socket_i->u.pipe, os_fd);
    } else {
        error = CAT_EINVAL;
    }
    if (unlikely(error != 0)) {
        cat_update_last_error_with_reason(error, "Socket open from os fd failed");
        return cat_false;
    }
    cat_socket_internal_on_manual_open(socket_i, type);
    return cat_true;
}

CAT_API cat_bool_t cat_socket_open_os_fd(cat_socket_t *socket, cat_os_fd_t os_fd)
{
    cat_bool_t ret = cat_socket_open_os_fd_impl(socket, os_fd);

    CAT_LOG_DEBUG(SOCKET, "open_os_fd(" CAT_SOCKET_ID_FMT ", " CAT_OS_FD_FMT ") = %s",
        socket->id, os_fd, cat_bool_str(ret));

    return ret;
}

static cat_always_inline cat_bool_t cat_socket_open_os_socket_impl(cat_socket_t *socket, cat_os_socket_t os_socket)
{
    CAT_SOCKET_INTERNAL_GETTER(socket, socket_i, return cat_false);
    cat_socket_type_t type = socket_i->type;
    int error;
    if ((type & CAT_SOCKET_TYPE_TCP) == CAT_SOCKET_TYPE_TCP) {
        error = uv_tcp_open(&socket_i->u.tcp, os_socket);
    } else if ((type & CAT_SOCKET_TYPE_UDP) == CAT_SOCKET_TYPE_UDP) {
        error = uv_udp_open(&socket_i->u.udp, os_socket);
    } else {
        error = CAT_EINVAL;
    }
    if (unlikely(error != 0)) {
        cat_update_last_error_with_reason(error, "Socket open from os socket failed");
        return cat_false;
    }
    cat_socket_internal_on_manual_open(socket_i, type);
    return cat_true;
}

CAT_API cat_bool_t cat_socket_open_os_socket(cat_socket_t *socket, cat_os_socket_t os_socket)
{
    cat_bool_t ret = cat_socket_open_os_socket_impl(socket, os_socket);

    CAT_LOG_DEBUG(SOCKET, "open_os_socket(" CAT_SOCKET_ID_FMT ", " CAT_OS_SOCKET_FMT ") = %s",
        socket->id, os_socket, cat_bool_str(ret));

    return ret;
}

static cat_always_inline cat_bool_t cat_socket_open_socket_impl(cat_socket_t *socket, const cat_socket_t *origin_socket)
{
    CAT_SOCKET_INTERNAL_GETTER(socket, socket_i, return cat_false);
    cat_socket_flags_t inherited_flags = socket->flags & CAT_SOCKET_FLAGS_NON_TRANSFERABLE_BITS;

    if (unlikely(!cat_socket_is_available(origin_socket))) {
        cat_update_last_error(CAT_EBADF, "Socket to copy is not available");
        return cat_false;
    }
    if (unlikely(socket->internal == origin_socket->internal)) {
        return cat_true;
    }
    if (cat_socket_is_available(socket)) {
        if (socket->flags & CAT_SOCKET_FLAG_ALLOCATED) {
            /* a normal close would free the allocated object; release only the old
             * transport and keep the caller's storage for the new reference */
            cat_socket_internal_close(socket->internal, socket, cat_false);
        } else if (!cat_socket_close(socket)) {
            return cat_false;
        }
    }
    // socket->id will not change
    socket->flags = (origin_socket->flags & ~CAT_SOCKET_FLAGS_NON_TRANSFERABLE_BITS) | inherited_flags;
    socket->internal = socket_i = origin_socket->internal;
    cat_queue_push_back(&socket_i->sockets, &socket->node);
    CAT_REF_ADD(socket_i);

    return cat_true;
}

CAT_API cat_bool_t cat_socket_open_socket(cat_socket_t *socket, const cat_socket_t *origin_socket)
{
    cat_bool_t ret = cat_socket_open_socket_impl(socket, origin_socket);

    CAT_LOG_DEBUG(SOCKET, "open_socket(" CAT_SOCKET_ID_FMT ", " CAT_SOCKET_ID_FMT ") = %s",
        socket->id, origin_socket->id, cat_bool_str(ret));

    return ret;
}

CAT_API cat_socket_type_t cat_socket_type_simplify(cat_socket_type_t type)
{
    return type &= ~(CAT_SOCKET_TYPE_FLAG_IPV4 | CAT_SOCKET_TYPE_FLAG_IPV6);
}

CAT_API const char *cat_socket_type_get_name(cat_socket_type_t type)
{
    if ((type & CAT_SOCKET_TYPE_TCP) == CAT_SOCKET_TYPE_TCP) {
        if (type & CAT_SOCKET_TYPE_FLAG_IPV4) {
            return "TCP4";
        } else if (type & CAT_SOCKET_TYPE_FLAG_IPV6) {
            return "TCP6";
        } else {
            return "TCP";
        }
    } else if ((type & CAT_SOCKET_TYPE_UDP) == CAT_SOCKET_TYPE_UDP) {
        if (type & CAT_SOCKET_TYPE_FLAG_IPV4) {
            return "UDP4";
        } else if (type & CAT_SOCKET_TYPE_FLAG_IPV6) {
            return "UDP6";
        } else {
            return "UDP";
        }
    } else if ((type & CAT_SOCKET_TYPE_PIPE) == CAT_SOCKET_TYPE_PIPE) {
        if (type & CAT_SOCKET_TYPE_FLAG_IPC) {
            return "IPCC";
        } else {
            return "PIPE";
        }
    } else if ((type & CAT_SOCKET_TYPE_TTY) == CAT_SOCKET_TYPE_TTY) {
        if (type & CAT_SOCKET_TYPE_FLAG_STDIN) {
            return "STDIN";
        } else if (type & CAT_SOCKET_TYPE_FLAG_STDOUT) {
            return "STDOUT";
        } else if (type & CAT_SOCKET_TYPE_FLAG_STDERR) {
            return "STDERR";
        } else {
            return "TTY";
        }
    }
#ifdef CAT_OS_UNIX_LIKE
    else if ((type & CAT_SOCKET_TYPE_UDG) == CAT_SOCKET_TYPE_UDG) {
       return "UDG";
    }
#endif

    return "UNKNOWN";
}

CAT_API cat_sa_family_t cat_socket_type_to_af(cat_socket_type_t type)
{
    if (type & CAT_SOCKET_TYPE_FLAG_IPV4) {
        return AF_INET;
    } else if (type & CAT_SOCKET_TYPE_FLAG_IPV6) {
        return AF_INET6;
    } else if (type & CAT_SOCKET_TYPE_FLAG_LOCAL) {
        return AF_LOCAL;
    } else {
        return AF_UNSPEC;
    }
}

CAT_API cat_socket_id_t cat_socket_get_id(const cat_socket_t *socket)
{
    return socket->id;
}

CAT_API cat_socket_type_t cat_socket_get_type(const cat_socket_t *socket)
{
    CAT_SOCKET_INTERNAL_GETTER_SILENT(socket, socket_i, return CAT_SOCKET_TYPE_ANY);
    return socket_i->type;
}

CAT_API cat_socket_type_t cat_socket_get_simple_type(const cat_socket_t *socket)
{
    return cat_socket_type_simplify(cat_socket_get_type(socket));
}

CAT_API const char *cat_socket_get_type_name(const cat_socket_t *socket)
{
    return cat_socket_type_get_name(cat_socket_get_type(socket));
}

CAT_API const char *cat_socket_get_simple_type_name(const cat_socket_t *socket)
{
    return cat_socket_type_get_name(cat_socket_get_simple_type(socket));
}

static cat_always_inline cat_sa_family_t cat_socket_internal_get_af(const cat_socket_internal_t *socket_i)
{
    return cat_socket_type_to_af(socket_i->type);
}

CAT_API cat_sa_family_t cat_socket_get_af(const cat_socket_t *socket)
{
    CAT_SOCKET_INTERNAL_GETTER_SILENT(socket, socket_i, return AF_UNSPEC);
    return cat_socket_internal_get_af(socket_i);
}

static cat_never_inline cat_socket_fd_t cat_socket_internal_get_fd_slow(const cat_socket_internal_t *socket_i)
{
    cat_os_handle_t fd = CAT_OS_INVALID_HANDLE;

    (void) uv_fileno(&socket_i->u.handle, &fd);

    return (cat_socket_fd_t) fd;
}

static cat_always_inline cat_socket_fd_t cat_socket_internal_get_fd_fast(const cat_socket_internal_t *socket_i)
{
    cat_socket_fd_t fd = socket_i->cache.fd;

    if (unlikely(fd == CAT_SOCKET_INVALID_FD)) {
        fd = cat_socket_internal_get_fd_slow(socket_i);
        ((cat_socket_internal_t *) socket_i)->cache.fd = fd;
    }

    return fd;
}

CAT_API cat_socket_fd_t cat_socket_get_fd_fast(const cat_socket_t *socket)
{
    CAT_SOCKET_INTERNAL_GETTER_SILENT(socket, socket_i, return CAT_SOCKET_INVALID_FD);

    return cat_socket_internal_get_fd_fast(socket_i);
}

CAT_API cat_socket_fd_t cat_socket_get_fd(const cat_socket_t *socket)
{
    CAT_SOCKET_INTERNAL_GETTER(socket, socket_i, return CAT_SOCKET_INVALID_FD);
    cat_os_handle_t fd = CAT_OS_INVALID_HANDLE;
    int error;

    error = uv_fileno(&socket_i->u.handle, &fd);
    if (unlikely(error != 0)) {
        cat_update_last_error_with_reason(error, "Socket get fd failed");
    }

    return (cat_socket_fd_t) fd;
}

static cat_always_inline cat_socket_timeout_storage_t cat_socket_align_global_timeout(cat_timeout_t timeout)
{
    if (unlikely(timeout < CAT_SOCKET_TIMEOUT_STORAGE_MIN || timeout > CAT_SOCKET_TIMEOUT_STORAGE_MAX)) {
        return -1;
    }

    return (cat_socket_timeout_storage_t) timeout;
}

static cat_always_inline cat_socket_timeout_storage_t cat_socket_align_timeout(cat_timeout_t timeout)
{
    if (unlikely(
        (timeout < CAT_SOCKET_TIMEOUT_STORAGE_MIN && timeout != CAT_SOCKET_TIMEOUT_STORAGE_DEFAULT) ||
        timeout > CAT_SOCKET_TIMEOUT_STORAGE_MAX)) {
        return -1;
    }

    return (cat_socket_timeout_storage_t) timeout;
}

static void cat_socket_set_timeout_to_options(cat_socket_timeout_options_t *options, cat_timeout_t timeout)
{
    cat_socket_timeout_storage_t timeout_storage = cat_socket_align_timeout(timeout);

    options->dns = timeout_storage;
    /* do not set accept timeout, we usually expect it is -1 */
    /* options->accept = timeout_storage; */
    options->connect = timeout_storage;
    options->handshake = timeout_storage;
    options->read = timeout_storage;
    options->write = timeout_storage;
}

CAT_API void cat_socket_set_global_timeout(cat_timeout_t timeout)
{
    cat_socket_set_timeout_to_options(&CAT_SOCKET_G(options.timeout), timeout);
}

CAT_API cat_bool_t cat_socket_set_timeout(cat_socket_t *socket, cat_timeout_t timeout)
{
    CAT_SOCKET_INTERNAL_GETTER(socket, socket_i, return cat_false);

    cat_socket_set_timeout_to_options(&socket_i->options.timeout, timeout);

    return cat_true;
}

#define CAT_SOCKET_TIMEOUT_API_GEN(type) \
\
CAT_API cat_timeout_t cat_socket_get_global_##type##_timeout(void) \
{ \
    return CAT_SOCKET_G(options.timeout.type); \
} \
\
CAT_API void cat_socket_set_global_##type##_timeout(cat_timeout_t timeout) \
{ \
    CAT_SOCKET_G(options.timeout.type) = cat_socket_align_global_timeout(timeout); \
} \
\
static cat_always_inline CAT_ATTRIBUTE_UNUSED cat_timeout_t cat_socket_internal_get_##type##_timeout(const cat_socket_internal_t *socket_i) \
{ \
    if (socket_i->options.timeout.type == CAT_SOCKET_TIMEOUT_STORAGE_DEFAULT) { \
        return cat_socket_get_global_##type##_timeout(); \
    } \
    \
    return socket_i->options.timeout.type; \
} \
\
static cat_always_inline CAT_ATTRIBUTE_UNUSED cat_timeout_t cat_socket_get_##type##_timeout_fast(const cat_socket_t *socket) \
{ \
    CAT_SOCKET_INTERNAL_GETTER_SILENT(socket, socket_i, return CAT_TIMEOUT_INVALID); \
    \
    return cat_socket_internal_get_##type##_timeout(socket_i); \
} \
\
CAT_API cat_timeout_t cat_socket_get_##type##_timeout(const cat_socket_t *socket) \
{ \
    CAT_SOCKET_INTERNAL_GETTER(socket, socket_i, return CAT_TIMEOUT_INVALID); \
    \
    return cat_socket_internal_get_##type##_timeout(socket_i); \
} \
\
CAT_API cat_bool_t cat_socket_set_##type##_timeout(cat_socket_t *socket, cat_timeout_t timeout) \
{ \
    CAT_SOCKET_INTERNAL_GETTER(socket, socket_i, return cat_false); \
    \
    socket_i->options.timeout.type = cat_socket_align_timeout(timeout); \
    \
    return cat_true; \
}

CAT_SOCKET_TIMEOUT_API_GEN(dns)
CAT_SOCKET_TIMEOUT_API_GEN(accept)
CAT_SOCKET_TIMEOUT_API_GEN(connect)
CAT_SOCKET_TIMEOUT_API_GEN(handshake)
CAT_SOCKET_TIMEOUT_API_GEN(read)
CAT_SOCKET_TIMEOUT_API_GEN(write)

#undef CAT_SOCKET_TIMEOUT_API_GEN

#ifdef CAT_ENABLE_DEBUG_LOG
static CAT_BUFFER_STR_FREE char *cat_socket_bind_flags_str(cat_socket_bind_flags_t flags)
{
    cat_buffer_t buffer;
    cat_buffer_create(&buffer, 32);
#define CAT_SOCKET_BIND_FLAG_APPEND_GEN(name, value) \
    if (flags & value) { \
        cat_buffer_append_str(&buffer, #name "|"); \
    }
    CAT_SOCKET_BIND_FLAG_MAP(CAT_SOCKET_BIND_FLAG_APPEND_GEN)
#undef CAT_SOCKET_BIND_FLAG_APPEND_GEN
    if (buffer.length == 0) {
        cat_buffer_append_str(&buffer, "NONE");
    } else {
        buffer.length--;
    }
    return cat_buffer_export_str(&buffer);
}
#endif

static cat_bool_t cat_socket_internal_bind(
    cat_socket_internal_t *socket_i,
    const cat_sockaddr_t *address, cat_socklen_t address_length,
    cat_socket_bind_flags_t flags
)
{
    CAT_SOCKET_CHECK_INPUT_ADDRESS_REQUIRED(address, address_length, return cat_false);
    cat_socket_type_t type = socket_i->type;
    int error = CAT_EINVAL;

    if (!(type & CAT_SOCKET_TYPE_FLAG_LOCAL)) {
        int uv_flags = 0;
        /* check flags */
        if ((type & CAT_SOCKET_TYPE_TCP) == CAT_SOCKET_TYPE_TCP) {
            if (flags & CAT_SOCKET_BIND_FLAG_IPV6ONLY) {
                flags ^= CAT_SOCKET_BIND_FLAG_IPV6ONLY;
                uv_flags |= UV_TCP_IPV6ONLY;
            }
            if (flags & CAT_SOCKET_BIND_FLAG_REUSEADDR) {
                flags ^= CAT_SOCKET_BIND_FLAG_REUSEADDR;
                /* enable by default */
            }
            if (flags & CAT_SOCKET_BIND_FLAG_REUSEPORT) {
                flags ^= CAT_SOCKET_BIND_FLAG_REUSEPORT;
                uv_flags |= UV_TCP_REUSEPORT;
            }
            if (flags == CAT_SOCKET_BIND_FLAG_NONE) {
                error = uv_tcp_bind(&socket_i->u.tcp, address, uv_flags);
            }
        } else if ((type & CAT_SOCKET_TYPE_UDP) == CAT_SOCKET_TYPE_UDP) {
            if (flags & CAT_SOCKET_BIND_FLAG_IPV6ONLY) {
                flags ^= CAT_SOCKET_BIND_FLAG_IPV6ONLY;
                uv_flags |= UV_UDP_IPV6ONLY;
            }
            if (flags & CAT_SOCKET_BIND_FLAG_REUSEADDR) {
                flags ^= CAT_SOCKET_BIND_FLAG_REUSEADDR;
                uv_flags |= UV_UDP_REUSEADDR;
            }
            if (flags & CAT_SOCKET_BIND_FLAG_REUSEPORT) {
                flags ^= CAT_SOCKET_BIND_FLAG_REUSEPORT;
                uv_flags |= UV_UDP_REUSEPORT;
            }
            if (flags == CAT_SOCKET_BIND_FLAG_NONE) {
                error = uv_udp_bind(&socket_i->u.udp, address, uv_flags);
            }
        } else {
            error = CAT_EAFNOSUPPORT;
        }
    } else {
        if (flags == CAT_SOCKET_BIND_FLAG_NONE) {
            const char *name = address->sa_data;
            size_t name_length = address_length - CAT_SOCKADDR_HEADER_LENGTH;
            if (!cat_sockaddr_is_linux_abstract_name(name, name_length)) {
                name_length = cat_strnlen(name, name_length);
            }
            error = uv_pipe_bind2(&socket_i->u.pipe, name, name_length, UV_PIPE_NO_TRUNCATE);
        }
    }
    if (unlikely(error != 0)) {
        cat_update_last_error_with_reason(error, "Socket bind failed");
        return cat_false;
    }
    /* bind done successfully, we can do something here before transfer data */
    cat_socket_internal_on_open(socket_i, address->sa_family);
    /* clear previous cache (maybe impossible here) */
    if (unlikely(socket_i->cache.sockname)) {
        cat_free(socket_i->cache.sockname);
        socket_i->cache.sockname = NULL;
    }

    return cat_true;
}

static cat_always_inline cat_bool_t cat_socket_bind_impl(cat_socket_t *socket, const cat_sockaddr_t *address, cat_socklen_t address_length, cat_socket_bind_flags_t flags)
{
    CAT_SOCKET_INTERNAL_GETTER_WITH_IO(socket, socket_i, CAT_SOCKET_IO_FLAG_BIND, return cat_false);

    return cat_socket_internal_bind(socket_i, address, address_length, flags);
}

static cat_bool_t cat_socket_bind_to_impl(cat_socket_t *socket, const char *name, size_t name_length, int port, cat_socket_bind_flags_t flags)
{
    CAT_SOCKET_INTERNAL_GETTER_WITH_IO(socket, socket_i, CAT_SOCKET_IO_FLAG_BIND, return cat_false);
    cat_sockaddr_info_t address_info;
    cat_sockaddr_t *address;
    cat_socklen_t address_length;

    CAT_LOG_DEBUG_VA(SOCKET, {
        if (!cat_socket_internal_getaddrbyname_detect_whether_io_is_required(socket_i, &address_info, name, name_length, port)) {
            break;
        }
        char *bind_flags = cat_socket_bind_flags_str(flags);
        CAT_LOG_DEBUG_D(SOCKET, "bind_to(" CAT_SOCKET_ID_FMT ", \"%.*s\", %d, %s) = " CAT_LOG_UNFINISHED_STR,
            socket->id, (int) name_length, name, port, bind_flags);
        cat_buffer_str_free(bind_flags);
    });

    /* resolve address (DNS query may be triggered) */
    do {
        cat_bool_t ret;
        socket_i->context.bind.coroutine = CAT_COROUTINE_G(current);
        socket_i->context.bind.owner = socket;
        socket_i->io_flags = CAT_SOCKET_IO_FLAG_BIND;
        ret  = cat_socket_internal_getaddrbyname(socket_i, &address_info, name, name_length, port, NULL);
        socket_i->io_flags = CAT_SOCKET_IO_FLAG_NONE;
        socket_i->context.bind.coroutine = NULL;
        socket_i->context.bind.owner = NULL;
        if (unlikely(!ret)) {
           cat_update_last_error_with_previous("Socket bind failed");
           return cat_false;
        }
        address = &address_info.address.common;
        address_length = address_info.length;
    } while (0);

    return cat_socket_internal_bind(socket_i, address, address_length, flags);
}

CAT_API cat_bool_t cat_socket_bind(cat_socket_t *socket, const cat_sockaddr_t *address, cat_socklen_t address_length)
{
    return cat_socket_bind_ex(socket, address, address_length, CAT_SOCKET_BIND_FLAG_NONE);
}

CAT_API cat_bool_t cat_socket_bind_ex(cat_socket_t *socket, const cat_sockaddr_t *address, cat_socklen_t address_length, cat_socket_bind_flags_t flags)
{
    cat_bool_t ret = cat_socket_bind_impl(socket, address, address_length, flags);

    CAT_LOG_DEBUG_VA(SOCKET, {
        char name[CAT_SOCKADDR_MAX_PATH];
        size_t name_length = sizeof(name);
        int port;
        if (cat_sockaddr_to_name_silent(address, address_length, name, &name_length, &port) != 0) {
            break;
        }
        char *flags_string = cat_socket_bind_flags_str(flags);
        CAT_LOG_DEBUG_D(SOCKET, "bind_to(" CAT_SOCKET_ID_FMT ", \"%.*s\", %d, %s) = " CAT_LOG_BOOL_RET_FMT,
            socket->id, (int) name_length, name, port, flags_string, CAT_LOG_BOOL_RET_C(ret));
        cat_buffer_str_free(flags_string);
    });

    return ret;
}

CAT_API cat_bool_t cat_socket_bind_to(cat_socket_t *socket, const char *name, size_t name_length, int port)
{
    return cat_socket_bind_to_ex(socket, name, name_length, port, CAT_SOCKET_BIND_FLAG_NONE);
}

CAT_API cat_bool_t cat_socket_bind_to_ex(cat_socket_t *socket, const char *name, size_t name_length, int port, cat_socket_bind_flags_t flags)
{
    cat_bool_t ret = cat_socket_bind_to_impl(socket, name, name_length, port, flags);

    CAT_LOG_DEBUG_VA(SOCKET, {
        char *flags_string = cat_socket_bind_flags_str(flags);
        CAT_LOG_DEBUG_D(SOCKET, "bind(" CAT_SOCKET_ID_FMT ", \"%.*s\", %d, %s) = " CAT_LOG_BOOL_RET_FMT,
            socket->id, (int) name_length, name, port, flags_string, CAT_LOG_BOOL_RET_C(ret));
        cat_buffer_str_free(flags_string);
    });

    return ret;
}

static void cat_socket_accept_connection_callback(uv_stream_t *stream, int status)
{
    cat_socket_internal_t *server_i = cat_container_of(stream, cat_socket_internal_t, u.stream);

    if (server_i->io_flags == CAT_SOCKET_IO_FLAG_ACCEPT) {
        cat_coroutine_t *coroutine = server_i->context.accept.coroutine;
        CAT_ASSERT(coroutine != NULL);
        server_i->context.accept.data.status = status;
        cat_coroutine_schedule(coroutine, SOCKET, "Accept");
    }
    // else we can call uv_accept to get it later
}

#define CAT_LOG_DEBUG_SOCKET_ESTABLISHED_SOCK_ONLY(socket, action, ret) \
    CAT_LOG_DEBUG_VA(SOCKET, if (ret) { \
        char sock_address[CAT_SOCKADDR_MAX_PATH] = "unknown"; \
        size_t sock_address_length = sizeof(sock_address); \
        cat_socket_get_sock_address(socket, sock_address, &sock_address_length); \
        CAT_LOG_DEBUG_D(SOCKET, #action " %s { sock: {\"%.*s\", %d} }", \
            cat_socket_get_type_name(socket), \
            (int) sock_address_length, sock_address, cat_socket_get_sock_port(socket)); \
    });

static cat_always_inline cat_bool_t cat_socket_listen_impl(cat_socket_t *socket, int backlog)
{
    CAT_SOCKET_INTERNAL_GETTER(socket, socket_i, return cat_false);
    int error;

    error = uv_listen(&socket_i->u.stream, backlog, cat_socket_accept_connection_callback);
    if (unlikely(error != 0)) {
        cat_update_last_error_with_reason(error, "Socket listen(%d) failed", backlog);
        return cat_false;
    }
#ifdef CAT_OS_UNIX_LIKE
    /* Keep connections in the kernel backlog until accept is requested. Eager
     * libuv accepts can steal them from another process sharing the listener. */
    uv__io_stop(socket_i->u.stream.loop, &socket_i->u.stream.io_watcher, POLLIN);
#endif
    /* note: socket maybe copied from the other one, so it may have already unref and in the internal tree. */
    if (!(socket_i->flags & CAT_SOCKET_INTERNAL_FLAG_SERVER)) {
        uv_unref(&socket_i->u.handle);
        RB_INSERT(cat_socket_internal_tree_s, &CAT_SOCKET_G(internal_tree), socket_i);
        socket_i->flags |= CAT_SOCKET_INTERNAL_FLAG_SERVER;
    }

    CAT_LOG_DEBUG_SOCKET_ESTABLISHED_SOCK_ONLY(socket, listened, cat_true);

    return cat_true;
}

CAT_API cat_bool_t cat_socket_listen(cat_socket_t *socket, int backlog)
{
    cat_bool_t ret = cat_socket_listen_impl(socket, backlog);

    CAT_LOG_DEBUG(SOCKET, "listen(" CAT_SOCKET_ID_FMT ", %d) = " CAT_LOG_BOOL_RET_FMT,
        socket->id, backlog, CAT_LOG_BOOL_RET_C(ret));

    return ret;
}

static cat_bool_t cat_socket_internal_accept(
    cat_socket_internal_t *server_i, cat_socket_internal_t *connection_i,
    cat_socket_inheritance_info_t *handle_info, cat_timeout_t timeout
) {
    int error;

    if (handle_info == NULL) {
        cat_socket_type_t server_type = cat_socket_type_simplify(server_i->type);
        cat_socket_type_t connection_type = connection_i->type;
        if (unlikely((server_type & connection_type) != server_type)) {
            cat_update_last_error(CAT_EINVAL, "Socket accept connection type mismatch, expect %s but got %s",
                cat_socket_type_get_name(server_type), cat_socket_type_get_name(connection_type));
            return cat_false;
        }
    }

    while (1) {
        cat_bool_t ret;
        error = uv_accept(&server_i->u.stream, &connection_i->u.stream);
        if (error == 0) {
#ifdef CAT_OS_UNIX_LIKE
            if (server_i->flags & CAT_SOCKET_INTERNAL_FLAG_SERVER) {
                uv__io_stop(server_i->u.stream.loop, &server_i->u.stream.io_watcher, POLLIN);
            }
#endif
            /* init client properties */
            connection_i->flags |= (CAT_SOCKET_INTERNAL_FLAG_ESTABLISHED | CAT_SOCKET_INTERNAL_FLAG_SERVER_CONNECTION);
            /* TODO: socket_extends() ? */
            memcpy(&connection_i->options, handle_info == NULL ? &server_i->options : &handle_info->options, sizeof(connection_i->options));
            cat_socket_internal_on_open(connection_i, cat_socket_type_to_af(handle_info == NULL ? server_i->type : handle_info->type));
            return cat_true;
        }
        if (unlikely(error != CAT_EAGAIN)) {
            cat_update_last_error_with_reason(error, "Socket accept failed");
            break;
        }
        uv_ref(&server_i->u.handle);
        server_i->context.accept.data.status = CAT_ECANCELED;
        server_i->context.accept.coroutine = CAT_COROUTINE_G(current);
        server_i->io_flags = CAT_SOCKET_IO_FLAG_ACCEPT;
#ifdef CAT_OS_UNIX_LIKE
        if (server_i->flags & CAT_SOCKET_INTERNAL_FLAG_SERVER) {
            uv__io_start(server_i->u.stream.loop, &server_i->u.stream.io_watcher, POLLIN);
        }
#endif
        ret = cat_time_wait(timeout);
#ifdef CAT_OS_UNIX_LIKE
        if (server_i->flags & CAT_SOCKET_INTERNAL_FLAG_SERVER) {
            uv__io_stop(server_i->u.stream.loop, &server_i->u.stream.io_watcher, POLLIN);
        }
#endif
        server_i->io_flags = CAT_SOCKET_IO_FLAG_NONE;
        server_i->context.accept.coroutine = NULL;
        uv_unref(&server_i->u.handle);
        if (unlikely(!ret)) {
            cat_update_last_error_with_previous("Socket accept wait failed");
            break;
        }
        if (unlikely(server_i->context.accept.data.status == CAT_ECANCELED)) {
            cat_update_last_error(CAT_ECANCELED, "Socket accept has been canceled");
            break;
        }
    }

    return cat_false;
}

static cat_bool_t cat_socket_internal_recv_handle(cat_socket_internal_t *socket_i, cat_socket_internal_t *ihandle, cat_timeout_t timeout);

static cat_always_inline cat_bool_t cat_socket_accept_impl(cat_socket_t *server, cat_socket_t *connection, cat_timeout_t timeout)
{
    CAT_SOCKET_INTERNAL_GETTER_WITH_IO(server, server_i, CAT_SOCKET_IO_FLAG_ACCEPT, return cat_false);
    if (!(server_i->type & CAT_SOCKET_TYPE_FLAG_IPC)) {
        CAT_SOCKET_INTERNAL_SERVER_ONLY(server_i, return cat_false);
    }

    CAT_SOCKET_INTERNAL_GETTER_SILENT(connection, connection_i, {
        cat_update_last_error(CAT_EINVAL, "Socket accept can not act on an unavailable socket");
        return cat_false;
    });
    if (unlikely(cat_socket_is_open(connection))) {
        cat_update_last_error(CAT_EMISUSE, "Socket accept can only act on a lazy socket");
        return cat_false;
    }
    if (unlikely(connection_i->io_flags != CAT_SOCKET_IO_FLAG_NONE)) {
        cat_update_last_error(CAT_ELOCKED, "Socket accept destination is already in use");
        return cat_false;
    }

    /* Closing either socket must cancel the wait before the destination is released. */
    connection_i->context.accept.coroutine = CAT_COROUTINE_G(current);
    connection_i->context.accept.owner = connection;
    connection_i->io_flags = CAT_SOCKET_IO_FLAG_ACCEPT;
    cat_bool_t ret;
    /* the server side of the wait belongs to the listening handle */
    server_i->context.accept.owner = server;
    if (!(server_i->type & CAT_SOCKET_TYPE_FLAG_IPC)) {
        ret = cat_socket_internal_accept(server_i, connection_i, NULL, timeout);
    } else {
        CAT_LOG_DEBUG_V2(SOCKET, "accept() via IPC");
        ret = cat_socket_internal_recv_handle(server_i, connection_i, timeout);
    }
    server_i->context.accept.owner = NULL;
    connection_i->io_flags = CAT_SOCKET_IO_FLAG_NONE;
    connection_i->context.accept.coroutine = NULL;
    connection_i->context.accept.owner = NULL;
    return ret;
}

#define CAT_LOG_DEBUG_SOCKET_ESTABLISHED(socket, action, ret) \
    CAT_LOG_DEBUG_VA(SOCKET, if (ret) { \
        char sock_address[CAT_SOCKADDR_MAX_PATH] = "unknown", peer_address[CAT_SOCKADDR_MAX_PATH] = "unknown"; \
        size_t sock_address_length = sizeof(sock_address), peer_address_length = sizeof(peer_address); \
        cat_socket_get_sock_address(socket, sock_address, &sock_address_length); \
        cat_socket_get_peer_address(socket, peer_address, &peer_address_length); \
        CAT_LOG_DEBUG_D(SOCKET, #action " %s { sock: {\"%.*s\", %d}, peer: {\"%.*s\", %d} }", \
            cat_socket_get_type_name(socket), \
            (int) sock_address_length, sock_address, cat_socket_get_sock_port(socket), \
            (int) peer_address_length, peer_address, cat_socket_get_peer_port(socket)); \
    });

CAT_API cat_bool_t cat_socket_accept(cat_socket_t *server, cat_socket_t *connection)
{
    return cat_socket_accept_ex(server, connection, cat_socket_get_accept_timeout_fast(server));
}

CAT_API cat_bool_t cat_socket_accept_ex(cat_socket_t *server, cat_socket_t *connection, cat_timeout_t timeout)
{
    CAT_LOG_DEBUG(SOCKET, "accept(" CAT_SOCKET_ID_FMT ", " CAT_TIMEOUT_FMT ") = "  CAT_LOG_UNFINISHED_STR,
        server->id, timeout);

    cat_bool_t ret = cat_socket_accept_impl(server, connection, timeout);

    CAT_LOG_DEBUG(SOCKET, "accept(" CAT_SOCKET_ID_FMT ", " CAT_TIMEOUT_FMT ") = " CAT_SOCKET_ID_FMT  CAT_LOG_STRERRNO_FMT,
        server->id, timeout, ret ? connection->id : CAT_SOCKET_INVALID_ID, CAT_LOG_STRERRNO_C(ret, cat_get_last_error_code()));
    CAT_LOG_DEBUG_SOCKET_ESTABLISHED(connection, accepted, ret);

    return ret;
}

static cat_always_inline void cat_socket_internal_on_connect_done(cat_socket_internal_t *socket_i, cat_sa_family_t af)
{
    /* connect done successfully, we can do something here before transfer data */
    socket_i->flags |= (CAT_SOCKET_INTERNAL_FLAG_ESTABLISHED | CAT_SOCKET_INTERNAL_FLAG_CLIENT);
    cat_socket_internal_on_open(socket_i, af);
    /* clear previous cache (maybe impossible here) */
    if (unlikely(socket_i->cache.peername)) {
        cat_free(socket_i->cache.peername);
        socket_i->cache.peername = NULL;
    }
}

static void cat_socket_internal_connect_callback(uv_connect_t* request, int status)
{
    cat_socket_internal_t *socket_i = cat_container_of(request->handle, cat_socket_internal_t, u.stream);

    /* if status == ECANCELED means that socket is closed (now in uv__stream_destroy())
     * and handle->close_cb() always after the uv__stream_destroy() */
    if (socket_i->io_flags == CAT_SOCKET_IO_FLAG_CONNECT) {
        cat_coroutine_t *coroutine = socket_i->context.connect.coroutine;
        CAT_ASSERT(coroutine != NULL);
        socket_i->context.connect.data.status = status;
        cat_coroutine_schedule(coroutine, SOCKET, "Connect");
    }

    cat_free(request);
}

typedef struct cat_socket_try_connect_waiter_s {
    cat_queue_node_t node;
    cat_coroutine_t *coroutine;
    const cat_socket_t *owner;
    int status;
    cat_bool_t done;
} cat_socket_try_connect_waiter_t;

typedef struct cat_socket_try_connect_request_s {
    uv_connect_t request;
    cat_sa_family_t af;
    cat_queue_t waiters;
} cat_socket_try_connect_request_t;

static cat_always_inline cat_bool_t cat_socket_internal_has_owner(
    cat_socket_internal_t *socket_i,
    const cat_socket_t *owner
)
{
    CAT_QUEUE_FOREACH_DATA_START(&socket_i->sockets, cat_socket_t, node, socket_reference) {
        if (socket_reference == owner) {
            return cat_true;
        }
    } CAT_QUEUE_FOREACH_DATA_END();

    return cat_false;
}

static cat_bool_t cat_socket_internal_wait_try_connect(
    const cat_socket_t *socket,
    cat_socket_internal_t *socket_i,
    cat_timeout_t *timeout_ptr
)
{
    cat_socket_try_connect_request_t *try_request =
        (cat_socket_try_connect_request_t *) socket_i->u.handle.data;
    cat_socket_try_connect_waiter_t waiter;
    cat_timeout_t timeout = *timeout_ptr;
    cat_bool_t ret;

    CAT_ASSERT(try_request != NULL);
    waiter.coroutine = CAT_COROUTINE_G(current);
    waiter.owner = socket;
    waiter.status = CAT_ECANCELED;
    waiter.done = cat_false;
    cat_queue_push_back(&try_request->waiters, &waiter.node);

    CAT_TIME_WAIT_START() {
        ret = cat_time_wait(timeout);
    } CAT_TIME_WAIT_END(timeout);
    *timeout_ptr = timeout;

    cat_queue_remove(&waiter.node);

    if (unlikely(!ret)) {
        cat_update_last_error_with_previous("Socket connect wait failed");
        return cat_false;
    }
    if (unlikely(!waiter.done || waiter.status == CAT_ECANCELED)) {
        cat_update_last_error(CAT_ECANCELED, "Socket connect has been canceled");
        return cat_false;
    }
    if (unlikely(waiter.status != 0)) {
        cat_update_last_error_with_reason(waiter.status, "Socket connect failed");
        return cat_false;
    }
    if (unlikely((socket_i->flags & CAT_SOCKET_INTERNAL_FLAG_CLOSED) ||
                 !cat_socket_internal_has_owner(socket_i, waiter.owner))) {
        cat_update_last_error(CAT_EBADF, "Socket has been closed");
        return cat_false;
    }

    return cat_true;
}

static void cat_socket_internal_try_connect_callback(uv_connect_t *request, int status)
{
    cat_socket_try_connect_request_t *try_request =
        cat_container_of(request, cat_socket_try_connect_request_t, request);
    cat_socket_internal_t *socket_i = cat_container_of(request->handle, cat_socket_internal_t, u.stream);
    cat_queue_t pending;
    cat_queue_node_t *node;

    socket_i->u.handle.data = NULL;
    if (status == 0) {
        cat_socket_internal_on_connect_done(socket_i, try_request->af);
    }

    cat_queue_init(&pending);
    while ((node = cat_queue_front(&try_request->waiters)) != NULL) {
        cat_queue_remove(node);
        cat_queue_push_back(&pending, node);
    }
    cat_free(try_request);

    while ((node = cat_queue_front(&pending)) != NULL) {
        cat_socket_try_connect_waiter_t *waiter =
            cat_queue_data(node, cat_socket_try_connect_waiter_t, node);
        cat_queue_remove(node);
        cat_queue_init(node);
        waiter->status = status;
        waiter->done = cat_true;
        cat_coroutine_schedule(waiter->coroutine, SOCKET, "Try connect");
    }
}

static cat_bool_t cat_socket_internal_connect(
    cat_socket_internal_t *socket_i,
    const cat_sockaddr_t *address, cat_socklen_t address_length,
    cat_timeout_t timeout, cat_bool_t is_try
)
{
    CAT_SOCKET_CHECK_INPUT_ADDRESS_REQUIRED(address, address_length, return cat_false);
    if (unlikely(cat_socket_internal_is_connecting(socket_i))) {
        cat_update_last_error(CAT_EALREADY, "Socket connection is already in progress");
        return cat_false;
    }
    cat_socket_type_t type = socket_i->type;
    uv_connect_t *request;
    int error = 0;

    /* only TCP and PIPE need request */
    if (((type & CAT_SOCKET_TYPE_TCP) == CAT_SOCKET_TYPE_TCP) || (type & CAT_SOCKET_TYPE_FLAG_LOCAL)) {
        size_t request_size = is_try ? sizeof(cat_socket_try_connect_request_t) : sizeof(*request);
        /* malloc for request (we must free it in the callback if it has been started) */
        request = (uv_connect_t *) cat_malloc(request_size);
#if CAT_ALLOC_HANDLE_ERRORS
        if (unlikely(request == NULL)) {
            cat_update_last_error_of_syscall("Malloc for Socket connect request failed");
            return cat_false;
        }
#endif
    } else {
        request = NULL;
    }
    if ((type & CAT_SOCKET_TYPE_TCP) == CAT_SOCKET_TYPE_TCP) {
        error = uv_tcp_connect(
            request, &socket_i->u.tcp, address,
            !is_try ? cat_socket_internal_connect_callback : cat_socket_internal_try_connect_callback
        );
        if (unlikely(error != 0)) {
            cat_update_last_error_with_reason(error, "Tcp connect init failed");
            cat_free(request);
            return cat_false;
        }
    } else if ((type & CAT_SOCKET_TYPE_UDP) == CAT_SOCKET_TYPE_UDP) {
        error = uv_udp_connect(&socket_i->u.udp, address);
    } else if (type & CAT_SOCKET_TYPE_FLAG_LOCAL) {
        const char *name = address->sa_data;
        size_t name_length = address_length - CAT_SOCKADDR_HEADER_LENGTH;
        if (!cat_sockaddr_is_linux_abstract_name(name, name_length)) {
            name_length = cat_strnlen(name, name_length);
        }
        error = uv_pipe_connect2(
            request, &socket_i->u.pipe, name, name_length, UV_PIPE_NO_TRUNCATE,
            !is_try ? cat_socket_internal_connect_callback : cat_socket_internal_try_connect_callback
        );
        if (unlikely(error != 0)) {
            cat_update_last_error_with_reason(error, "Pipe connect init failed");
            cat_free(request);
            return cat_false;
        }
    } else {
        error = CAT_EAFNOSUPPORT;
    }
    if (request != NULL) {
        if (!is_try) {
            cat_bool_t ret;
            socket_i->context.connect.data.status = CAT_ECANCELED;
            socket_i->context.connect.coroutine = CAT_COROUTINE_G(current);
            socket_i->io_flags = CAT_SOCKET_IO_FLAG_CONNECT;
            ret = cat_time_wait(timeout);
            socket_i->io_flags = CAT_SOCKET_IO_FLAG_NONE;
            socket_i->context.connect.coroutine = NULL;
            if (unlikely(!ret)) {
                cat_update_last_error_with_previous("Socket connect wait failed");
                /* interrupt can not recover */
                cat_socket_internal_unrecoverable_io_error(socket_i);
                return cat_false;
            }
            error = socket_i->context.connect.data.status;
            if (error == CAT_ECANCELED) {
                cat_update_last_error(CAT_ECANCELED, "Socket connect has been canceled");
                /* interrupt can not recover */
                cat_socket_internal_unrecoverable_io_error(socket_i);
                return cat_false;
            }
        } else {
            cat_socket_try_connect_request_t *try_request =
                cat_container_of(request, cat_socket_try_connect_request_t, request);
            try_request->af = address->sa_family;
            cat_queue_init(&try_request->waiters);
            socket_i->u.handle.data = try_request;
        }
    }
    if (unlikely(error != 0)) {
        cat_update_last_error_with_reason(error, "Socket connect failed");
        return cat_false;
    }
    if (!is_try || request == NULL) {
        cat_socket_internal_on_connect_done(socket_i, address->sa_family);
    }

    return cat_true;
}

static cat_bool_t cat_socket_connect_impl(cat_socket_t *socket, const cat_sockaddr_t *address, cat_socklen_t address_length, cat_timeout_t timeout, cat_bool_t is_try)
{
    CAT_SOCKET_INTERNAL_GETTER_WITH_IO(socket, socket_i, CAT_SOCKET_IO_FLAG_CONNECT, return cat_false);
    CAT_SOCKET_INTERNAL_ESTABLISHED_ONCE(socket_i, return cat_false);

    socket_i->context.connect.owner = socket;
    cat_bool_t ret = cat_socket_internal_connect(socket_i, address, address_length, timeout, is_try);
    if (socket->internal != NULL) {
        socket->internal->context.connect.owner = NULL;
    }
    return ret;
}

static cat_bool_t cat_socket_connect_to_impl(cat_socket_t *socket, const char *name, size_t name_length, int port, cat_timeout_t timeout, cat_bool_t is_try)
{
    CAT_SOCKET_INTERNAL_GETTER_WITH_IO(socket, socket_i, CAT_SOCKET_IO_FLAG_CONNECT, return cat_false);
    CAT_SOCKET_INTERNAL_ESTABLISHED_ONCE(socket_i, return cat_false);
    if (unlikely(cat_socket_internal_is_connecting(socket_i))) {
        cat_update_last_error(CAT_EALREADY, "Socket connection is already in progress");
        return cat_false;
    }

    cat_bool_t ret = cat_false;
    /* record the handle for every wait this connect can park on, including DNS */
    socket_i->context.connect.owner = socket;

    /* address can be NULL if it's UDP */
    if (name_length == 0 && ((socket_i->type & CAT_SOCKET_TYPE_UDP) == CAT_SOCKET_TYPE_UDP)) {
        ret = cat_socket_internal_connect(socket_i, NULL, 0, timeout, is_try);
        goto _out;
    }

    /* otherwise we resolve address */
    cat_sa_family_t af = cat_socket_internal_get_af(socket_i);
    cat_sockaddr_info_t address_info;
    int error;
    address_info.length = sizeof(address_info.address);
    address_info.address.common.sa_family = af;
    error = cat_sockaddr__getbyname(&address_info.address.common, &address_info.length, name, name_length, port);
    if (error == 0) {
        ret = cat_socket_internal_connect(socket_i, &address_info.address.common, address_info.length, timeout, is_try);
        goto _out;
    }
    if (unlikely(error != CAT_EINVAL)) {
        cat_update_last_error_with_reason(error, "Socket connect failed, reason: Socket get address by name failed");
        goto _out;
    }

    /* the input addr name is a domain name, do a ns look-up */
    struct addrinfo *responses, *response;
    struct addrinfo hints = {0};
    if (af != AF_UNSPEC) {
        // the socket is already specified or bound
        hints.ai_family = af;
    }
    if (socket_i->type & CAT_SOCKET_TYPE_FLAG_STREAM) {
        hints.ai_socktype = SOCK_STREAM;
    } else if (socket_i->type & CAT_SOCKET_TYPE_FLAG_DGRAM) {
        hints.ai_socktype = SOCK_DGRAM;
    } else {
        hints.ai_socktype = 0;
    }
    socket_i->context.connect.coroutine = CAT_COROUTINE_G(current);
    socket_i->io_flags = CAT_SOCKET_IO_FLAG_CONNECT;
    responses = cat_dns_getaddrinfo_ex(name, NULL, &hints, cat_socket_get_dns_timeout_fast(socket));
    socket_i->io_flags = CAT_SOCKET_IO_FLAG_NONE;
    socket_i->context.connect.coroutine = NULL;
    if (unlikely(responses == NULL)) {
        cat_update_last_error_with_previous("Socket connect failed");
        goto _out;
    }
    /* Try to connect to all address results until successful */
    cat_sa_family_t last_af = responses->ai_addr->sa_family;
    cat_bool_t is_initialized = cat_socket_internal_get_fd_fast(socket_i) != CAT_SOCKET_INVALID_FD;
    response = responses;
    do {
        CAT_ASSERT(((response->ai_addr->sa_family == AF_INET && response->ai_addrlen == sizeof(struct sockaddr_in)) ||
                   (response->ai_addr->sa_family == AF_INET6 && response->ai_addrlen == sizeof(struct sockaddr_in6))) &&
                   "GAI should only return inet and inet6 addresses");
        memcpy(&address_info.address.common, response->ai_addr, response->ai_addrlen);
        if (response->ai_addr->sa_family == AF_INET) {
            address_info.address.in.sin_port = htons((uint16_t) port);
        } else if (response->ai_addr->sa_family == AF_INET6) {
            address_info.address.in6.sin6_port = htons((uint16_t) port);
        } else {
            continue; // should never here
        }
        if (response->ai_family != last_af) {
            CAT_ASSERT(af == AF_UNSPEC);
            // af changed and socket has not been initialized yet, recreate socket_i
            cat_socket_type_t type = socket_i->type; // TODO: Implement socket_dup()
            /* Preserve ownership of the socket while recreating its transport. */
            cat_socket_flags_t inherited_flags = socket->flags & CAT_SOCKET_FLAG_ALLOCATED;
            // FIXME: multi bound sockets, make them all available
            cat_socket_internal_close(socket_i, NULL, cat_true);
            ret = cat_socket_create(socket, type) != NULL;
            socket->flags |= inherited_flags;
            if (!ret) {
                cat_update_last_error_with_previous("Socket connect recreate failed");
                break;
            }
            socket_i = socket->internal;
            socket_i->context.connect.owner = socket;
        }
        ret = cat_socket_internal_connect(
            socket_i,
            &address_info.address.common,
            (cat_socklen_t) response->ai_addrlen,
            timeout,
            is_try
        );
        if (ret || is_initialized || !cat_socket_is_available(socket)) {
            break;
        }
    } while ((response = response->ai_next));
    cat_dns_freeaddrinfo(responses);

#ifdef CAT_SSL
    if (ret) {
        socket_i->ssl_peer_name = cat_strndup(name, name_length);
    }
#endif

_out:
    if (socket->internal != NULL) {
        socket->internal->context.connect.owner = NULL;
    }

    return ret;
}

CAT_API cat_bool_t cat_socket_connect(cat_socket_t *socket, const cat_sockaddr_t *address, cat_socklen_t address_length)
{
    return cat_socket_connect_ex(socket, address, address_length, cat_socket_get_connect_timeout_fast(socket));
}

CAT_API cat_bool_t cat_socket_connect_ex(cat_socket_t *socket, const cat_sockaddr_t *address, cat_socklen_t address_length, cat_timeout_t timeout)
{
#ifdef CAT_ENABLE_DEBUG_LOG
    char name[CAT_SOCKADDR_MAX_PATH];
    size_t name_length = sizeof(name);
    int port = 0;
#endif
    CAT_LOG_DEBUG_VA(SOCKET, {
        if (cat_sockaddr_to_name_silent(address, address_length, name, &name_length, &port) != 0) {
            break;
        }
        CAT_LOG_DEBUG_D(SOCKET, "connect(" CAT_SOCKET_ID_FMT ", \"%.*s\", %d, " CAT_TIMEOUT_FMT ") = " CAT_LOG_UNFINISHED_STR,
            socket->id, (int) name_length, name, port, timeout);
    });

    cat_bool_t ret = cat_socket_connect_impl(socket, address, address_length, timeout, cat_false);

    CAT_LOG_DEBUG_VA(SOCKET, {
        CAT_LOG_DEBUG_D(SOCKET, "connect(" CAT_SOCKET_ID_FMT ", \"%.*s\", %d, " CAT_TIMEOUT_FMT ") = " CAT_LOG_BOOL_RET_FMT,
            socket->id, (int) name_length, name, port, timeout, CAT_LOG_BOOL_RET_C(ret));
    });
    CAT_LOG_DEBUG_SOCKET_ESTABLISHED(socket, connected, ret);

    return ret;
}

CAT_API cat_bool_t cat_socket_connect_to(cat_socket_t *socket, const char *name, size_t name_length, int port)
{
    return cat_socket_connect_to_ex(socket, name, name_length, port, cat_socket_get_connect_timeout_fast(socket));
}

CAT_API cat_bool_t cat_socket_connect_to_ex(cat_socket_t *socket, const char *name, size_t name_length, int port, cat_timeout_t timeout)
{
    CAT_LOG_DEBUG(SOCKET, "connect_to(" CAT_SOCKET_ID_FMT ", \"%.*s\", %d, " CAT_TIMEOUT_FMT ") = " CAT_LOG_UNFINISHED_STR,
        socket->id, (int) name_length, name, port, timeout);

    cat_bool_t ret = cat_socket_connect_to_impl(socket, name, name_length, port, timeout, cat_false);

    CAT_LOG_DEBUG(SOCKET, "connect_to(" CAT_SOCKET_ID_FMT ", \"%.*s\", %d, " CAT_TIMEOUT_FMT ") = " CAT_LOG_BOOL_RET_FMT,
        socket->id, (int) name_length, name, port, timeout, CAT_LOG_BOOL_RET_C(ret));
    CAT_LOG_DEBUG_SOCKET_ESTABLISHED(socket, connected, ret);

    return ret;
}

CAT_API cat_bool_t cat_socket_try_connect(cat_socket_t *socket, const cat_sockaddr_t *address, cat_socklen_t address_length)
{
#ifdef CAT_ENABLE_DEBUG_LOG
    char name[CAT_SOCKADDR_MAX_PATH];
    size_t name_length = sizeof(name);
    int port = 0;
#endif
    CAT_LOG_DEBUG_VA(SOCKET, {
        if (cat_sockaddr_to_name_silent(address, address_length, name, &name_length, &port) != 0) {
            break;
        }
        CAT_LOG_DEBUG_D(SOCKET, "try_connect_to(" CAT_SOCKET_ID_FMT ", \"%.*s\", %d) = " CAT_LOG_UNFINISHED_STR,
            socket->id, (int) name_length, name, port);
    });

    cat_bool_t ret = cat_socket_connect_impl(socket, address, address_length, CAT_TIMEOUT_INVALID, cat_true);

    CAT_LOG_DEBUG_VA(SOCKET, {
        CAT_LOG_DEBUG_D(SOCKET, "try_connect_to(" CAT_SOCKET_ID_FMT ", \"%.*s\", %d) = " CAT_LOG_BOOL_RET_FMT,
            socket->id, (int) name_length, name, port, CAT_LOG_BOOL_RET_C(ret));
    });

    return ret;
}

CAT_API cat_bool_t cat_socket_try_connect_to(cat_socket_t *socket, const char *name, size_t name_length, int port)
{
    CAT_LOG_DEBUG(SOCKET, "try_connect(" CAT_SOCKET_ID_FMT ", \"%.*s\", %d) = " CAT_LOG_UNFINISHED_STR,
        socket->id, (int) name_length, name, port);

    cat_bool_t ret = cat_socket_connect_to_impl(socket, name, name_length, port, CAT_TIMEOUT_INVALID, cat_true);

    CAT_LOG_DEBUG(SOCKET, "try_connect(" CAT_SOCKET_ID_FMT ", \"%.*s\", %d) = " CAT_LOG_BOOL_RET_FMT,
        socket->id, (int) name_length, name, port, CAT_LOG_BOOL_RET_C(ret));

    return ret;
}

#ifdef CAT_SSL
CAT_API void cat_socket_crypto_options_init(cat_socket_crypto_options_t *options, cat_bool_t is_client)
{
    options->is_client = is_client;
    options->peer_name = NULL;
    options->peer_name_check_flags = CAT_SSL_CHECK_HOST_FLAG_NONE;
    options->ca_file = NULL;
    options->ca_path = NULL;
    options->load_ca = NULL;
    options->certificate = NULL;
    options->certificate_key = NULL;
    options->passphrase = NULL;
    options->load_certificate = NULL;
#ifdef CAT_SSL_HAVE_SECURITY_LEVEL
    options->security_level = CAT_SSL_DEFAULT_SECURITY_LEVEL;
#endif
#ifdef CAT_SSL_HAVE_TLS_ALPN
    options->alpn_protocols = NULL;
#endif
    options->protocols = CAT_SSL_PROTOCOLS_DEFAULT;
    options->verify_depth = CAT_SSL_DEFAULT_STREAM_VERIFY_DEPTH;
    options->before_handshake_callback = NULL;
    options->before_handshake_callback_data = NULL;
    options->after_handshake_callback = NULL;
    options->after_handshake_callback_data = NULL;
    options->renegotiation_callback = NULL;
    options->renegotiation_callback_data = NULL;
    options->verify_peer = is_client;
    options->verify_peer_name = is_client;
    options->peer_fingerprints = NULL;
    options->allow_self_signed = cat_false;
    options->no_ticket = cat_false;
    options->no_compression = cat_false;
    options->no_client_ca_list = cat_false;
    options->allow_renegotiation = cat_false;
    options->context = NULL;
}

/* TODO: Support non-blocking SSL handshake? (just for PHP, stupid design) */

static cat_bool_t cat_socket_enable_crypto_impl(cat_socket_t *socket, const cat_socket_crypto_options_t *options, cat_timeout_t timeout)
{
    /* TODO: DTLS support */
    CAT_SOCKET_INTERNAL_GETTER_WITH_IO(socket, socket_i, CAT_SOCKET_IO_FLAG_RDWR, return cat_false);
    CAT_SOCKET_INTERNAL_INET_STREAM_ONLY(socket_i, return cat_false);
    if (unlikely(cat_socket_internal_is_connecting(socket_i))) {
        if (!cat_socket_internal_wait_try_connect(socket, socket_i, &timeout)) {
            return cat_false;
        }
        CAT_SOCKET_INTERNAL_CHECK_IO(socket, socket_i, CAT_SOCKET_IO_FLAG_RDWR, return cat_false);
    }
    if (unlikely(socket_i->ssl != NULL && cat_ssl_is_established(socket_i->ssl))) {
        CAT_SOCKET_INTERNAL_ESTABLISHED_ONCE(socket_i, return cat_false);
    } else {
        CAT_SOCKET_INTERNAL_ESTABLISHED_ONLY(socket_i, return cat_false);
    }
    cat_ssl_t *ssl;
    cat_ssl_context_t *context = NULL;
    cat_buffer_t *rbuffer, *wbuffer;
    cat_socket_crypto_options_t ioptions;
    cat_bool_t use_tmp_context;

    /* check options */
    if (options == NULL) {
        cat_bool_t is_client = !cat_socket_is_server_connection(socket);
        cat_socket_crypto_options_init(&ioptions, is_client);
    } else {
        ioptions = *options;
    }
    if (ioptions.peer_name == NULL) {
        ioptions.peer_name = socket_i->ssl_peer_name;
    }
    if (ioptions.verify_peer_name && ioptions.peer_name == NULL) {
        cat_update_last_error(CAT_EINVAL, "SSL verify peer name is enabled but peer name is empty");
        goto _prepare_error;
    }

    /* check context (TODO: support context from arg?) */
    use_tmp_context = context == NULL;
    if (use_tmp_context) {
        cat_ssl_method_t method;
        if (socket_i->type & CAT_SOCKET_TYPE_FLAG_STREAM) {
            method = CAT_SSL_METHOD_TLS;
        } else /* if (socket->type & CAT_SOCKET_TYPE_FLAG_DGRAM) */ {
            method = CAT_SSL_METHOD_DTLS;
        }
        context = cat_ssl_context_create(method, ioptions.protocols);
        if (unlikely(context == NULL)) {
            goto _prepare_error;
        }
    }

    if (ioptions.verify_peer) {
        if (!ioptions.is_client && !ioptions.no_client_ca_list && ioptions.ca_file != NULL) {
            if (!cat_ssl_context_set_client_ca_list(context, ioptions.ca_file)) {
                goto _setup_error;
            }
        }
        if (ioptions.ca_file != NULL || ioptions.ca_path != NULL) {
            if (!cat_ssl_context_load_verify_locations(context, ioptions.ca_file, ioptions.ca_path)) {
                /* the callback is the fallback, so a missing or failing one is an
                 * error rather than a silent continue with an empty trust store */
                if (ioptions.load_ca == NULL || !ioptions.load_ca(context, &ioptions)) {
                    goto _setup_error;
                }
            }
        } else {
#ifndef CAT_OS_WIN
            /* check context related options */
            if (ioptions.is_client && !cat_ssl_context_set_default_verify_paths(context)) {
                goto _setup_error;
            }
#else
            cat_ssl_context_configure_cert_verify_callback(context);
#endif
        }
        cat_ssl_context_set_verify_depth(context, ioptions.verify_depth);
    }
    if (ioptions.verify_peer || ioptions.verify_peer_name ||
        (ioptions.peer_fingerprints != NULL && ioptions.peer_fingerprints[0].algorithm != NULL)
    ) {
        cat_ssl_context_enable_verify_peer(context);
    } else {
        cat_ssl_context_disable_verify_peer(context);
    }
#ifdef CAT_SSL_HAVE_SECURITY_LEVEL
    /* Certificate loading must use the requested policy, including explicit level zero. */
    cat_ssl_context_set_security_level(context, ioptions.security_level);
#endif
    if (ioptions.load_certificate != NULL) {
        if (!ioptions.load_certificate(context, &ioptions)) {
            goto _setup_error;
        }
    } else {
        if (ioptions.passphrase != NULL) {
            if (!cat_ssl_context_set_passphrase(context, ioptions.passphrase, strlen(ioptions.passphrase))) {
                goto _setup_error;
            }
        }
        if (ioptions.certificate != NULL) {
            if (!cat_ssl_context_set_certificate(context, ioptions.certificate, ioptions.certificate_key)) {
                goto _setup_error;
            }
        }
    }
    if (ioptions.no_ticket) {
        cat_ssl_context_set_no_ticket(context);
    }
    if (ioptions.no_compression) {
        cat_ssl_context_set_no_compression(context);
    }
#ifdef CAT_SSL_HAVE_TLS_ALPN
    if (ioptions.alpn_protocols != NULL) {
        if (!cas_ssl_context_set_alpn_protocols(context, (cat_bool_t) ioptions.is_client, ioptions.alpn_protocols)) {
            goto _setup_error;
        }
    }
#endif
    /* create ssl connection */
    ssl = cat_ssl_create(NULL, context);
    if (use_tmp_context) {
        /* deref/free context */
        cat_ssl_context_close(context);
    }
    if (unlikely(ssl == NULL)) {
        goto _prepare_error;
    }

    /* set state */
    if (!ioptions.is_client) {
        cat_ssl_set_accept_state(ssl);
    } else {
        cat_ssl_set_connect_state(ssl);
    }

    /* connection related options */
    if (ioptions.peer_name != NULL) {
        if (ioptions.is_client) {
            cat_ssl_set_sni_server_name(ssl, ioptions.peer_name);
        }
        if (ioptions.verify_peer_name) {
            ssl->expected_peer_name = cat_strdup(ioptions.peer_name);
            ssl->peer_name_check_flags = ioptions.peer_name_check_flags;
        }
    }
    ssl->verify_peer = ioptions.verify_peer;
    ssl->allow_self_signed = ioptions.allow_self_signed;

    // duplicate peer fingerprints
    if (ioptions.peer_fingerprints != NULL) {
        int count = 0;
        size_t size = 0;
        for (; ioptions.peer_fingerprints[count].algorithm != NULL; count++) {
            size += strlen(ioptions.peer_fingerprints[count].algorithm) + 1;
            size += EVP_MAX_MD_SIZE;
        }
        if (likely(count > 0)) {
            size += sizeof(cat_ssl_peer_fingerprint_t) * (count + 1);
            cat_ssl_peer_fingerprint_t *fps = (cat_ssl_peer_fingerprint_t *) cat_malloc(size);
#if CAT_ALLOC_HANDLE_ERRORS
            if (unlikely(fps == NULL)) {
                goto _ssl_setup_error;
            }
#endif
            char *p = (char *) fps + sizeof(cat_ssl_peer_fingerprint_t) * (count + 1);
            for (int i = 0; i < count; i++) {
                fps[i].algorithm = (const char *)p;
                strcpy(p, ioptions.peer_fingerprints[i].algorithm);
                p += strlen(ioptions.peer_fingerprints[i].algorithm) + 1;
                fps[i].fingerprint = (unsigned char *) p;
                memcpy(p, ioptions.peer_fingerprints[i].fingerprint, EVP_MAX_MD_SIZE);
                p += EVP_MAX_MD_SIZE;
            }
            CAT_ASSERT(p == (char *) fps + size);
            fps[count].algorithm = NULL;
            fps[count].fingerprint = NULL;
            ssl->peer_fingerprints = fps;
        } else {
            ssl->peer_fingerprints = NULL;
        }
    } else {
        ssl->peer_fingerprints = NULL;
    }

    if (!ioptions.is_client && ioptions.allow_renegotiation) {
        cat_ssl_configure_renegotiation(ssl, cat_true,
            ioptions.renegotiation_callback, ioptions.renegotiation_callback_data);
    }

    rbuffer = &ssl->read_buffer;
    wbuffer = &ssl->write_buffer;

    if (ioptions.before_handshake_callback != NULL) {
        if (!ioptions.before_handshake_callback(ssl, ioptions.before_handshake_callback_data)) {
            goto _ssl_setup_error;
        }
    }

    while (1) {
        cat_ssl_ret_t ssl_ret;

        if (rbuffer->length > 0) {
            int nwrite = cat_ssl_write_encrypted_bytes(ssl, rbuffer->value, rbuffer->length);
            if (unlikely(nwrite == CAT_RET_ERROR)) {
                goto _unrecoverable_error;
            }
            if (nwrite > 0) {
                CAT_ASSERT(rbuffer->length >= (size_t) nwrite);
                cat_buffer_truncate_from(rbuffer, (size_t) nwrite, rbuffer->length - (size_t) nwrite);
            }
        }

        ssl_ret = cat_ssl_handshake(ssl);
        if (unlikely(ssl_ret == CAT_SSL_RET_ERROR)) {
            goto _unrecoverable_error;
        }
        CAT_ASSERT(ssl_ret == CAT_SSL_RET_WANT_READ || ssl_ret == CAT_SSL_RET_WANT_WRITE || ssl_ret == CAT_SSL_RET_OK);

        while (BIO_ctrl_pending(ssl->nbio) != 0) {
            int n;
            cat_bool_t ret;
            CAT_ASSERT(wbuffer->size >= wbuffer->length);
            n = cat_ssl_read_encrypted_bytes(
                ssl, wbuffer->value + wbuffer->length, wbuffer->size - wbuffer->length);
            if (unlikely(n == CAT_RET_ERROR)) {
                goto _unrecoverable_error;
            }
            if (n == CAT_RET_NONE) {
                break;
            }
            wbuffer->length += (size_t) n;

            CAT_TIME_WAIT_START() {
                ret = cat_socket_send_ex(socket, wbuffer->value, wbuffer->length, timeout);
            } CAT_TIME_WAIT_END(timeout);
            if (unlikely(!ret)) {
                goto _unrecoverable_error;
            }
            wbuffer->length = 0;
        }

        if (ssl_ret == CAT_SSL_RET_OK) {
            break;
        }

        if (ssl_ret == CAT_SSL_RET_WANT_READ) {
            ssize_t nread;
            if (rbuffer->length > 0 && BIO_ctrl_get_write_guarantee(ssl->nbio) > 0) {
                continue;
            }
            CAT_ASSERT(rbuffer->size >= rbuffer->length);
            if (rbuffer->size - rbuffer->length == 0) {
                if (unlikely(!cat_buffer_extend(rbuffer, rbuffer->size + 1))) {
                    goto _unrecoverable_error;
                }
            }
            CAT_TIME_WAIT_START() {
                nread = cat_socket_recv_ex(
                    socket, rbuffer->value + rbuffer->length, rbuffer->size - rbuffer->length, timeout);
            } CAT_TIME_WAIT_END(timeout);
            if (unlikely(nread <= 0)) {
                if (nread == 0) {
                    cat_update_last_error_by_code(CAT_ECONNRESET);
                }
                goto _unrecoverable_error;
            }
            rbuffer->length += (size_t) nread;
        }
    }

    socket_i->ssl = ssl;

    if (ioptions.after_handshake_callback != NULL) {
        ioptions.after_handshake_callback(ssl, cat_true, ioptions.after_handshake_callback_data);
    }
    return cat_true;

    _unrecoverable_error:
    if (ioptions.after_handshake_callback != NULL) {
        ioptions.after_handshake_callback(ssl, cat_false, ioptions.after_handshake_callback_data);
    }
    cat_socket_internal_unrecoverable_io_error(socket_i);
    _ssl_setup_error:
    cat_ssl_close(ssl);
    if (0) {
        _setup_error:
        cat_ssl_context_close(context);
    }
    _prepare_error:
    cat_update_last_error_with_previous("Socket enable crypto failed");

    return cat_false;
}

CAT_API cat_bool_t cat_socket_enable_crypto(cat_socket_t *socket, const cat_socket_crypto_options_t *options)
{
    return cat_socket_enable_crypto_ex(socket, options, cat_socket_get_handshake_timeout_fast(socket));
}

CAT_API cat_bool_t cat_socket_resume_renegotiation(cat_socket_t *socket, cat_bool_t allow)
{
    CAT_SOCKET_INTERNAL_GETTER(socket, socket_i, return cat_false);
    cat_ssl_t *ssl = socket_i->ssl;
    if (ssl == NULL) {
        cat_update_last_error(CAT_EINVAL, "Socket is not encrypted");
        return cat_false;
    }
    if (!cat_ssl_resume_renegotiation(ssl, allow)) {
        return cat_false;
    }
    if (allow) {
        while (1) {
            cat_bool_t had_control_data = BIO_ctrl_pending(ssl->nbio) != 0;
            if (!cat_socket_internal_ssl_flush_control(socket_i, 0, cat_false)) {
                cat_socket_internal_unrecoverable_io_error(socket_i);
                return cat_false;
            }
            if (!had_control_data || !SSL_in_init(ssl->connection)) {
                break;
            }
            cat_ssl_ret_t ret = cat_ssl_handshake(ssl);
            if (unlikely(ret == CAT_SSL_RET_ERROR)) {
                cat_socket_internal_unrecoverable_io_error(socket_i);
                return cat_false;
            }
            if (ret == CAT_SSL_RET_WANT_READ) {
                if (!cat_socket_internal_ssl_flush_control(socket_i, 0, cat_false)) {
                    cat_socket_internal_unrecoverable_io_error(socket_i);
                    return cat_false;
                }
                break;
            }
        }
    }
    return cat_true;
}

static inline const char *cat_socket_crypto_options_str(const cat_socket_crypto_options_t *options, char **options_str)
{
    if (options == NULL) {
        return "(null)";
    }

    cat_buffer_t fp_buffer;
    cat_buffer_create(&fp_buffer, 256);
    cat_buffer_append_str(&fp_buffer, "{ ");
    if (options->peer_fingerprints) {
        for (int i = 0; options->peer_fingerprints[i].algorithm != NULL; i++) {
            cat_buffer_append_str(&fp_buffer, options->peer_fingerprints[i].algorithm);
            cat_buffer_append_str(&fp_buffer, ": ");
            // this show all bytes in the fingerprint
            // i'm too lazy to show different length of fingerprints
            for (size_t j = 0; j < EVP_MAX_MD_SIZE; j++) {
                cat_buffer_append_printf(&fp_buffer, "%02X:", options->peer_fingerprints[i].fingerprint[j]);
            }
            cat_buffer_truncate_from(&fp_buffer, 0, fp_buffer.length - 1);
            cat_buffer_append_str(&fp_buffer, ",");
        }
    }
    if (fp_buffer.length > 2) {
        cat_buffer_truncate_from(&fp_buffer, 0, fp_buffer.length - 1);
    }
    cat_buffer_append_str(&fp_buffer, " }");

    char *protocols_str = cat_ssl_protocols_str(options->protocols);

    *options_str = cat_sprintf(
        "{ "
            "peer_name: \"%s\", "
            "verify_peer_fingerprint: %s, "
            "ca_file: \"%s\", "
            "ca_path: \"%s\", "
            "load_ca: %p, "
            "certificate: \"%s\", "
            "certificate_key: \"%s\", "
            "passphrase: %s, "
            "load_certificate: %p, "
            "protocols: %s, "
            "verify_depth: %d, "
            "is_client: %s, "
            "verify_peer: %s, "
            "verify_peer_name: %s, "
            "allow_self_signed: %s, "
            "no_ticket: %s, "
            "no_compression: %s, "
            "no_client_ca_list: %s"
        " }",
        CAT_NULLABLE_STR_C(options->peer_name),
        cat_buffer_export_str(&fp_buffer),
        CAT_NULLABLE_STR_C(options->ca_file),
        CAT_NULLABLE_STR_C(options->ca_path),
        options->load_ca,
        CAT_NULLABLE_STR_C(options->certificate),
        CAT_NULLABLE_STR_C(options->certificate_key),
        options->passphrase ? "<REDEACTED>" : "(not set)",
        options->load_certificate,
        protocols_str,
        options->verify_depth,
        cat_bool_str((cat_bool_t) options->is_client),
        cat_bool_str((cat_bool_t) options->verify_peer),
        cat_bool_str((cat_bool_t) options->verify_peer_name),
        cat_bool_str((cat_bool_t) options->allow_self_signed),
        cat_bool_str((cat_bool_t) options->no_ticket),
        cat_bool_str((cat_bool_t) options->no_compression),
        cat_bool_str((cat_bool_t) options->no_client_ca_list)
    );

    cat_buffer_str_free(protocols_str);
    cat_buffer_str_free(fp_buffer.value);

    return *options_str;
}

CAT_API cat_bool_t cat_socket_enable_crypto_ex(cat_socket_t *socket, const cat_socket_crypto_options_t *options, cat_timeout_t timeout)
{
#ifdef CAT_ENABLE_DEBUG_LOG
    cat_socket_crypto_options_t log_options = { 0 };
    char *options_str = NULL;
#endif
    CAT_LOG_DEBUG_VA(SOCKET, {
        if (options == NULL) {
            cat_socket_crypto_options_init(&log_options, !cat_socket_is_server_connection(socket));
        } else {
            log_options = *options;
        }
        CAT_LOG_DEBUG_D(SOCKET, "enable_crypto(" CAT_SOCKET_ID_FMT ", " \
            "options: %s, " CAT_TIMEOUT_FMT ") = " CAT_LOG_UNFINISHED_STR,
            socket->id, cat_socket_crypto_options_str(&log_options, &options_str), timeout);
        cat_free(options_str);
    });

    cat_bool_t ret = cat_socket_enable_crypto_impl(socket, options, timeout);

    CAT_LOG_DEBUG_VA(SOCKET, {
        CAT_LOG_DEBUG_D(SOCKET, "enable_crypto(" CAT_SOCKET_ID_FMT ", " \
            "options: %s, " CAT_TIMEOUT_FMT ") = " CAT_LOG_BOOL_RET_FMT,
            socket->id, cat_socket_crypto_options_str(&log_options, &options_str), timeout, CAT_LOG_BOOL_RET_C(ret));
        cat_free(options_str);
    });

    return ret;
}

#if 0
/* TODO: BIO SSL shutdown
 * we must cancel all IO operations and mark this socket unavailable temporarily,
 * then read or write on it to shutdown SSL connection */
CAT_API cat_bool_t cat_socket_disable_crypto(cat_socket_t *socket)
{
    if (!cat_socket_is_encrypted(socket)) {
        return cat_true;
    }
    CAT_SOCKET_INTERNAL_GETTER_WITH_IO(socket, socket_i, CAT_SOCKET_IO_FLAG_RDWR, return cat_false);
    cat_ssl_t *ssl = socket_i->ssl;

    while (1) {
        cat_ssl_ret_t ret = cat_ssl_shutdown(ssl);
        if (ret == 1) {
            cat_ssl_close(ssl);
            return cat_true;
        }
        // read or write...
    }
}
#endif
#endif

static int cat_socket_internal_getname(const cat_socket_internal_t *socket_i, cat_sockaddr_t *address, cat_socklen_t *address_length, cat_bool_t is_peer)
{
    cat_socket_type_t type = socket_i->type;
    cat_sockaddr_info_t *cache = !is_peer ? socket_i->cache.sockname : socket_i->cache.peername;
    int error;

    if (address_length != NULL && ((int) *address_length) < 0) {
        error = CAT_EINVAL;
    } else if (cache != NULL) {
        /* use cache */
        error = cat_sockaddr_copy(address, address_length, &cache->address.common, cache->length);
    } else {
        error = CAT_EAFNOSUPPORT;
        if (type & CAT_SOCKET_TYPE_FLAG_INET) {
            int length = *address_length; /* sizeof(cat_socklen_t) is not always equal to sizeof(int) */
            if ((type & CAT_SOCKET_TYPE_TCP) == CAT_SOCKET_TYPE_TCP)  {
                if (!is_peer) {
                    error = uv_tcp_getsockname(&socket_i->u.tcp, address, &length);
                } else {
                    error = uv_tcp_getpeername(&socket_i->u.tcp, address, &length);
                }
            } else if ((type & CAT_SOCKET_TYPE_UDP) == CAT_SOCKET_TYPE_UDP) {
                if (!is_peer) {
                    error = uv_udp_getsockname(&socket_i->u.udp, address, &length);
                } else {
                    error = uv_udp_getpeername(&socket_i->u.udp, address, &length);
                }
            }
            *address_length = length;
        } else if (type & CAT_SOCKET_TYPE_FLAG_LOCAL) {
            cat_sockaddr_local_t local;
            size_t length = sizeof(local.sl_path);
            if (!is_peer) {
                error = uv_pipe_getsockname(&socket_i->u.pipe, local.sl_path, &length);
            } else {
                error = uv_pipe_getpeername(&socket_i->u.pipe, local.sl_path, &length);
            }
            if (error == 0 || error == CAT_ENOBUFS) {
                local.sl_family = AF_LOCAL;
                /* Notice: the returned length no longer includes the terminating null byte,
                * and the buffer is not null terminated only if it's linux abstract name. */
                length = CAT_SOCKADDR_HEADER_LENGTH + length + !cat_sockaddr_is_linux_abstract_name(local.sl_path, length);
                memcpy(address, &local, CAT_MIN((size_t) *address_length, length));
                *address_length = (cat_socklen_t) length;
            }
        }
    }

    return error;
}

static const cat_sockaddr_info_t *cat_socket_internal_getname_fast(cat_socket_internal_t *socket_i, cat_bool_t is_peer, int *error_ptr)
{
    cat_sockaddr_info_t *cache, **cache_ptr;
    cat_sockaddr_info_t tmp;
    size_t size;
    int error = 0;

    if (!is_peer) {
        cache_ptr = &socket_i->cache.sockname;
    } else {
        cache_ptr = &socket_i->cache.peername;
    }
    cache = *cache_ptr;
    if (cache != NULL) {
        goto _out;
    }
    tmp.length = sizeof(tmp.address);
    error = cat_socket_internal_getname(socket_i, &tmp.address.common, &tmp.length, is_peer);
    if (unlikely(error != 0 && error != CAT_ENOSPC)) {
        goto _out;
    }
    size = offsetof(cat_sockaddr_info_t, address) + tmp.length;
    cache = (cat_sockaddr_info_t *) cat_malloc(size);
#if CAT_ALLOC_HANDLE_ERRORS
    if (unlikely(cache == NULL)) {
        error = cat_translate_sys_error(cat_sys_errno);
        goto _out;
    }
#endif
    if (error != 0) {
        /* ENOSPC, retry now */
        error = cat_socket_internal_getname(socket_i, &cache->address.common, &cache->length, is_peer);
        if (unlikely(error != 0)) {
            /* almost impossible */
            cat_free(cache);
            goto _out;
        }
    } else {
        memcpy(cache, &tmp, size);
    }
    *cache_ptr = cache;

    _out:
    if (error_ptr != NULL) {
        *error_ptr = error;
    }
    if (unlikely(error != 0)) {
        return NULL;
    }
    return cache;
}

CAT_API cat_bool_t cat_socket_getname(const cat_socket_t *socket, cat_sockaddr_t *address, cat_socklen_t *address_length, cat_bool_t is_peer)
{
    CAT_SOCKET_INTERNAL_GETTER(socket, socket_i, return cat_false);
    int error;

    error = cat_socket_internal_getname(socket_i, address, address_length, is_peer);

    if (unlikely(error != 0)) {
        cat_update_last_error_with_reason(error, "Socket get%sname failed", !is_peer ? "sock" : "peer");
        return cat_false;
    }

    return cat_true;
}

CAT_API cat_bool_t cat_socket_getsockname(const cat_socket_t *socket, cat_sockaddr_t *address, cat_socklen_t *length)
{
    return cat_socket_getname(socket, address, length, cat_false);
}

CAT_API cat_bool_t cat_socket_getpeername(const cat_socket_t *socket, cat_sockaddr_t *address, cat_socklen_t *length)
{
    return cat_socket_getname(socket, address, length, cat_true);
}

CAT_API const cat_sockaddr_info_t *cat_socket_getname_fast(cat_socket_t *socket, cat_bool_t is_peer)
{
    CAT_SOCKET_INTERNAL_GETTER(socket, socket_i, return NULL);
    const cat_sockaddr_info_t *cache;
    int error;

    cache = cat_socket_internal_getname_fast(socket_i, is_peer, &error);

    if (cache == NULL) {
        cat_update_last_error_with_reason(error, "Socket get%sname fast failed", !is_peer ? "sock" : "peer");
    }

    return cache;
}

CAT_API const cat_sockaddr_info_t *cat_socket_getsockname_fast(cat_socket_t *socket)
{
    return cat_socket_getname_fast(socket, cat_false);
}

CAT_API const cat_sockaddr_info_t *cat_socket_getpeername_fast(cat_socket_t *socket)
{
    return cat_socket_getname_fast(socket, cat_true);
}

#ifdef CAT_SSL
typedef struct cat_socket_ssl_read_waiter_s {
    cat_queue_node_t node;
    cat_coroutine_t *coroutine;
    const cat_socket_t *owner;
} cat_socket_ssl_read_waiter_t;
#endif

typedef struct cat_socket_read_context_s {
    cat_bool_t once;
    char *buffer;
    size_t size;
    size_t nread;
    cat_sockaddr_t *address;
    cat_socklen_t *address_length;
    ssize_t error;
#ifdef CAT_SSL
    cat_bool_t is_writer_read;
    cat_queue_t ssl_waiters;
#endif
} cat_socket_read_context_t;

static void cat_socket_read_alloc_callback(uv_handle_t *handle, size_t suggested_size, uv_buf_t *buf)
{
    (void) suggested_size;
    cat_socket_internal_t *socket_i = cat_container_of(handle, cat_socket_internal_t, u.handle);
    cat_socket_read_context_t *context = (cat_socket_read_context_t *) socket_i->context.io.read.data.ptr;

    buf->base = context->buffer + context->nread;
    buf->len =  (cat_socket_vector_length_t) (context->size - context->nread);
}

static void cat_socket_read_callback(uv_stream_t *stream, ssize_t nread, const uv_buf_t *buf)
{
    (void) buf;
    cat_socket_internal_t *socket_i = cat_container_of(stream, cat_socket_internal_t, u.stream);
    cat_socket_read_context_t *context = (cat_socket_read_context_t *) socket_i->context.io.read.data.ptr;

    CAT_ASSERT(context != NULL);

    /* 0 == EAGAIN */
    if (nread == 0) {
        return;
    }

    if (nread > 0) {
        context->nread += nread;
    }
    if (unlikely(nread == CAT_EOF)) {
        if (!context->once && context->nread != context->size) {
            context->error = CAT_ECONNRESET;
        } else {
            /* connection closed normally */
            context->error = 0;
        }
    } else if (unlikely(nread < 0 && nread != CAT_ENOBUFS)) {
        /* io error */
        context->error = nread;
    } else {
        /* success (may buffer full) or eof */
        context->error = 0;
    }
    /* read once or buffer full (got all data) or error occurred */
    if (context->once || context->nread == context->size || context->error != 0) {
        cat_coroutine_t *coroutine = socket_i->context.io.read.coroutine;
        CAT_ASSERT(coroutine != NULL);
        cat_coroutine_schedule(coroutine, SOCKET, "Stream read");
    }
}

static void cat_socket_udp_recv_callback(uv_udp_t *udp, ssize_t nread, const uv_buf_t *buf, const struct sockaddr *address, unsigned flags)
{
    (void) buf;
    (void) flags;
    cat_socket_internal_t *socket_i = cat_container_of(udp, cat_socket_internal_t, u.udp);
    cat_socket_read_context_t *context = (cat_socket_read_context_t *) socket_i->context.io.read.data.ptr;

    CAT_ASSERT(context != NULL);

    /* FIXME: flags & UV_UDP_PARTIAL */
    if (unlikely(nread == 0 && address == NULL)) {
        return; // EAGAIN (if address is non-empty, it is a empty UDP packet)
    }
    if (address != NULL) {
        cat_socklen_t address_length;
        switch (address->sa_family) {
            case AF_INET:
                address_length = sizeof(struct sockaddr_in);
                break;
            case AF_INET6:
                address_length = sizeof(struct sockaddr_in6);
                break;
#ifdef CAT_OS_UNIX_LIKE
            case AF_UNIX:
                address_length = sizeof(struct sockaddr_un);
                break;
#endif
            default:
                address_length = 0;
        }
        /* it can handle empty context->address internally */
        (void) cat_sockaddr_copy(context->address, context->address_length, address, address_length);
    } else {
        if (context->address_length != NULL) {
            *context->address_length = 0;
        }
    }
    if (nread >= 0) {
        context->nread = nread;
        context->error = 0;
    } else {
        context->error = nread;
    }
    do {
        cat_coroutine_t *coroutine = socket_i->context.io.read.coroutine;
        CAT_ASSERT(coroutine != NULL);
        cat_coroutine_schedule(coroutine, SOCKET, "UDP recv");
    } while (0);
}

#ifdef CAT_OS_UNIX_LIKE
static int cat_socket_internal_udg_wait_readable(cat_socket_internal_t *socket_i, cat_socket_fd_t fd, cat_timeout_t timeout)
{
    cat_ret_t ret;
    if (socket_i->u.udg.readfd == CAT_OS_INVALID_FD) {
        socket_i->u.udg.readfd = dup(fd);
        if (unlikely(socket_i->u.udg.readfd == CAT_OS_INVALID_FD)) {
            return cat_translate_sys_error(cat_sys_errno);
        }
    }
    socket_i->context.io.read.coroutine = CAT_COROUTINE_G(current);
    socket_i->io_flags |= CAT_SOCKET_IO_FLAG_READ;
    ret = cat_poll_one_ex(socket_i->u.udg.readfd, POLLIN, NULL, timeout, CAT_POLL_FLAG_RETRY_ON_INTERRUPT);
    socket_i->io_flags ^= CAT_SOCKET_IO_FLAG_READ;
    socket_i->context.io.read.coroutine = NULL;
    if (ret == CAT_RET_OK) {
        return 0;
    } else if (ret == CAT_RET_NONE) {
        return CAT_ETIMEDOUT;
    } else {
        return CAT_EPREV;
    }
}
#endif

static cat_always_inline cat_bool_t cat_socket_internal_support_inline_read(const cat_socket_internal_t *socket_i)
{
    return socket_i->u.handle.type != UV_TTY &&
           !(socket_i->u.handle.type == UV_NAMED_PIPE && socket_i->u.pipe.ipc);
}

static cat_always_inline void cat_socket_clamp_address_length(cat_socklen_t *address_length, cat_socklen_t capacity)
{
    if (*address_length > capacity) {
        *address_length = capacity;
    }
}

static ssize_t cat_socket_internal_read_raw_ex(
    cat_socket_internal_t *socket_i,
    char *buffer, size_t size,
    cat_sockaddr_t *address, cat_socklen_t *address_length,
    cat_timeout_t timeout,
    cat_bool_t once,
    size_t *commit_length,
    cat_bool_t is_writer_read
)
{
    cat_bool_t is_dgram = (socket_i->type & CAT_SOCKET_TYPE_FLAG_DGRAM);
    cat_bool_t is_udp = ((socket_i->type & CAT_SOCKET_TYPE_UDP) == CAT_SOCKET_TYPE_UDP);
#ifdef CAT_OS_UNIX_LIKE
    cat_bool_t is_udg = (socket_i->type & CAT_SOCKET_TYPE_UDG) == CAT_SOCKET_TYPE_UDG;
#endif
    size_t nread = 0;
    ssize_t error;

    if (unlikely(size == 0)) {
        error = CAT_ENOBUFS;
        goto _error;
    }

    if (!is_dgram) {
        if (unlikely(address_length != NULL)) {
            *address_length = 0;
        }
    } else {
        once = cat_true;
    }

#ifdef CAT_OS_UNIX_LIKE /* Do not inline read on WIN, proactor way is faster */
    /* the kernel may report an address longer than the buffer that was offered, in which
     * case the reported length can not be handed back to the caller */
    const cat_socklen_t address_capacity = address_length != NULL ? *address_length : 0;
    cat_bool_t skip_inline_read = cat_false;
    if (timeout != 0) {
        cat_event_round_t current_round = cat_event_get_round();
        if (CAT_SOCKET_G(inline_read_round) != current_round) {
            CAT_SOCKET_G(inline_read_round) = current_round;
            CAT_SOCKET_G(inline_read_count) = 0;
        } else if (unlikely(CAT_SOCKET_G(inline_read_count) >= CAT_SOCKET_MAX_INLINE_READS)) {
            skip_inline_read = cat_true;
            uv_update_time(&CAT_EVENT_G(loop));
        }
    }
    /* Notice: when IO is low/slow, this is de-optimization,
     * because recv usually returns EAGAIN error,
     * and there is an additional system call overhead */
    if (likely(cat_socket_internal_support_inline_read(socket_i))) {
        cat_socket_fd_t fd = cat_socket_internal_get_fd_fast(socket_i);
        if (unlikely(fd == CAT_SOCKET_INVALID_FD)) {
            CAT_ASSERT(is_dgram && "only dgram fd creation is lazy");
        } else while (1) {
            if (likely(!skip_inline_read)) {
                while (1) {
                    if (socket_i->flags & CAT_SOCKET_INTERNAL_FLAG_NOT_SOCK) {
                        error = read(fd, buffer + nread, size - nread);
                    } else if (!is_dgram) {
                        error = recv(fd, buffer + nread, size - nread, 0);
                    } else {
                        error = recvfrom(fd, buffer, size, 0, address, address_length);
                    }
                    if (error >= 0 && is_dgram && address_length != NULL) {
                        cat_socket_clamp_address_length(address_length, address_capacity);
                    }
                    if (error < 0) {
                        if (likely(cat_sys_errno == EAGAIN)) {
                            break;
                        }
                        if (unlikely(cat_sys_errno == EINTR)) {
                            continue;
                        }
                        if (unlikely(cat_sys_errno == ENOTSOCK)) {
                            socket_i->flags |= CAT_SOCKET_INTERNAL_FLAG_NOT_SOCK;
                            continue;
                        }
                        error = cat_translate_sys_error(cat_sys_errno);
                        goto _error;
                    }
                    if (once) {
                        nread = (size_t) error;
                        goto _out;
                    }
                    nread += error;
                    if (nread == size) {
                        goto _out;
                    }
                    if (error == 0) {
                        error = CAT_ECONNRESET;
                        goto _error;
                    }
                    break; /* next call must be EAGAIN */
                }
            }
            skip_inline_read = cat_false;
            if (is_udg) {
                error = cat_socket_internal_udg_wait_readable(socket_i, fd, timeout);
                if (unlikely(error != 0)) {
                    if (error != CAT_EPREV) {
                        goto _error;
                    } else {
                        goto _wait_error;
                    }
                } else {
                    continue;
                }
            }
            break;
        }
    }
#endif

    /* async read */
    {
        cat_socket_read_context_t context;
        cat_bool_t ret;
        /* construct context */
        context.once = once;
        context.buffer = buffer;
        context.size = size;
        context.nread = (size_t) nread;
        if (is_dgram) {
            context.address = address;
            context.address_length = address_length;
        }
        context.error = CAT_ECANCELED;
#ifdef CAT_SSL
        context.is_writer_read = is_writer_read;
        cat_queue_init(&context.ssl_waiters);
#else
        (void) is_writer_read;
#endif
        /* wait */
        socket_i->context.io.read.data.ptr = &context;
        socket_i->context.io.read.coroutine = CAT_COROUTINE_G(current);
        socket_i->io_flags |= CAT_SOCKET_IO_FLAG_READ;
        /* Notice: we must put (read/recv)_start here,
         * because read_alloc_callback may triggered immediately on Windows,
         * and it requires some data from context. */
        if (!is_udp) {
            error = uv_read_start(&socket_i->u.stream, cat_socket_read_alloc_callback, cat_socket_read_callback);
        } else {
            error = uv_udp_recv_start(&socket_i->u.udp, cat_socket_read_alloc_callback, cat_socket_udp_recv_callback);
        }
        ret = error == 0 && cat_time_wait(timeout);
        socket_i->io_flags ^= CAT_SOCKET_IO_FLAG_READ;
        socket_i->context.io.read.coroutine = NULL;
        socket_i->context.io.read.data.ptr = NULL;
        if (unlikely(error != 0)) {
            goto _error;
        }
        /* read stop after wait done */
        if (!is_udp) {
            uv_read_stop(&socket_i->u.stream);
        } else {
            uv_udp_recv_stop(&socket_i->u.udp);
        }
        if (ret) {
            nread = context.nread;
        }
        if (commit_length != NULL && nread != 0) {
            *commit_length += nread;
            commit_length = NULL;
        }
#ifdef CAT_SSL
        {
            cat_queue_node_t *waiter_node;
            while ((waiter_node = cat_queue_front(&context.ssl_waiters)) != NULL) {
                cat_socket_ssl_read_waiter_t *waiter =
                    cat_queue_data(waiter_node, cat_socket_ssl_read_waiter_t, node);
                cat_queue_remove(waiter_node);
                cat_queue_init(waiter_node);
                cat_coroutine_schedule(waiter->coroutine, SOCKET, "SSL read waiter");
            }
        }
#endif
        /* handle error */
        if (unlikely(!ret)) {
            goto _wait_error;
        }
        error = context.error;
        if (unlikely(error != 0)) {
            goto _error;
        }
    }

    return (ssize_t) nread;

#ifdef CAT_OS_UNIX_LIKE
    _out:
    {
        cat_event_round_t current_round = cat_event_get_round();
        if (CAT_SOCKET_G(inline_read_round) != current_round) {
            CAT_SOCKET_G(inline_read_round) = current_round;
            CAT_SOCKET_G(inline_read_count) = 1;
        } else {
            CAT_SOCKET_G(inline_read_count)++;
        }
    }
    if (commit_length != NULL && nread != 0) {
        *commit_length += nread;
    }
    return (ssize_t) nread;
#endif

    _error:
    if (error == CAT_ECANCELED) {
        cat_update_last_error(CAT_ECANCELED, "Socket read has been canceled");
    } else if (1) {
        cat_update_last_error_with_reason((cat_errno_t) error, "Socket read %s", nread != 0 ? "uncompleted" : "failed");
    } else {
        _wait_error:
        cat_update_last_error_with_previous("Socket read wait failed");
    }
    if (nread != 0) {
        /* for possible data */
        if (commit_length != NULL) {
            *commit_length += nread;
        }
        return (ssize_t) nread;
    } else {
        if (is_dgram && address_length != NULL) {
            *address_length = 0;
        }
        return -1;
    }
}

static cat_always_inline ssize_t cat_socket_internal_read_raw(
    cat_socket_internal_t *socket_i,
    char *buffer, size_t size,
    cat_sockaddr_t *address, cat_socklen_t *address_length,
    cat_timeout_t timeout,
    cat_bool_t once
)
{
    return cat_socket_internal_read_raw_ex(
        socket_i, buffer, size, address, address_length, timeout, once, NULL, cat_false
    );
}

static ssize_t cat_socket_internal_try_recv_raw(
    cat_socket_internal_t *socket_i,
    char *buffer, size_t size,
    cat_sockaddr_t *address, cat_socklen_t *address_length
)
{
    cat_socket_fd_t fd;
    ssize_t nread;
    const cat_socklen_t address_capacity = address_length != NULL ? *address_length : 0;

    if (unlikely(!cat_socket_internal_support_inline_read(socket_i))) {
        return CAT_EMISUSE;
    }
    fd = cat_socket_internal_get_fd_fast(socket_i);
    if (unlikely(fd == CAT_SOCKET_INVALID_FD)) {
        return CAT_EBADF;
    }

    while (1) {
        nread = recvfrom(
            fd, buffer, (cat_socket_recv_length_t) size, 0,
            address, address_length
        );
        if (nread >= 0 && address_length != NULL) {
            cat_socket_clamp_address_length(address_length, address_capacity);
        }
        if (nread < 0) {
#ifdef CAT_OS_UNIX_LIKE
            if (unlikely(cat_sys_errno == EINTR)) {
                continue;
            }
#endif
            return cat_translate_sys_error(cat_sys_errno);
        }
        break;
    }

    return nread;
}

#ifdef CAT_SSL
typedef struct cat_socket_ssl_control_write_s {
    uv_write_t request;
    char data[];
} cat_socket_ssl_control_write_t;

static void cat_socket_ssl_control_write_callback(uv_write_t *request, int status)
{
    cat_socket_internal_t *socket_i = (cat_socket_internal_t *) request->data;
    /* libuv delivers canceled write callbacks before freeing the closed handle. */
    if (unlikely(status != 0) && !(socket_i->flags & CAT_SOCKET_INTERNAL_FLAG_CLOSED)) {
        cat_socket_internal_unrecoverable_io_error(socket_i);
    }
    cat_free(request);
}

static cat_bool_t cat_socket_internal_ssl_flush_control(
    cat_socket_internal_t *socket_i, cat_timeout_t timeout, cat_bool_t blocked)
{
    cat_ssl_t *ssl = socket_i->ssl;
    /* SSL_read can produce handshake replies and alerts. Application writes
     * cannot be relied on to flush them, including on a read-only connection. */
    while (BIO_ctrl_pending(ssl->nbio) != 0) {
        cat_socket_ssl_control_write_t *write = (cat_socket_ssl_control_write_t *)
            cat_malloc(sizeof(*write) + CAT_SSL_BUFFER_SIZE);
#if CAT_ALLOC_HANDLE_ERRORS
        if (unlikely(write == NULL)) {
            cat_update_last_error_of_syscall("Malloc for TLS control data failed");
            return cat_false;
        }
#endif
        int length = cat_ssl_read_encrypted_bytes(ssl, write->data, CAT_SSL_BUFFER_SIZE);
        if (unlikely(length <= 0)) {
            cat_free(write);
            return cat_false;
        }
        cat_socket_write_vector_t vector = cat_socket_write_vector_init(write->data, (cat_socket_vector_length_t) length);
        if (blocked) {
            cat_bool_t ret;
            CAT_TIME_WAIT_START() {
                ret = cat_socket_internal_write_raw(socket_i, &vector, 1, NULL, 0, NULL, timeout);
            } CAT_TIME_WAIT_END(timeout);
            cat_free(write);
            if (unlikely(!ret)) {
                return cat_false;
            }
        } else {
            /* Own the bytes until uv_write completes; do not reuse the existing
             * write_buffer while an application write is still queued. */
            write->request.data = socket_i;
            int error = uv_write(&write->request, &socket_i->u.stream,
                (const uv_buf_t *) &vector, 1, cat_socket_ssl_control_write_callback);
            if (unlikely(error != 0)) {
                cat_free(write);
                cat_update_last_error_with_reason(error, "TLS control write failed");
                return cat_false;
            }
        }
    }
    return cat_true;
}

static cat_bool_t cat_socket_internal_wait_ssl_read(
    const cat_socket_t *owner,
    cat_socket_internal_t *socket_i,
    cat_timeout_t *timeout,
    cat_bool_t is_write
)
{
    cat_socket_read_context_t *read_context =
        (cat_socket_read_context_t *) socket_i->context.io.read.data.ptr;
    cat_socket_ssl_read_waiter_t waiter;
    cat_bool_t ret;

    CAT_ASSERT(read_context != NULL);
    waiter.coroutine = CAT_COROUTINE_G(current);
    waiter.owner = owner;
    cat_queue_push_back(&read_context->ssl_waiters, &waiter.node);
    if (is_write) {
        socket_i->io_flags |= CAT_SOCKET_IO_FLAG_WRITE;
        cat_queue_push_back(&socket_i->context.io.write.coroutines, &waiter.coroutine->waiter.node);
    }
    CAT_TIME_WAIT_START() {
        ret = cat_time_wait(*timeout);
    } CAT_TIME_WAIT_END(*timeout);
    cat_queue_remove(&waiter.node);
    if (is_write) {
        cat_queue_remove(&waiter.coroutine->waiter.node);
        if (cat_queue_empty(&socket_i->context.io.write.coroutines)) {
            socket_i->io_flags ^= CAT_SOCKET_IO_FLAG_WRITE;
        }
    }
    if (unlikely(!ret)) {
        cat_update_last_error_with_previous(is_write ? "Socket write wait failed" : "Socket read wait failed");
        return cat_false;
    }
    if (unlikely((socket_i->flags & CAT_SOCKET_INTERNAL_FLAG_CLOSED) ||
                 (owner != NULL && !cat_socket_internal_has_owner(socket_i, owner)))) {
        cat_update_last_error(CAT_ECANCELED, is_write ? "Socket write has been canceled" : "Socket read has been canceled");
        return cat_false;
    }

    return cat_true;
}

static ssize_t cat_socket_internal_read_decrypted(
    cat_socket_internal_t *socket_i,
    char *buffer, size_t size,
    cat_sockaddr_t *address, cat_socklen_t *address_length,
    cat_timeout_t timeout,
    cat_bool_t once
)
{
    cat_ssl_t *ssl = socket_i->ssl; CAT_ASSERT(ssl != NULL);
    cat_buffer_t *read_buffer = &ssl->read_buffer;
    size_t nread = 0;
    cat_bool_t eof;

    while (1) {
        size_t out_length = size - nread;
        ssize_t n;

        if (!cat_ssl_decrypt(ssl, buffer + nread, &out_length, &eof)) {
            cat_update_last_error_with_previous("Socket SSL decrypt failed");
            goto _error;
        }
        if (ssl->flags & CAT_SSL_FLAG_RENEGOTIATION_PAUSED) {
            return (ssize_t) (nread + out_length);
        }

        cat_bool_t had_control_data = BIO_ctrl_pending(ssl->nbio) != 0;
        if (!eof) {
            cat_bool_t ret;
            CAT_TIME_WAIT_START() {
                ret = cat_socket_internal_ssl_flush_control(socket_i, timeout, cat_true);
            } CAT_TIME_WAIT_END(timeout);
            if (unlikely(!ret)) {
                cat_socket_internal_unrecoverable_io_error(socket_i);
                goto _error;
            }
            if (unlikely(socket_i->context.io.read.owner != NULL &&
                         !cat_socket_internal_has_owner(socket_i, socket_i->context.io.read.owner))) {
                cat_update_last_error(CAT_ECANCELED, "Socket read has been canceled");
                goto _error;
            }
        }

        if (out_length > 0) {
            nread += out_length;
            if (once) {
                break;
            }
            if (nread == size) {
                break;
            }
        }
        if (eof) {
            if (once) {
                /* do not treat it as error */
                break;
            }
            goto _error;
        }
        if (had_control_data) {
            /* A large handshake may need several write-BIO fills. Retry TLS
             * processing before waiting for a peer that still needs our reply. */
            continue;
        }

        if (socket_i->io_flags & CAT_SOCKET_IO_FLAG_READ) {
            /* A concurrent encrypted write started a raw read while this reader
             * flushed TLS control frames, so wait for that raw read instead of
             * starting a second one on the same stream */
            if (!cat_socket_internal_wait_ssl_read(socket_i->context.io.read.owner, socket_i, &timeout, cat_false)) {
                goto _error;
            }
            continue;
        }

        CAT_TIME_WAIT_START() {
            n = cat_socket_internal_read_raw_ex(
                socket_i, read_buffer->value + read_buffer->length, read_buffer->size - read_buffer->length,
                address, address_length, timeout, cat_true, &read_buffer->length, cat_false
            );
        } CAT_TIME_WAIT_END(timeout);

        if (unlikely(n <= 0)) {
            if (once && n == 0) {
                /* do not treat it as error */
                break;
            }
            goto _error;
        }
    }

    return (ssize_t) nread;

    _error:
    cat_socket_internal_ssl_recoverability_check(socket_i);
    if (nread == 0) {
        return -1;
    }
    return (ssize_t) nread;
}

static ssize_t cat_socket_internal_try_recv_decrypted(
    cat_socket_internal_t *socket_i,
    char *buffer, size_t size,
    cat_sockaddr_t *address, cat_socklen_t *address_length
)
{
    cat_ssl_t *ssl = socket_i->ssl; CAT_ASSERT(ssl != NULL);
    cat_buffer_t *read_buffer = &ssl->read_buffer;

    while (1) {
        size_t out_length = size;
        ssize_t nread;
        cat_errno_t error = 0;
        cat_bool_t decrypted, eof;
        cat_bool_t had_control_data;

        CAT_PROTECT_LAST_ERROR_START() {
            decrypted = cat_ssl_decrypt(ssl, buffer, &out_length, &eof);
            had_control_data = BIO_ctrl_pending(ssl->nbio) != 0;
            if (decrypted && !eof && !(ssl->flags & CAT_SSL_FLAG_RENEGOTIATION_PAUSED)) {
                decrypted = cat_socket_internal_ssl_flush_control(socket_i, 0, cat_false);
                if (unlikely(!decrypted)) {
                    cat_socket_internal_unrecoverable_io_error(socket_i);
                }
            }
            if (!decrypted) {
                error = cat_get_last_error_code();
            }
        } CAT_PROTECT_LAST_ERROR_END();
        if (!decrypted) {
            cat_socket_internal_ssl_recoverability_check(socket_i);
            return error;
        }

        if (out_length > 0) {
            return out_length;
        }
        if (eof) {
            return 0;
        }
        if (had_control_data) {
            continue;
        }

        nread = cat_socket_internal_try_recv_raw(
            socket_i,
            read_buffer->value + read_buffer->length,
            read_buffer->size - read_buffer->length,
            address, address_length
        );

        if (unlikely(nread <= 0)) {
            return nread;
        }

        read_buffer->length += nread;
    }
}
#endif

static cat_always_inline ssize_t cat_socket_internal_read(
    cat_socket_internal_t *socket_i,
    char *buffer, size_t size,
    cat_sockaddr_t *address, cat_socklen_t *address_length,
    cat_timeout_t timeout,
    cat_bool_t once
)
{
#ifdef CAT_SSL
    if (socket_i->ssl != NULL) {
        return cat_socket_internal_read_decrypted(socket_i, buffer, size, address, address_length, timeout, once);
    }
#endif
    return cat_socket_internal_read_raw(socket_i, buffer, size, address, address_length, timeout, once);
}

static cat_always_inline ssize_t cat_socket_internal_try_recv(
    cat_socket_internal_t *socket_i,
    char *buffer, size_t size,
    cat_sockaddr_t *address, cat_socklen_t *address_length
)
{
#ifdef CAT_SSL
    if (socket_i->ssl != NULL) {
        return cat_socket_internal_try_recv_decrypted(socket_i, buffer, size, address, address_length);
    }
#endif
    return cat_socket_internal_try_recv_raw(socket_i, buffer, size, address, address_length);
}

CAT_STATIC_ASSERT(sizeof(cat_socket_write_vector_t) == sizeof(uv_buf_t));
CAT_STATIC_ASSERT(offsetof(cat_socket_write_vector_t, base) == offsetof(uv_buf_t, base));
CAT_STATIC_ASSERT(offsetof(cat_socket_write_vector_t, length) == offsetof(uv_buf_t, len));

CAT_API size_t cat_socket_write_vector_length(const cat_socket_write_vector_t *vector, unsigned int vector_count)
{
    return cat_io_vector_length((const cat_io_vector_t *) vector, vector_count);
}

#ifdef CAT_ENABLE_DEBUG_LOG
static CAT_BUFFER_STR_FREE char *cat_socket_write_vector_str(const cat_socket_write_vector_t *vector, unsigned int vector_count)
{
    cat_buffer_t buffer;
    unsigned int i;
    cat_buffer_create(&buffer, 256);
    cat_buffer_append_char(&buffer, '[');
    for (i = 0; i < vector_count; i++) {
        size_t show_length = CAT_MIN(vector[i].length, CAT_LOG_G(str_size));
        size_t need_size = cat_str_quote_size(show_length, CAT_STR_QUOTE_STYLE_FLAG_NONE);
        if (i > 0) {
            cat_buffer_append_str(&buffer, ", ");
        }
        cat_buffer_append_char(&buffer, '{');
        if (cat_buffer_prepare(&buffer, need_size)) {
            size_t length = buffer.size - buffer.length;
            cat_str_quote_ex2(vector[i].base, show_length, buffer.value + buffer.length, &length, CAT_STR_QUOTE_STYLE_FLAG_NONE, NULL);
            buffer.length += length;
        }
        cat_buffer_append_str(&buffer, ", ");
        cat_buffer_append_unsigned(&buffer, vector[i].length);
        cat_buffer_append_char(&buffer, '}');
    }
    cat_buffer_append_char(&buffer, ']');
    return cat_buffer_export_str(&buffer);
}
#endif

/* IOCP/io_uring may not support wait writable */
static cat_always_inline void cat_socket_internal_write_callback(cat_socket_internal_t *socket_i, cat_socket_write_request_t *request, int status)
{
    cat_coroutine_t *coroutine = request->u.coroutine;

    if (coroutine != NULL) {
        CAT_ASSERT(socket_i->io_flags & CAT_SOCKET_IO_FLAG_WRITE);
        request->error = status;
        /* just resume and it will retry to send on while loop */
        cat_coroutine_schedule(coroutine, SOCKET, "Write");
    }

    if (request != socket_i->cache.write_request) {
        cat_free(request);
    }
}

static void cat_socket_write_callback(uv_write_t *request, int status)
{
    cat_socket_write_request_t *context = cat_container_of(request, cat_socket_write_request_t, u.stream);
    cat_socket_internal_t *socket_i = cat_container_of(context->u.stream.handle, cat_socket_internal_t, u.stream);
    cat_socket_internal_write_callback(socket_i, context, status);
}

static void cat_socket_udp_send_callback(uv_udp_send_t *request, int status)
{
    cat_socket_write_request_t *context = cat_container_of(request, cat_socket_write_request_t, u.udp);
    cat_socket_internal_t *socket_i = cat_container_of(context->u.udp.handle, cat_socket_internal_t, u.udp);
    cat_socket_internal_write_callback(socket_i, context, status);
}

#ifdef CAT_OS_UNIX_LIKE
static cat_never_inline cat_bool_t cat_socket_internal_udg_write(
    cat_socket_internal_t *socket_i,
    const cat_socket_write_vector_t *vector, unsigned int vector_count,
    const cat_sockaddr_t *address, cat_socklen_t address_length,
    cat_timeout_t timeout
)
{
    cat_socket_fd_t fd = cat_socket_internal_get_fd_fast(socket_i);
    cat_queue_t *queue = &socket_i->context.io.write.coroutines;
    cat_bool_t ret = cat_false;
    ssize_t error;

    if (socket_i->io_flags & CAT_SOCKET_IO_FLAG_WRITE) {
        cat_bool_t wait_ret;
        cat_bool_t can_write;
        cat_queue_push_back(queue, &CAT_COROUTINE_G(current)->waiter.node);
        CAT_TIME_WAIT_START() {
            wait_ret = cat_time_wait(timeout);
        } CAT_TIME_WAIT_END(timeout);
        /* A canceled waiter must not take ownership from the active writer. */
        can_write = !(socket_i->io_flags & CAT_SOCKET_IO_FLAG_WRITE) &&
            cat_queue_front_data(queue, cat_coroutine_t, waiter.node) == CAT_COROUTINE_G(current);
        cat_queue_remove(&CAT_COROUTINE_G(current)->waiter.node);
        if (unlikely(!wait_ret)) {
            cat_update_last_error_with_previous("Socket write failed");
            return cat_false;
        }
        if (!can_write) {
            cat_update_last_error(CAT_ECANCELED, "Socket write has been canceled");
            return cat_false;
        }
    }
    socket_i->io_flags |= CAT_SOCKET_IO_FLAG_WRITE;

    while (1) {
        struct msghdr msg = {0};
        msg.msg_name = (struct sockaddr *) address;
        msg.msg_namelen = address_length;
        msg.msg_iov = (struct iovec *) vector;
        msg.msg_iovlen = vector_count;
        msg.msg_control = NULL;
        msg.msg_controllen = 0;
        msg.msg_flags = 0;
        do {
            error = sendmsg(fd, &msg, 0);
        } while (error < 0 && CAT_SOCKET_RETRY_ON_WRITE_ERROR(cat_sys_errno));
        if (unlikely(error < 0)) {
            if (CAT_SOCKET_IS_TRANSIENT_WRITE_ERROR(cat_sys_errno)) {
                if (unlikely(socket_i->u.udg.writefd == CAT_OS_INVALID_FD)) {
                    socket_i->u.udg.writefd = dup(fd);
                    if (unlikely(socket_i->u.udg.writefd == CAT_OS_INVALID_FD)) {
                        goto _syscall_error;
                    }
                }
                socket_i->u.udg.write_coroutine = CAT_COROUTINE_G(current);
                cat_ret_t poll_ret = cat_poll_one_ex(socket_i->u.udg.writefd, POLLOUT, NULL, timeout, CAT_POLL_FLAG_RETRY_ON_INTERRUPT);
                socket_i->u.udg.write_coroutine = NULL;
                if (poll_ret == CAT_RET_OK) {
                    continue;
                } else if (poll_ret == CAT_RET_NONE) {
                    cat_update_last_error(CAT_ETIMEDOUT, "Socket UDG poll writable timedout");
                } else {
                    cat_update_last_error_with_previous("Socket UDG poll writable failed");
                }
            } else {
                _syscall_error:
                cat_update_last_error_of_syscall("Socket write failed");
            }
        } else {
            ret = cat_true;
        }
        break;
    }

    socket_i->io_flags ^= CAT_SOCKET_IO_FLAG_WRITE;
    if (!cat_queue_empty(queue)) {
        /* resume queued coroutines */
        cat_coroutine_t *waiter = cat_queue_front_data(queue, cat_coroutine_t, waiter.node);
        cat_coroutine_schedule(waiter, SOCKET, "UDG write");
    }

    return ret;
}
#endif

static cat_bool_t cat_socket_internal_write_raw(
    cat_socket_internal_t *socket_i,
    const cat_socket_write_vector_t *vector, unsigned int vector_count,
    const cat_sockaddr_t *address, cat_socklen_t address_length,
    cat_socket_t *send_handle,
    cat_timeout_t timeout
)
{
    CAT_SOCKET_CHECK_INPUT_ADDRESS(address, address_length, return cat_false);
    cat_bool_t is_udp = ((socket_i->type & CAT_SOCKET_TYPE_UDP) == CAT_SOCKET_TYPE_UDP);
    cat_bool_t is_dgram = (socket_i->type & CAT_SOCKET_TYPE_FLAG_DGRAM);
    cat_bool_t ret = cat_false;
    cat_socket_write_request_t *request;
    size_t context_size;
    ssize_t error;

#ifdef CAT_OS_UNIX_LIKE
    /* libuv does not support dynamic address length */
    if (unlikely(is_udp && address != NULL && address->sa_family == AF_LOCAL &&
                 address_length < (cat_socklen_t) sizeof(struct sockaddr_un))) {
        cat_update_last_error(CAT_EINVAL, "A UDP AF_LOCAL address must be a full sockaddr_un");
        return cat_false;
    }
    if (is_dgram && !is_udp) {
        ret = cat_socket_internal_udg_write(socket_i, vector, vector_count, address, address_length, timeout);
        goto _out;
    }
#endif

    if (!(socket_i->io_flags & CAT_SOCKET_IO_FLAG_WRITE)) {
        request = socket_i->cache.write_request;
    } else {
        request = NULL;
    }
    if (unlikely(request == NULL)) {
        /* why we do not try write: on high-traffic scenarios, is_try_write will instead lead to performance */
        if (!is_udp) {
            context_size = cat_offsize_of(cat_socket_write_request_t, u.stream);
        } else {
            context_size = cat_offsize_of(cat_socket_write_request_t, u.udp);
        }
        request = (cat_socket_write_request_t *) cat_malloc(context_size);
#if CAT_ALLOC_HANDLE_ERRORS
        if (unlikely(request == NULL)) {
            cat_update_last_error_of_syscall("Malloc for write request failed");
            goto _out;
        }
#endif
        if (!(socket_i->io_flags & CAT_SOCKET_IO_FLAG_WRITE)) {
            socket_i->cache.write_request = request;
        }
    }
    if (!is_dgram) {
        error = uv_write2(
            &request->u.stream, &socket_i->u.stream,
            (const uv_buf_t *) vector, vector_count,
            send_handle == NULL ? NULL : &send_handle->internal->u.stream,
            cat_socket_write_callback
        );
    } else {
        error = uv_udp_send(
            &request->u.udp, &socket_i->u.udp,
            (const uv_buf_t *) vector, vector_count, address,
            cat_socket_udp_send_callback
        );
    }
    if (likely(error == 0)) {
        request->error = CAT_ECANCELED;
        request->u.coroutine = CAT_COROUTINE_G(current);
        socket_i->io_flags |= CAT_SOCKET_IO_FLAG_WRITE;
        cat_queue_push_back(&socket_i->context.io.write.coroutines, &CAT_COROUTINE_G(current)->waiter.node);
        ret = cat_time_wait(timeout);
        cat_queue_remove(&CAT_COROUTINE_G(current)->waiter.node);
        request->u.coroutine = NULL;
        error = request->error;
        if (cat_queue_empty(&socket_i->context.io.write.coroutines)) {
            socket_i->io_flags ^= CAT_SOCKET_IO_FLAG_WRITE;
        }
        /* handle error */
        if (unlikely(!ret || request->error == CAT_ECANCELED)) {
            /* write request is in progress, it can not be cancelled gracefully,
             * so we must cancel it by socket_close(), it's unrecoverable.
             * TODO: should we wait for close done here?
             * Release buffers before write operation is totally over is dangerous on Windows */
            cat_socket_internal_unrecoverable_io_error(socket_i);
        }
        if (unlikely(!ret)) {
            cat_update_last_error_with_previous("Socket write wait failed");
            goto _out;
        }
    } else if (request != socket_i->cache.write_request) {
        /* the submit failed, so no callback will own the request */
        cat_free(request);
    }
    ret = error == 0;
    if (unlikely(!ret)) {
        if (error == CAT_ECANCELED) {
            cat_update_last_error(CAT_ECANCELED, "Socket write has been canceled");
        } else {
            cat_update_last_error_with_reason((cat_errno_t) error, "Socket write failed");
        }
    }

    _out:
    return ret;
}

#ifdef CAT_OS_UNIX_LIKE
static cat_never_inline ssize_t cat_socket_internal_udg_try_write(
    cat_socket_internal_t *socket_i,
    const cat_socket_write_vector_t *vector, unsigned int vector_count,
    const cat_sockaddr_t *address, cat_socklen_t address_length
)
{
    cat_socket_fd_t fd;
    struct msghdr msg = {0};
    ssize_t nwrite;

    if (!!(socket_i->io_flags & CAT_SOCKET_IO_FLAG_WRITE)) {
        return CAT_EAGAIN;
    }

    fd = cat_socket_internal_get_fd_fast(socket_i);
    msg.msg_name = (struct sockaddr *) address;
    msg.msg_namelen = address_length;
    msg.msg_iov = (struct iovec *) vector;
    msg.msg_iovlen = vector_count;
    msg.msg_control = NULL;
    msg.msg_controllen = 0;
    msg.msg_flags = 0;
    do {
        nwrite = sendmsg(fd, &msg, 0);
    } while (nwrite < 0 && CAT_SOCKET_RETRY_ON_WRITE_ERROR(cat_sys_errno));

    if (unlikely(nwrite < 0)) {
        return cat_translate_sys_error(cat_sys_errno);
    }
    return nwrite;
}
#endif

static ssize_t cat_socket_internal_try_write_raw(
    cat_socket_internal_t *socket_i,
    const cat_socket_write_vector_t *vector, unsigned int vector_count,
    const cat_sockaddr_t *address, cat_socklen_t address_length
)
{
    CAT_SOCKET_CHECK_INPUT_ADDRESS_SILENT(address, address_length, return error);
    cat_bool_t is_dgram = (socket_i->type & CAT_SOCKET_TYPE_FLAG_DGRAM);

#ifdef CAT_OS_UNIX_LIKE
    cat_bool_t is_udp = ((socket_i->type & CAT_SOCKET_TYPE_UDP) == CAT_SOCKET_TYPE_UDP);
    /* libuv does not support dynamic address length */
    if (unlikely(is_udp && address != NULL && address->sa_family == AF_LOCAL &&
                 address_length < (cat_socklen_t) sizeof(struct sockaddr_un))) {
        cat_update_last_error(CAT_EINVAL, "A UDP AF_LOCAL address must be a full sockaddr_un");
        return CAT_EINVAL;
    }
    if (is_dgram && !is_udp) {
        return cat_socket_internal_udg_try_write(socket_i, vector, vector_count, address, address_length);
    }
#endif
    if (!is_dgram) {
        return uv_try_write(
            &socket_i->u.stream,
            (const uv_buf_t *) vector, vector_count
        );
    } else {
        return uv_udp_try_send(
            &socket_i->u.udp,
            (const uv_buf_t *) vector, vector_count,
            address
        );
    }
}

#ifdef CAT_SSL
static cat_bool_t cat_socket_internal_write_encrypted(
    cat_socket_internal_t *socket_i,
    const cat_socket_write_vector_t *vector, unsigned int vector_count,
    const cat_sockaddr_t *address, cat_socklen_t address_length,
    cat_timeout_t timeout
)
{
    cat_ssl_t *ssl = socket_i->ssl; CAT_ASSERT(ssl != NULL);
    cat_buffer_t *read_buffer = &ssl->read_buffer;
    char *encrypted_data;
    size_t encrypted_length;
    cat_bool_t ret;

    /* Notice: we must encrypt all buffers at once,
     * otherwise we will not be able to support queued writes */
    while (1) {
        ret = cat_ssl_encrypt(
            ssl,
            (const cat_io_vector_t *) vector, vector_count,
            &encrypted_data, &encrypted_length
        );
        if (likely(ret)) {
            break;
        }
        if (cat_get_last_error_code() != CAT_EAGAIN || (ssl->flags & CAT_SSL_FLAG_RENEGOTIATION_PAUSED)) {
            cat_update_last_error_with_previous("Socket SSL write failed");
            cat_socket_internal_ssl_recoverability_check(socket_i);
            return cat_false;
        }
        if (BIO_ctrl_pending(ssl->nbio) != 0) {
            CAT_TIME_WAIT_START() {
                ret = cat_socket_internal_ssl_flush_control(socket_i, timeout, cat_true);
            } CAT_TIME_WAIT_END(timeout);
            if (unlikely(!ret)) {
                cat_socket_internal_unrecoverable_io_error(socket_i);
                cat_update_last_error_with_previous("Socket SSL write failed");
                return cat_false;
            }
            continue;
        }
        if (socket_i->io_flags & CAT_SOCKET_IO_FLAG_READ) {
            if (!cat_socket_internal_wait_ssl_read(NULL, socket_i, &timeout, cat_true)) {
                cat_update_last_error_with_previous("Socket SSL write failed");
                return cat_false;
            }
            continue;
        }
        ssize_t n;
        CAT_TIME_WAIT_START() {
            n = cat_socket_internal_read_raw_ex(
                socket_i,
                read_buffer->value + read_buffer->length,
                read_buffer->size - read_buffer->length,
                NULL, NULL, timeout, cat_true,
                &read_buffer->length, cat_true
            );
        } CAT_TIME_WAIT_END(timeout);
        if (unlikely(n <= 0)) {
            if (n == 0) {
                cat_update_last_error(CAT_ECONNRESET, "Socket SSL write failed: peer closed connection during TLS handshake");
            } else {
                cat_update_last_error_with_previous("Socket SSL write failed");
            }
            if (!(socket_i->flags & CAT_SOCKET_INTERNAL_FLAG_CLOSED)) {
                cat_socket_internal_ssl_recoverability_check(socket_i);
            }
            return cat_false;
        }
    }

    // Create single vector for raw write
    cat_socket_write_vector_t encrypted_vector = cat_socket_write_vector_init(encrypted_data, (cat_socket_vector_length_t) encrypted_length);

    ret = cat_socket_internal_write_raw(
        socket_i, &encrypted_vector, 1,
        address, address_length, NULL, timeout
    );

    // Simple cleanup
    cat_free(encrypted_data);

    return ret;
}

static void cat_socket_internal_try_write_encrypted_callback(uv_write_t *request, int status)
{
    cat_socket_internal_t *socket_i = (cat_socket_internal_t *) request->data;

    (void) status;
    /* A failed write sends none of these bytes, and a close cancels the
     * request. The buffer must not stay full, or every later write waits for a
     * write that never comes */
    if (socket_i->ssl != NULL) {
        socket_i->ssl->write_buffer.length = 0;
    }
    cat_free(request);
}

static ssize_t cat_socket_internal_try_write_encrypted(
    cat_socket_internal_t *socket_i,
    const cat_socket_write_vector_t *vector, unsigned int vector_count,
    const cat_sockaddr_t *address, cat_socklen_t address_length
)
{
    cat_ssl_t *ssl = socket_i->ssl; CAT_ASSERT(ssl != NULL);
    if (unlikely(ssl->write_buffer.length != 0)) {
        return CAT_EAGAIN;
    }
    char *encrypted_data;
    size_t encrypted_length;
    ssize_t nwrite, nwrite_encrypted;
    cat_bool_t encrypted;
    cat_errno_t error = 0;

    /* Notice: we must encrypt all buffers at once,
     * otherwise we will not be able to support queued writes. */
    CAT_PROTECT_LAST_ERROR_START() {
        while (1) {
            encrypted = cat_ssl_encrypt(
                ssl,
                (const cat_io_vector_t *) vector, vector_count,
                &encrypted_data, &encrypted_length
            );
            if (likely(encrypted)) {
                break;
            }
            error = cat_get_last_error_code();
            if (error != CAT_EAGAIN || (ssl->flags & CAT_SSL_FLAG_RENEGOTIATION_PAUSED)) {
                break;
            }
            cat_bool_t had_control_data = BIO_ctrl_pending(ssl->nbio) != 0;
            if (!cat_socket_internal_ssl_flush_control(socket_i, 0, cat_false)) {
                cat_socket_internal_unrecoverable_io_error(socket_i);
                error = cat_get_last_error_code();
                break;
            }
            if (had_control_data) {
                continue;
            }
            if (!(socket_i->io_flags & CAT_SOCKET_IO_FLAG_READ)) {
                cat_buffer_t *read_buffer = &ssl->read_buffer;
                ssize_t nread = cat_socket_internal_try_recv_raw(
                    socket_i,
                    read_buffer->value + read_buffer->length,
                    read_buffer->size - read_buffer->length,
                    NULL, NULL
                );
                if (nread > 0) {
                    read_buffer->length += (size_t) nread;
                    continue;
                }
                if (nread == 0) {
                    error = CAT_ECONNRESET;
                } else if (nread != CAT_EAGAIN && nread != CAT_EMISUSE) {
                    error = (cat_errno_t) nread;
                }
            }
            break;
        }
    } CAT_PROTECT_LAST_ERROR_END();
    if (unlikely(!encrypted)) {
        cat_socket_internal_ssl_recoverability_check(socket_i);
        return error;
    }

    // Create single vector for raw write
    cat_socket_write_vector_t encrypted_vector = cat_socket_write_vector_init(encrypted_data, (cat_socket_vector_length_t) encrypted_length);

    nwrite_encrypted = cat_socket_internal_try_write_raw(
        socket_i, &encrypted_vector, 1, address, address_length
    );

    if (nwrite_encrypted == CAT_EAGAIN) {
        nwrite_encrypted = 0;
    }
    if (unlikely(nwrite_encrypted < 0)) {
        nwrite = nwrite_encrypted;
    } else {
        nwrite = cat_io_vector_length((const cat_io_vector_t *) vector, vector_count);

        /* If we can not send all encrypted data at once,
         * store the remaining data to buffer and try again in the next call. */
        if ((size_t) nwrite_encrypted < encrypted_length) {
            size_t remaining_encrypted = encrypted_length - nwrite_encrypted;
            CAT_LOG_DEBUG(SSL, "SSL %p expect send %zu encrypted bytes, actually %zu bytes was sent (raw data is %zu bytes)",
                ssl, encrypted_length, (size_t) nwrite_encrypted, (size_t) nwrite);

            uv_write_t *request = (uv_write_t *) cat_malloc(sizeof(*request));
#if CAT_ALLOC_HANDLE_ERRORS
            if (unlikely(request == NULL)) {
                nwrite = cat_translate_sys_error(cat_sys_errno);
            } else
#endif
            if (unlikely(!cat_buffer_append(&ssl->write_buffer, encrypted_data + nwrite_encrypted, remaining_encrypted))) {
                ssl->write_buffer.length = 0;
                cat_free(request);
                nwrite = cat_get_last_error_code();
            } else {
                uv_buf_t buf;
                CAT_LOG_DEBUG(SSL, "SSL %p write buffer now has %zu bytes queued data", ssl, ssl->write_buffer.length);
                request->data = socket_i;
                buf.base = ssl->write_buffer.value;
                buf.len = (cat_io_vector_length_t) ssl->write_buffer.length;
                int error = uv_write(request, &socket_i->u.stream, &buf, 1, cat_socket_internal_try_write_encrypted_callback);
                if (unlikely(error != 0)) {
                    ssl->write_buffer.length = 0;
                    cat_free(request);
                    nwrite = error;
                }
            }
        }
    }

    // Simple cleanup
    cat_free(encrypted_data);

    return nwrite;
}
#endif

static cat_always_inline cat_bool_t cat_socket_internal_write(
    cat_socket_internal_t *socket_i,
    const cat_socket_write_vector_t *vector, unsigned int vector_count,
    const cat_sockaddr_t *address, cat_socklen_t address_length,
    cat_timeout_t timeout
)
{
#ifdef CAT_SSL
    /** @thinking: shall we check and wait for previous hanging write coroutines here?
     * before previous write() are done (writable/POLLOUT), may SSL can not encrypt more data? */
    if (socket_i->ssl != NULL) {
        return cat_socket_internal_write_encrypted(socket_i, vector, vector_count, address, address_length, timeout);
    }
#endif
    return cat_socket_internal_write_raw(socket_i, vector, vector_count, address, address_length, NULL, timeout);
}

static cat_always_inline ssize_t cat_socket_internal_try_write(
    cat_socket_internal_t *socket_i,
    const cat_socket_write_vector_t *vector, unsigned int vector_count,
    const cat_sockaddr_t *address, cat_socklen_t address_length
)
{
#ifdef CAT_SSL
    if (socket_i->ssl != NULL) {
        return cat_socket_internal_try_write_encrypted(socket_i, vector, vector_count, address, address_length);
    }
#endif
    return cat_socket_internal_try_write_raw(socket_i, vector, vector_count, address, address_length);
}

#define CAT_SOCKET_INTERNAL_IO_ESTABLISHED_CHECK_FOR_STREAM_SILENT(_socket_i, _failure) do { \
    if (!(_socket_i->type & CAT_SOCKET_TYPE_FLAG_DGRAM)) { \
        CAT_SOCKET_INTERNAL_ESTABLISHED_ONLY_SILENT(_socket_i, _failure); \
    } \
} while (0)

#define CAT_SOCKET_INTERNAL_IO_ESTABLISHED_CHECK_FOR_STREAM(_socket, _socket_i, _io_flag, _timeout, _failure) do { \
    if (!(_socket_i->type & CAT_SOCKET_TYPE_FLAG_DGRAM)) { \
        if (unlikely(cat_socket_internal_is_connecting(_socket_i))) { \
            if (!cat_socket_internal_wait_try_connect(_socket, _socket_i, &(_timeout))) { \
                _failure; \
            } \
            CAT_SOCKET_INTERNAL_CHECK_IO(_socket, _socket_i, _io_flag, _failure); \
        } \
        CAT_SOCKET_INTERNAL_ESTABLISHED_ONLY(_socket_i, _failure); \
    } \
} while (0)

#ifdef CAT_SSL
#define CAT_SOCKET_SSL_IS_WRITER_READING(_socket_i) \
    ((_socket_i)->ssl != NULL && ((_socket_i)->io_flags & CAT_SOCKET_IO_FLAG_READ) && (_socket_i)->context.io.read.owner == NULL)
#define CAT_SOCKET_WAIT_SSL_WRITER_READ(_socket, _socket_i, _io_flag, _timeout, _failure) do { \
    if ((_io_flag) == CAT_SOCKET_IO_FLAG_READ) { \
        while (unlikely(CAT_SOCKET_SSL_IS_WRITER_READING(_socket_i))) { \
            if (!cat_socket_internal_wait_ssl_read(_socket, _socket_i, &(_timeout), cat_false)) { \
                _failure; \
            } \
        } \
    } \
} while (0)
#else
#define CAT_SOCKET_SSL_IS_WRITER_READING(_socket_i) cat_false
#define CAT_SOCKET_WAIT_SSL_WRITER_READ(_socket, _socket_i, _io_flag, _timeout, _failure)
#endif

#define CAT_SOCKET_IO_CHECK_RAW(_socket, _socket_i, _io_flag, _timeout, _failure) \
    CAT_SOCKET_INTERNAL_GETTER(_socket, _socket_i, _failure); \
    CAT_SOCKET_WAIT_SSL_WRITER_READ(_socket, _socket_i, _io_flag, _timeout, _failure); \
    CAT_SOCKET_INTERNAL_CHECK_IO(_socket, _socket_i, _io_flag, _failure); \
    CAT_SOCKET_INTERNAL_IO_ESTABLISHED_CHECK_FOR_STREAM(_socket, _socket_i, _io_flag, _timeout, _failure)

#define CAT_SOCKET_IO_CHECK(_socket, _socket_i, _io_flag, _timeout, _failure) \
        CAT_SOCKET_IO_CHECK_RAW(_socket, _socket_i, _io_flag, _timeout, _failure); \
        do { \
            if (unlikely((_socket_i->type & CAT_SOCKET_TYPE_IPCC) == CAT_SOCKET_TYPE_IPCC)) { \
                cat_update_last_error(CAT_EMISUSE, "Socket IPC channel can not transfer user data"); \
                _failure; \
            } \
        } while (0)

#define CAT_SOCKET_TRY_IO_CHECK(_socket, _socket_i, _io_flag, _failure) \
        CAT_SOCKET_INTERNAL_GETTER_WITH_IO_SILENT(_socket, _socket_i, _io_flag, _failure); \
        CAT_SOCKET_INTERNAL_IO_ESTABLISHED_CHECK_FOR_STREAM_SILENT(_socket_i, _failure) \

static cat_always_inline ssize_t cat_socket_read_impl(cat_socket_t *socket, char *buffer, size_t size, cat_sockaddr_t *address, cat_socklen_t *address_length, cat_timeout_t timeout, cat_bool_t once)
{
    CAT_SOCKET_IO_CHECK(socket, socket_i, CAT_SOCKET_IO_FLAG_READ, timeout, return -1);
    /* the caller owns the handle, so record it here instead of plumbing it down */
    socket_i->context.io.read.owner = socket;
    ssize_t ret = cat_socket_internal_read(socket_i, buffer, size, address, address_length, timeout, once);
    socket_i->context.io.read.owner = NULL;
    return ret;
}

static cat_always_inline ssize_t cat_socket_try_recv_impl(cat_socket_t *socket, char *buffer, size_t size, cat_sockaddr_t *address, cat_socklen_t *address_length)
{
    CAT_SOCKET_TRY_IO_CHECK(socket, socket_i, CAT_SOCKET_IO_FLAG_READ,
        return (error == CAT_ELOCKED && CAT_SOCKET_SSL_IS_WRITER_READING(socket_i)) ? CAT_EAGAIN : error);
    return cat_socket_internal_try_recv(socket_i, buffer, size, address, address_length);
}

static cat_always_inline cat_bool_t cat_socket_write_impl(cat_socket_t *socket, const cat_socket_write_vector_t *vector, unsigned int vector_count, const cat_sockaddr_t *address, cat_socklen_t address_length, cat_timeout_t timeout)
{
    CAT_SOCKET_IO_CHECK(socket, socket_i, CAT_SOCKET_IO_FLAG_NONE, timeout, return cat_false);
    return cat_socket_internal_write(socket_i, vector, vector_count, address, address_length, timeout);
}

static cat_always_inline ssize_t cat_socket_try_write_impl(cat_socket_t *socket, const cat_socket_write_vector_t *vector, unsigned int vector_count, const cat_sockaddr_t *address, cat_socklen_t address_length)
{
    CAT_SOCKET_TRY_IO_CHECK(socket, socket_i, CAT_SOCKET_IO_FLAG_WRITE, return error == CAT_ELOCKED ? CAT_EAGAIN : error);
    return cat_socket_internal_try_write(socket_i, vector, vector_count, address, address_length);
}

#define CAT_SOCKET_READ_ADDRESS_CONTEXT(_address, _name, _name_length, _port) \
    cat_sockaddr_info_t _address##_info; \
    cat_sockaddr_t *_address; \
    cat_socklen_t *_address##_length; do { \
    \
    if (unlikely((_name == NULL || _name_length == NULL || *_name_length == 0) && _port == NULL)) { \
        _address = NULL; \
        _address##_length = NULL; \
        _address##_info.length = 0; \
    } else { \
        _address = &_address##_info.address.common; \
        _address##_length = &_address##_info.length; \
        _address##_info.length = sizeof(_address##_info.address); \
    } \
} while (0)

#define CAT_SOCKET_READ_ADDRESS_TO_NAME(_address, _name, _name_length, _port) do { \
    if (unlikely((size_t) (_address##_info.length) > sizeof(_address##_info.address))) { \
        _address##_info.length = 0; /* address is imcomplete, just discard it */ \
    } \
    /* always call this (it can handle empty case internally) */ \
    (void) cat_sockaddr_to_name_silent(_address, _address##_info.length, _name, _name_length, _port); \
} while (0)

static ssize_t cat_socket_recv_from_impl(cat_socket_t *socket, char *buffer, size_t size, char *name, size_t *name_length, int *port, cat_timeout_t timeout)
{
    CAT_SOCKET_IO_CHECK(socket, socket_i, CAT_SOCKET_IO_FLAG_READ, timeout, return -1);
    CAT_SOCKET_READ_ADDRESS_CONTEXT(address, name, name_length, port);
    ssize_t ret;

    socket_i->context.io.read.owner = socket;
    ret = cat_socket_internal_read(socket_i, buffer, size, address, address_length, timeout, cat_true);
    socket_i->context.io.read.owner = NULL;

    CAT_SOCKET_READ_ADDRESS_TO_NAME(address, name, name_length, port);

    return ret;
}

static ssize_t cat_socket_try_recv_from_impl(cat_socket_t *socket, char *buffer, size_t size, char *name, size_t *name_length, int *port)
{
    CAT_SOCKET_TRY_IO_CHECK(socket, socket_i, CAT_SOCKET_IO_FLAG_READ,
        return (error == CAT_ELOCKED && CAT_SOCKET_SSL_IS_WRITER_READING(socket_i)) ? CAT_EAGAIN : error);
    CAT_SOCKET_READ_ADDRESS_CONTEXT(address, name, name_length, port);
    ssize_t ret;

    ret = cat_socket_internal_try_recv(socket_i, buffer, size, address, address_length);

    CAT_SOCKET_READ_ADDRESS_TO_NAME(address, name, name_length, port);

    return ret;
}

#define CAT_SOCKET_INTERNAL_SOLVE_WRITE_TO_ADDRESS(socket_i, name, name_length, port, address, address_length, _failure) \
    cat_sockaddr_info_t address_info; \
    cat_sockaddr_t *address; \
    cat_socklen_t address_length; \
    do { \
        cat_ret_t ret = cat_socket_internal_solve_write_to_address(socket_i, name, name_length, port, &address_info); \
        if (ret == CAT_RET_ERROR) { \
            _failure; \
        } else if (ret == CAT_RET_NONE) { \
            address = NULL; \
            address_length = 0; \
        } else { \
            address = &address_info.address.common; \
            address_length = address_info.length; \
        } \
    } while (0)

static cat_always_inline cat_ret_t cat_socket_internal_solve_write_to_address(
    cat_socket_internal_t *socket_i,
    const char *name, size_t name_length, int port,
    cat_sockaddr_info_t *address_info
) {
    /* resolve address (DNS query may be triggered) */
    if (name_length != 0) {
        cat_bool_t ret;
        socket_i->io_flags |= CAT_SOCKET_IO_FLAG_WRITE;
        cat_queue_push_back(&socket_i->context.io.write.coroutines, &CAT_COROUTINE_G(current)->waiter.node);
        ret  = cat_socket_internal_getaddrbyname(socket_i, address_info, name, name_length, port, NULL);
        cat_queue_remove(&CAT_COROUTINE_G(current)->waiter.node);
        if (cat_queue_empty(&socket_i->context.io.write.coroutines)) {
            socket_i->io_flags ^= CAT_SOCKET_IO_FLAG_WRITE;
        }
        if (unlikely(!ret)) {
           cat_update_last_error_with_previous("Socket write failed");
           return CAT_RET_ERROR;
        }
        return CAT_RET_OK;
    } else {
        return CAT_RET_NONE;
    }
}

static cat_bool_t cat_socket_write_to_impl(cat_socket_t *socket, const cat_socket_write_vector_t *vector, unsigned int vector_count, const char *name, size_t name_length, int port, cat_timeout_t timeout)
{
    CAT_SOCKET_IO_CHECK(socket, socket_i, CAT_SOCKET_IO_FLAG_NONE, timeout, return cat_false);
    CAT_SOCKET_INTERNAL_SOLVE_WRITE_TO_ADDRESS(socket_i, name, name_length, port, address, address_length, return cat_false);

    return cat_socket_internal_write(socket_i, vector, vector_count, address, address_length, timeout);
}

static ssize_t cat_socket_try_write_to_impl(cat_socket_t *socket, const cat_socket_write_vector_t *vector, unsigned int vector_count, const char *name, size_t name_length, int port)
{
    CAT_SOCKET_TRY_IO_CHECK(socket, socket_i, CAT_SOCKET_IO_FLAG_WRITE, return error == CAT_ELOCKED ? CAT_EAGAIN : error);
    /* this returns a byte count, so a failure reports the error and not zero */
    CAT_SOCKET_INTERNAL_SOLVE_WRITE_TO_ADDRESS(socket_i, name, name_length, port, address, address_length,
        return cat_get_last_error_code());

    return cat_socket_internal_try_write(socket_i, vector, vector_count, address, address_length);
}

CAT_API ssize_t cat_socket_read(cat_socket_t *socket, char *buffer, size_t length)
{
    return cat_socket_read_ex(socket, buffer, length, cat_socket_get_read_timeout_fast(socket));
}

CAT_API ssize_t cat_socket_read_ex(cat_socket_t *socket, char *buffer, size_t length, cat_timeout_t timeout)
{
    CAT_LOG_DEBUG(SOCKET, "read(" CAT_SOCKET_ID_FMT ", " CAT_LOG_READ_BUFFER_FMT ", %zu, " CAT_TIMEOUT_FMT ") = " CAT_LOG_UNFINISHED_STR,
        socket->id, CAT_LOG_READ_BUFFER_C(buffer), length, timeout);

    ssize_t n = cat_socket_read_impl(socket, buffer, length, 0, NULL, timeout, cat_false);

    CAT_LOG_DEBUG_VA(SOCKET, {
        char *s;
        CAT_LOG_DEBUG_D(SOCKET, "read(" CAT_SOCKET_ID_FMT ", %s, %zu, " CAT_TIMEOUT_FMT ") = " CAT_LOG_SSIZE_RET_FMT,
            socket->id, cat_log_str_quote(buffer, n < 0 ? 0 : n, &s), length, timeout, CAT_LOG_SSIZE_RET_C(n));
        cat_free(s);
    });

    return n;
}

CAT_API cat_bool_t cat_socket_write(cat_socket_t *socket, const cat_socket_write_vector_t *vector, unsigned int vector_count)
{
    return cat_socket_write_ex(socket, vector, vector_count, cat_socket_get_write_timeout_fast(socket));
}

CAT_API cat_bool_t cat_socket_write_ex(cat_socket_t *socket, const cat_socket_write_vector_t *vector, unsigned int vector_count, cat_timeout_t timeout)
{
#ifdef CAT_ENABLE_DEBUG_LOG
    char *vector_quoted = NULL;
#endif
    CAT_LOG_DEBUG_VA(SOCKET, {
        vector_quoted = cat_socket_write_vector_str(vector, vector_count);
        CAT_LOG_DEBUG_D(SOCKET, "write(" CAT_SOCKET_ID_FMT ", %s, " CAT_TIMEOUT_FMT ") = " CAT_LOG_UNFINISHED_STR,
            socket->id, vector_quoted, timeout);
    });

    cat_bool_t ret = cat_socket_write_impl(socket, vector, vector_count, NULL, 0, timeout);

    CAT_LOG_DEBUG_VA(SOCKET, {
        CAT_LOG_DEBUG_D(SOCKET, "write(" CAT_SOCKET_ID_FMT ", %s, " CAT_TIMEOUT_FMT ") = " CAT_LOG_BOOL_RET_FMT,
            socket->id, vector_quoted, timeout, CAT_LOG_BOOL_RET_C(ret));
        cat_buffer_str_free(vector_quoted);
    });

    return ret;
}

CAT_API ssize_t cat_socket_try_write(cat_socket_t *socket, const cat_socket_write_vector_t *vector, unsigned int vector_count)
{
    ssize_t n = cat_socket_try_write_impl(socket, vector, vector_count, NULL, 0);

    CAT_LOG_DEBUG_VA(SOCKET, {
        char *vector_quoted = cat_socket_write_vector_str(vector, vector_count);
        CAT_LOG_DEBUG_D(SOCKET, "try_write(" CAT_SOCKET_ID_FMT ", %s) = " CAT_LOG_SSIZE_RET_FMT,
            socket->id, vector_quoted, CAT_LOG_SSIZE_RET_C(n));
        cat_buffer_str_free(vector_quoted);
    });

    return n;
}

CAT_API cat_bool_t cat_socket_writeto(cat_socket_t *socket, const cat_socket_write_vector_t *vector, unsigned int vector_count, const cat_sockaddr_t *address, cat_socklen_t address_length)
{
    return cat_socket_writeto_ex(socket, vector, vector_count, address, address_length, cat_socket_get_write_timeout_fast(socket));
}

CAT_API cat_bool_t cat_socket_writeto_ex(cat_socket_t *socket, const cat_socket_write_vector_t *vector, unsigned int vector_count, const cat_sockaddr_t *address, cat_socklen_t address_length, cat_timeout_t timeout)
{
#ifdef CAT_ENABLE_DEBUG_LOG
    char *vector_quoted = NULL;
    char name[CAT_SOCKADDR_MAX_PATH];
    size_t name_length = sizeof(name);
    int port = 0;
#endif
    CAT_LOG_DEBUG_VA(SOCKET, {
        if (cat_sockaddr_to_name_silent(address, address_length, name, &name_length, &port) != 0) {
            break;
        }
        vector_quoted = cat_socket_write_vector_str(vector, vector_count);
        CAT_LOG_DEBUG_D(SOCKET, "writeto(" CAT_SOCKET_ID_FMT ", %s, \"%.*s\", %d, " CAT_TIMEOUT_FMT ") = " CAT_LOG_UNFINISHED_STR,
            socket->id, vector_quoted, (int) name_length, name, port, timeout);
    });

    cat_bool_t ret = cat_socket_write_impl(socket, vector, vector_count, address, address_length, timeout);

    CAT_LOG_DEBUG_VA(SOCKET, {
        CAT_LOG_DEBUG_D(SOCKET, "writeto(" CAT_SOCKET_ID_FMT ", %s, \"%.*s\", %d, " CAT_TIMEOUT_FMT ") = " CAT_LOG_BOOL_RET_FMT,
            socket->id, vector_quoted, (int) name_length, name, port, timeout, CAT_LOG_BOOL_RET_C(ret));
        cat_buffer_str_free(vector_quoted);
    });

    return ret;
}

CAT_API ssize_t cat_socket_try_writeto(cat_socket_t *socket, const cat_socket_write_vector_t *vector, unsigned int vector_count, const cat_sockaddr_t *address, cat_socklen_t address_length)
{
    ssize_t n = cat_socket_try_write_impl(socket, vector, vector_count, address, address_length);

    CAT_LOG_DEBUG_VA(SOCKET, {
        char *vector_quoted;
        char name[CAT_SOCKADDR_MAX_PATH];
        size_t name_length = sizeof(name);
        int port;
        if (cat_sockaddr_to_name_silent(address, address_length, name, &name_length, &port) != 0) {
            break;
        }
        vector_quoted = cat_socket_write_vector_str(vector, vector_count);
        CAT_LOG_DEBUG_D(SOCKET, "try_writeto(" CAT_SOCKET_ID_FMT ", %s, \"%.*s\", %d) = " CAT_LOG_SSIZE_RET_FMT,
            socket->id, vector_quoted, (int) name_length, name, port, CAT_LOG_SSIZE_RET_C(n));
        cat_buffer_str_free(vector_quoted);
    });

    return n;
}

CAT_API cat_bool_t cat_socket_write_to(cat_socket_t *socket, const cat_socket_write_vector_t *vector, unsigned int vector_count, const char *name, size_t name_length, int port)
{
    return cat_socket_write_to_ex(socket, vector, vector_count, name, name_length, port, cat_socket_get_write_timeout_fast(socket));
}

CAT_API cat_bool_t cat_socket_write_to_ex(cat_socket_t *socket, const cat_socket_write_vector_t *vector, unsigned int vector_count, const char *name, size_t name_length, int port, cat_timeout_t timeout)
{
#ifdef CAT_ENABLE_DEBUG_LOG
    char *vector_quoted = 0;
#endif
    CAT_LOG_DEBUG_VA(SOCKET, {
        vector_quoted = cat_socket_write_vector_str(vector, vector_count);
        CAT_LOG_DEBUG_D(SOCKET, "write_to(" CAT_SOCKET_ID_FMT ", %s, \"%.*s\", %d, " CAT_TIMEOUT_FMT ") = " CAT_LOG_UNFINISHED_STR,
            socket->id, vector_quoted, (int) name_length, name, port, timeout);
    });

    cat_bool_t ret = cat_socket_write_to_impl(socket, vector, vector_count, name, name_length, port, timeout);

    CAT_LOG_DEBUG_VA(SOCKET, {
        CAT_LOG_DEBUG_D(SOCKET, "write_to(" CAT_SOCKET_ID_FMT ", %s, \"%.*s\", %d, " CAT_TIMEOUT_FMT ") = " CAT_LOG_BOOL_RET_FMT,
            socket->id, vector_quoted, (int) name_length, name, port, timeout, CAT_LOG_BOOL_RET_C(ret));
        cat_buffer_str_free(vector_quoted);
    });

    return ret;
}

CAT_API ssize_t cat_socket_try_write_to(cat_socket_t *socket, const cat_socket_write_vector_t *vector, unsigned int vector_count, const char *name, size_t name_length, int port)
{
    ssize_t n = cat_socket_try_write_to_impl(socket, vector, vector_count, name, name_length, port);

    CAT_LOG_DEBUG_VA(SOCKET, {
        char *vector_quoted = cat_socket_write_vector_str(vector, vector_count);
        CAT_LOG_DEBUG_D(SOCKET, "try_write_to(" CAT_SOCKET_ID_FMT ", %s, \"%.*s\", %d) = " CAT_LOG_SSIZE_RET_FMT,
            socket->id, vector_quoted, (int) name_length, name, port, CAT_LOG_SSIZE_RET_C(n));
        cat_buffer_str_free(vector_quoted);
    });

    return n;
}

CAT_API ssize_t cat_socket_recv(cat_socket_t *socket, char *buffer, size_t size)
{
    return cat_socket_recv_ex(socket, buffer, size, cat_socket_get_read_timeout_fast(socket));
}

CAT_API ssize_t cat_socket_recv_ex(cat_socket_t *socket, char *buffer, size_t size, cat_timeout_t timeout)
{
    CAT_LOG_DEBUG(SOCKET, "recv(" CAT_SOCKET_ID_FMT ", " CAT_LOG_READ_BUFFER_FMT ", %zu, " CAT_TIMEOUT_FMT ") = " CAT_LOG_UNFINISHED_STR,
        socket->id, CAT_LOG_READ_BUFFER_C(buffer), size, timeout);

    ssize_t n = cat_socket_read_impl(socket, buffer, size, 0, NULL, timeout, cat_true);

    CAT_LOG_DEBUG_VA(SOCKET, {
        char *s;
        CAT_LOG_DEBUG_D(SOCKET, "recv(" CAT_SOCKET_ID_FMT ", %s, %zu, " CAT_TIMEOUT_FMT ") = " CAT_LOG_SSIZE_RET_FMT,
            socket->id, cat_log_str_quote(buffer, n < 0 ? 0 : n, &s), size, timeout, CAT_LOG_SSIZE_RET_C(n));
        cat_free(s);
    });

    return n;
}

CAT_API ssize_t cat_socket_try_recv(cat_socket_t *socket, char *buffer, size_t size)
{
    ssize_t n = cat_socket_try_recv_impl(socket, buffer, size, NULL, NULL);

    CAT_LOG_DEBUG_VA(SOCKET, {
        char *s;
        CAT_LOG_DEBUG_D(SOCKET, "try_recv(" CAT_SOCKET_ID_FMT ", %s, %zu) = " CAT_LOG_SSIZE_RET_FMT,
            socket->id, cat_log_str_quote(buffer, n < 0 ? 0 : n, &s), size, CAT_LOG_SSIZE_RET_C(n));
        cat_free(s);
    });

    return n;
}

CAT_API ssize_t cat_socket_recvfrom(cat_socket_t *socket, char *buffer, size_t size, cat_sockaddr_t *address, cat_socklen_t *address_length)
{
    return cat_socket_recvfrom_ex(socket, buffer, size, address, address_length, cat_socket_get_read_timeout_fast(socket));
}

CAT_API ssize_t cat_socket_recvfrom_ex(cat_socket_t *socket, char *buffer, size_t size, cat_sockaddr_t *address, cat_socklen_t *address_length, cat_timeout_t timeout)
{
    CAT_LOG_DEBUG(SOCKET, "recvfrom(" CAT_SOCKET_ID_FMT ", " CAT_LOG_READ_BUFFER_FMT ", %zu, " CAT_LOG_READ_BUFFER_FMT ", %d, " CAT_TIMEOUT_FMT ") = " CAT_LOG_UNFINISHED_STR,
        socket->id, CAT_LOG_READ_BUFFER_C(buffer), size, CAT_LOG_READ_BUFFER_C(address), address_length != NULL ? *address_length: 0, timeout);

    ssize_t n = cat_socket_read_impl(socket, buffer, size, address, address_length, timeout, cat_true);

    CAT_LOG_DEBUG_VA(SOCKET, {
        char *s;
        char name[CAT_SOCKADDR_MAX_PATH];
        size_t name_length = sizeof(name);
        int port;
        if (cat_sockaddr_to_name_silent(address, address_length != NULL ? *address_length : 0, name, &name_length, &port) != 0) {
            break;
        }
        CAT_LOG_DEBUG_D(SOCKET, "recvfrom(" CAT_SOCKET_ID_FMT ", %s, %zu, \"%.*s\", %d, " CAT_TIMEOUT_FMT ") = " CAT_LOG_SSIZE_RET_FMT,
            socket->id, cat_log_str_quote(buffer, n < 0 ? 0 : n, &s), size, (int) name_length, name, port, timeout, CAT_LOG_SSIZE_RET_C(n));
        cat_free(s);
    });

    return n;
}

CAT_API ssize_t cat_socket_try_recvfrom(cat_socket_t *socket, char *buffer, size_t size, cat_sockaddr_t *address, cat_socklen_t *address_length)
{
    ssize_t n = cat_socket_try_recv_impl(socket, buffer, size, address, address_length);

    CAT_LOG_DEBUG_VA(SOCKET, {
        char *s;
        char name[CAT_SOCKADDR_MAX_PATH];
        size_t name_length = sizeof(name);
        int port;
        if (cat_sockaddr_to_name_silent(address, address_length != NULL ? *address_length : 0, name, &name_length, &port) != 0) {
            break;
        }
        CAT_LOG_DEBUG_D(SOCKET, "try_recvfrom(" CAT_SOCKET_ID_FMT ", %s, %zu, \"%.*s\", %d) = " CAT_LOG_SSIZE_RET_FMT,
            socket->id, cat_log_str_quote(buffer, n < 0 ? 0 : n, &s), size, (int) name_length, name, port, CAT_LOG_SSIZE_RET_C(n));
        cat_free(s);
    });

    return n;
}

CAT_API ssize_t cat_socket_recv_from(cat_socket_t *socket, char *buffer, size_t size, char *name, size_t *name_length, int *port)
{
    return cat_socket_recv_from_ex(socket, buffer, size, name, name_length, port, cat_socket_get_read_timeout_fast(socket));
}

CAT_API ssize_t cat_socket_recv_from_ex(cat_socket_t *socket, char *buffer, size_t size, char *name, size_t *name_length, int *port, cat_timeout_t timeout)
{
    CAT_LOG_DEBUG(SOCKET, "recv_from(" CAT_SOCKET_ID_FMT ", " CAT_LOG_READ_BUFFER_FMT ", %zu, " CAT_LOG_READ_BUFFER_FMT ", %zu, " CAT_TIMEOUT_FMT ") = " CAT_LOG_UNFINISHED_STR,
        socket->id, CAT_LOG_READ_BUFFER_C(buffer), size, CAT_LOG_READ_BUFFER_C(name), name_length != NULL ? *name_length: 0, timeout);

    ssize_t n = cat_socket_recv_from_impl(socket, buffer, size, name, name_length, port, timeout);

    CAT_LOG_DEBUG_VA(SOCKET, {
        char *s;
        CAT_LOG_DEBUG_D(SOCKET, "recv_from(" CAT_SOCKET_ID_FMT ", %s, %zu, \"%.*s\", %d, " CAT_TIMEOUT_FMT ") = " CAT_LOG_SSIZE_RET_FMT,
            socket->id, cat_log_str_quote(buffer, n < 0 ? 0 : n, &s), size, (int) (name_length != NULL ? *name_length : 0), name, port != NULL ? *port : 0, timeout, CAT_LOG_SSIZE_RET_C(n));
        cat_free(s);
    });

    return n;
}

CAT_API ssize_t cat_socket_try_recv_from(cat_socket_t *socket, char *buffer, size_t size, char *name, size_t *name_length, int *port)
{
    ssize_t n = cat_socket_try_recv_from_impl(socket, buffer, size, name, name_length, port);

    CAT_LOG_DEBUG_VA(SOCKET, {
        char *s;
        CAT_LOG_DEBUG_D(SOCKET, "try_recvfrom(" CAT_SOCKET_ID_FMT ", %s, %zu, \"%.*s\", %d) = " CAT_LOG_SSIZE_RET_FMT,
            socket->id, cat_log_str_quote(buffer, n < 0 ? 0 : n, &s), size, (int) (name_length != NULL ? *name_length : 0), name, port != NULL ? *port : 0, CAT_LOG_SSIZE_RET_C(n));
        cat_free(s);
    });

    return n;
}

CAT_API cat_bool_t cat_socket_send(cat_socket_t *socket, const char *buffer, size_t length)
{
    return cat_socket_send_ex(socket, buffer, length, cat_socket_get_write_timeout_fast(socket));
}

CAT_API cat_bool_t cat_socket_send_ex(cat_socket_t *socket, const char *buffer, size_t length, cat_timeout_t timeout)
{
    cat_socket_write_vector_t vector = cat_socket_write_vector_init(buffer, (cat_socket_vector_length_t) length);

#ifdef CAT_ENABLE_DEBUG_LOG
    char *buffer_quoted = NULL;
#endif
    CAT_LOG_DEBUG_VA(SOCKET, {
        CAT_LOG_DEBUG_D(SOCKET, "send(" CAT_SOCKET_ID_FMT ", %s, %zu, " CAT_TIMEOUT_FMT ") = " CAT_LOG_UNFINISHED_STR,
            socket->id, cat_log_str_quote(buffer, length, &buffer_quoted), length, timeout);
    });

    cat_bool_t ret = cat_socket_write_impl(socket, &vector, 1, NULL, 0, timeout);

    CAT_LOG_DEBUG_VA(SOCKET, {
        CAT_LOG_DEBUG_D(SOCKET, "send(" CAT_SOCKET_ID_FMT ", %s, %zu, " CAT_TIMEOUT_FMT ") = " CAT_LOG_BOOL_RET_FMT,
            socket->id, buffer_quoted, length, timeout, CAT_LOG_BOOL_RET_C(ret));
        cat_free(buffer_quoted);
    });

    return ret;
}

CAT_API ssize_t cat_socket_try_send(cat_socket_t *socket, const char *buffer, size_t length)
{
    cat_socket_write_vector_t vector = cat_socket_write_vector_init(buffer, (cat_socket_vector_length_t) length);

    ssize_t n = cat_socket_try_write_impl(socket, &vector, 1, NULL, 0);

    CAT_LOG_DEBUG_VA(SOCKET, {
        char *s;
        CAT_LOG_DEBUG_D(SOCKET, "try_send(" CAT_SOCKET_ID_FMT ", %s) = " CAT_LOG_SSIZE_RET_FMT,
            socket->id, cat_log_str_quote(buffer, length, &s), CAT_LOG_SSIZE_RET_C(n));
        cat_free(s);
    });

    return n;
}

CAT_API cat_bool_t cat_socket_sendto(cat_socket_t *socket, const char *buffer, size_t length, const cat_sockaddr_t *address, cat_socklen_t address_length)
{
    return cat_socket_sendto_ex(socket, buffer, length, address, address_length, cat_socket_get_write_timeout_fast(socket));
}

CAT_API cat_bool_t cat_socket_sendto_ex(cat_socket_t *socket, const char *buffer, size_t length, const cat_sockaddr_t *address, cat_socklen_t address_length, cat_timeout_t timeout)
{
    cat_socket_write_vector_t vector = cat_socket_write_vector_init(buffer, (cat_socket_vector_length_t) length);

#ifdef CAT_ENABLE_DEBUG_LOG
    char *buffer_quoted = NULL;
    char name[CAT_SOCKADDR_MAX_PATH];
    size_t name_length = sizeof(name);
    int port = 0;
#endif
    CAT_LOG_DEBUG_VA(SOCKET, {
        if (cat_sockaddr_to_name_silent(address, address_length, name, &name_length, &port) != 0) {
            break;
        }
        CAT_LOG_DEBUG_D(SOCKET, "sendto(" CAT_SOCKET_ID_FMT ", %s, %zu, \"%.*s\", %d, " CAT_TIMEOUT_FMT ") = " CAT_LOG_UNFINISHED_STR,
            socket->id, cat_log_str_quote(buffer, length, &buffer_quoted), length, (int) name_length, name, port, timeout);
    });

    cat_bool_t ret = cat_socket_write_impl(socket, &vector, 1, address, address_length, timeout);

    CAT_LOG_DEBUG_VA(SOCKET, {
        CAT_LOG_DEBUG_D(SOCKET, "sendto(" CAT_SOCKET_ID_FMT ", %s, %zu, \"%.*s\", %d, " CAT_TIMEOUT_FMT ") = " CAT_LOG_BOOL_RET_FMT,
            socket->id, buffer_quoted, length, (int) name_length, name, port, timeout, CAT_LOG_BOOL_RET_C(ret));
        cat_free(buffer_quoted);
    });

    return ret;
}

CAT_API ssize_t cat_socket_try_sendto(cat_socket_t *socket, const char *buffer, size_t length, const cat_sockaddr_t *address, cat_socklen_t address_length)
{
    cat_socket_write_vector_t vector = cat_socket_write_vector_init(buffer, (cat_socket_vector_length_t) length);

    ssize_t n = cat_socket_try_write_impl(socket, &vector, 1, address, address_length);

    CAT_LOG_DEBUG_VA(SOCKET, {
        char *buffer_quoted;
        char name[CAT_SOCKADDR_MAX_PATH];
        size_t name_length = sizeof(name);
        int port;
        if (cat_sockaddr_to_name_silent(address, address_length, name, &name_length, &port) != 0) {
            break;
        }
        CAT_LOG_DEBUG_D(SOCKET, "try_sendto(" CAT_SOCKET_ID_FMT ", %s, %zu, \"%.*s\", %d) = " CAT_LOG_SSIZE_RET_FMT,
            socket->id, cat_log_str_quote(buffer, length, &buffer_quoted), length, (int) name_length, name, port, CAT_LOG_SSIZE_RET_C(n));
        cat_free(buffer_quoted);
    });

    return n;
}

CAT_API cat_bool_t cat_socket_send_to(cat_socket_t *socket, const char *buffer, size_t length, const char *name, size_t name_length, int port)
{
    return cat_socket_send_to_ex(socket, buffer, length, name, name_length, port, cat_socket_get_write_timeout_fast(socket));
}

CAT_API cat_bool_t cat_socket_send_to_ex(cat_socket_t *socket, const char *buffer, size_t length, const char *name, size_t name_length, int port, cat_timeout_t timeout)
{
    cat_socket_write_vector_t vector = cat_socket_write_vector_init(buffer, (cat_socket_vector_length_t) length);

#ifdef CAT_ENABLE_DEBUG_LOG
    char *buffer_quoted = NULL;
#endif
    CAT_LOG_DEBUG_VA(SOCKET, {
        CAT_LOG_DEBUG_D(SOCKET, "send_to(" CAT_SOCKET_ID_FMT ", %s, %zu, \"%.*s\", %d, " CAT_TIMEOUT_FMT ") = " CAT_LOG_UNFINISHED_STR,
            socket->id, cat_log_str_quote(buffer, length, &buffer_quoted), length, (int) name_length, name, port, timeout);
    });

    cat_bool_t ret = cat_socket_write_to_impl(socket, &vector, 1, name, name_length, port, timeout);

    CAT_LOG_DEBUG_VA(SOCKET, {
        CAT_LOG_DEBUG_D(SOCKET, "send_to(" CAT_SOCKET_ID_FMT ", %s, %zu, \"%.*s\", %d, " CAT_TIMEOUT_FMT ") = " CAT_LOG_BOOL_RET_FMT,
            socket->id, buffer_quoted, length, (int) name_length, name, port, timeout, CAT_LOG_BOOL_RET_C(ret));
        cat_free(buffer_quoted);
    });

    return ret;
}

CAT_API ssize_t cat_socket_try_send_to(cat_socket_t *socket, const char *buffer, size_t length, const char *name, size_t name_length, int port)
{
    cat_socket_write_vector_t vector = cat_socket_write_vector_init(buffer, (cat_socket_vector_length_t) length);

    ssize_t n = cat_socket_try_write_to_impl(socket, &vector, 1, name, name_length, port);

    CAT_LOG_DEBUG_VA(SOCKET, {
        char *buffer_quoted;
        CAT_LOG_DEBUG_D(SOCKET, "try_send_to(" CAT_SOCKET_ID_FMT ", %s, %zu, \"%.*s\", %d) = " CAT_LOG_SSIZE_RET_FMT,
            socket->id, cat_log_str_quote(buffer, length, &buffer_quoted), length, (int) name_length, name, port, CAT_LOG_SSIZE_RET_C(n));
        cat_free(buffer_quoted);
    });

    return n;
}

static ssize_t cat_socket_internal_peekfrom(
    const cat_socket_internal_t *socket_i,
    char *buffer, size_t size,
    cat_sockaddr_t *address, cat_socklen_t *address_length,
    cat_timeout_t timeout
)
{
    CAT_SOCKET_INTERNAL_FD_GETTER(socket_i, fd, {
        if (address_length != NULL) {
            *address_length = 0;
        }
        return -1;
    });
    ssize_t nread;

    if (!(socket_i->type & CAT_SOCKET_TYPE_FLAG_DGRAM)) {
        if (address_length != NULL) {
            *address_length = 0;
        }
    }
    while (1) {
#ifdef CAT_OS_UNIX_LIKE
        do {
#endif
            nread = recvfrom(
                fd,
                buffer, (cat_socket_recv_length_t) size,
                MSG_PEEK,
                address, address_length
            );
#ifdef CAT_OS_UNIX_LIKE
        } while (unlikely(nread < 0 && errno == EINTR));
#endif
        if (nread < 0) {
            cat_errno_t error = cat_translate_sys_error(cat_sys_errno);
            if (unlikely(error != CAT_EAGAIN && error != CAT_EMSGSIZE)) {
                /* there was an unrecoverable error */
                cat_update_last_error_of_syscall("Socket peek failed");
            } else {
                /* not real error */
                nread = 0;
                if (timeout != 0) {
                    /* wait for readable when timeout is not 0 */
                    cat_ret_t ret = cat_poll_one_ex(fd, POLLIN, NULL, timeout, CAT_POLL_FLAG_RETRY_ON_INTERRUPT);
                    if (ret == CAT_RET_OK) {
                        continue;
                    } else if (ret == CAT_RET_NONE) {
                        cat_update_last_error(CAT_ETIMEDOUT, "Socket peek wait readable timedout");
                    } else {
                        cat_update_last_error_with_previous("Socket peek wait readable failed");
                    }
                }
            }
            if (address_length != NULL) {
                *address_length = 0;
            }
        }
        break;
    }

    return nread;
}

static ssize_t cat_socket_peekfrom_impl(const cat_socket_t *socket, char *buffer, size_t size, cat_sockaddr_t *address, cat_socklen_t *address_length, cat_timeout_t timeout)
{
    CAT_SOCKET_INTERNAL_GETTER(socket, socket_i, return -1);

    return cat_socket_internal_peekfrom(socket_i, buffer, size, address, address_length, timeout);
}

static ssize_t cat_socket_peek_from_impl(const cat_socket_t *socket, char *buffer, size_t size, char *name, size_t *name_length, int *port, cat_timeout_t timeout)
{
    CAT_SOCKET_INTERNAL_GETTER(socket, socket_i, return -1);
    CAT_SOCKET_READ_ADDRESS_CONTEXT(address, name, name_length, port);
    ssize_t nread;

    nread = cat_socket_internal_peekfrom(socket_i, buffer, size, address, address_length, timeout);

    CAT_SOCKET_READ_ADDRESS_TO_NAME(address, name, name_length, port);

    return nread;
}

CAT_API ssize_t cat_socket_peek(const cat_socket_t *socket, char *buffer, size_t size)
{
    return cat_socket_peek_ex(socket, buffer, size, 0);
}

CAT_API ssize_t cat_socket_peek_ex(const cat_socket_t *socket, char *buffer, size_t size, cat_timeout_t timeout)
{
    CAT_LOG_DEBUG_VA(SOCKET, if (timeout != 0) {
        CAT_LOG_DEBUG_D(SOCKET, "peek(" CAT_SOCKET_ID_FMT ", " CAT_LOG_READ_BUFFER_FMT ", %zu, " CAT_TIMEOUT_FMT ") = " CAT_LOG_UNFINISHED_STR,
            socket->id, CAT_LOG_READ_BUFFER_C(buffer), size, timeout);
    });

    ssize_t n = cat_socket_peekfrom_impl(socket, buffer, size, NULL, NULL, timeout);

    CAT_LOG_DEBUG_VA(SOCKET, {
        char *s;
        CAT_LOG_DEBUG_D(SOCKET, "peek(" CAT_SOCKET_ID_FMT ", %s, %zu, " CAT_TIMEOUT_FMT ") = " CAT_LOG_SSIZE_RET_FMT,
            socket->id, cat_log_str_quote(buffer, n < 0 ? 0 : n, &s), size, timeout, CAT_LOG_SSIZE_RET_C(n));
        cat_free(s);
    });

    return n;
}

CAT_API ssize_t cat_socket_peekfrom(const cat_socket_t *socket, char *buffer, size_t size, cat_sockaddr_t *address, cat_socklen_t *address_length)
{
    return cat_socket_peekfrom_ex(socket, buffer, size, address, address_length, 0);
}

CAT_API ssize_t cat_socket_peekfrom_ex(const cat_socket_t *socket, char *buffer, size_t size, cat_sockaddr_t *address, cat_socklen_t *address_length, cat_timeout_t timeout)
{
    CAT_LOG_DEBUG_VA(SOCKET, if (timeout != 0) {
        CAT_LOG_DEBUG_D(SOCKET, "peekfrom(" CAT_SOCKET_ID_FMT ", " CAT_LOG_READ_BUFFER_FMT ", %zu, " CAT_LOG_READ_BUFFER_FMT ", %d, " CAT_TIMEOUT_FMT ") = " CAT_LOG_UNFINISHED_STR,
            socket->id, CAT_LOG_READ_BUFFER_C(buffer), size, CAT_LOG_READ_BUFFER_C(address), address_length != NULL ? *address_length: 0, timeout);
    });

    ssize_t n = cat_socket_peekfrom_impl(socket, buffer, size, address, address_length, timeout);

    CAT_LOG_DEBUG_VA(SOCKET, {
        char *s;
        char name[CAT_SOCKADDR_MAX_PATH];
        size_t name_length = sizeof(name);
        int port;
        if (cat_sockaddr_to_name_silent(address, address_length != NULL ? *address_length : 0, name, &name_length, &port) != 0) {
            break;
        }
        CAT_LOG_DEBUG_D(SOCKET, "peekfrom(" CAT_SOCKET_ID_FMT ", %s, %zu, \"%.*s\", %d, " CAT_TIMEOUT_FMT ") = " CAT_LOG_SSIZE_RET_FMT,
            socket->id, cat_log_str_quote(buffer, n < 0 ? 0 : n, &s), size, (int) name_length, name, port, timeout, CAT_LOG_SSIZE_RET_C(n));
        cat_free(s);
    });

    return n;
}

CAT_API ssize_t cat_socket_peek_from(const cat_socket_t *socket, char *buffer, size_t size, char *name, size_t *name_length, int *port)
{
    return cat_socket_peek_from_ex(socket, buffer, size, name, name_length, port, 0);
}

CAT_API ssize_t cat_socket_peek_from_ex(const cat_socket_t *socket, char *buffer, size_t size, char *name, size_t *name_length, int *port, cat_timeout_t timeout)
{
    CAT_LOG_DEBUG_VA(SOCKET, if (timeout != 0) {
        CAT_LOG_DEBUG_D(SOCKET, "peek_from(" CAT_SOCKET_ID_FMT ", " CAT_LOG_READ_BUFFER_FMT ", %zu, " CAT_LOG_READ_BUFFER_FMT ", %zu, " CAT_TIMEOUT_FMT ") = " CAT_LOG_UNFINISHED_STR,
            socket->id, CAT_LOG_READ_BUFFER_C(buffer), size, CAT_LOG_READ_BUFFER_C(name), name_length != NULL ? *name_length: 0, timeout);
    });

    ssize_t n = cat_socket_peek_from_impl(socket, buffer, size, name, name_length, port, timeout);

    CAT_LOG_DEBUG_VA(SOCKET, {
        char *s;
        CAT_LOG_DEBUG_D(SOCKET, "peek_from(" CAT_SOCKET_ID_FMT ", %s, %zu, \"%.*s\", %d, " CAT_TIMEOUT_FMT ") = " CAT_LOG_SSIZE_RET_FMT,
            socket->id, cat_log_str_quote(buffer, n < 0 ? 0 : n, &s), size, (int) (name_length != NULL ? *name_length : 0), name, port != NULL ? *port : 0, timeout, CAT_LOG_SSIZE_RET_C(n));
        cat_free(s);
    });

    return n;
}

#define CAT_SOCKET_IPCC_CHECK(_socket, _socket_i, _io_flags, _timeout, _failure) \
    CAT_SOCKET_IO_CHECK_RAW(_socket, _socket_i, _io_flags, _timeout, _failure); \
    if (unlikely(!((_socket_i->type & CAT_SOCKET_TYPE_IPCC) == CAT_SOCKET_TYPE_IPCC))) { \
        cat_update_last_error(CAT_EINVAL, "Socket must be named pipe with IPC enabled"); \
        _failure; \
    }

#ifndef CAT_OS_WIN
#define CAT_SOCKET_IPCC_SUPPORTS "TCP, PIPE, UDP and UDG"
#else
#define CAT_SOCKET_IPCC_SUPPORTS "TCP"
#endif

// TODO: support send extra message
static cat_bool_t cat_socket_send_handle_impl(cat_socket_t *socket, cat_socket_t *handle, cat_timeout_t timeout)
{
    CAT_SOCKET_IPCC_CHECK(socket, socket_i, CAT_SOCKET_IO_FLAG_NONE, timeout, return cat_false);
    cat_socket_internal_t *ihandle;

    if (unlikely(!cat_socket_is_available(handle))) {
        cat_update_last_error(CAT_EINVAL, "Socket can not send an unavailble handle");
        return cat_false;
    }
    ihandle = handle->internal;
    if (unlikely(!cat_socket_internal_can_be_transfer_by_ipc(ihandle))) {
        cat_update_last_error(CAT_EINVAL, "Socket can only send " CAT_SOCKET_IPCC_SUPPORTS " handle");
        return cat_false;
    }

    cat_socket_inheritance_info_t handle_info = {
        ihandle->type,
        ihandle->options
    };
    cat_socket_write_vector_t vector = cat_socket_write_vector_init((char *) &handle_info, (cat_socket_vector_length_t) sizeof(handle_info));
    if (!cat_socket_internal_write_raw(socket_i, &vector, 1, NULL, 0, handle, timeout)) {
        cat_socket_internal_unrecoverable_io_error(socket_i);
        return cat_false;
    }

    return cat_true;
}

CAT_API cat_bool_t cat_socket_send_handle(cat_socket_t *socket, cat_socket_t *handle)
{
    return cat_socket_send_handle_ex(socket, handle, cat_socket_get_write_timeout_fast(socket));
}

CAT_API cat_bool_t cat_socket_send_handle_ex(cat_socket_t *socket, cat_socket_t *handle, cat_timeout_t timeout)
{
    CAT_LOG_DEBUG(SOCKET, "send_handle(" CAT_SOCKET_ID_FMT ", " CAT_SOCKET_ID_FMT ", " CAT_TIMEOUT_FMT ") = " CAT_LOG_UNFINISHED_STR,
        socket->id, handle->id, timeout);

    cat_bool_t ret = cat_socket_send_handle_impl(socket, handle, timeout);

    CAT_LOG_DEBUG_VA(SOCKET, {
        CAT_LOG_DEBUG_D(SOCKET, "send_handle(" CAT_SOCKET_ID_FMT ", " CAT_SOCKET_ID_FMT ", " CAT_TIMEOUT_FMT ") = " CAT_LOG_BOOL_RET_FMT,
            socket->id, handle->id, timeout, CAT_LOG_BOOL_RET_C(ret));
    });

    return ret;
}

static cat_bool_t cat_socket_internal_recv_handle(cat_socket_internal_t *socket_i, cat_socket_internal_t *ihandle, cat_timeout_t timeout)
{
    cat_socket_inheritance_info_t *handle_info = socket_i->cache.ipcc_handle_info;
    cat_socket_inheritance_info_t handle_info_storage;

    if (handle_info == NULL) {
        ssize_t nread = cat_socket_internal_read(
            socket_i, (char *) &handle_info_storage, sizeof(handle_info_storage),
            NULL, NULL, timeout, cat_false
        );
        if (nread != sizeof(handle_info_storage)) {
            if (nread >= 0) {
                /* interrupt can not recover */
                cat_socket_internal_unrecoverable_io_error(socket_i);
            }
            return cat_false;
        }
        handle_info = &handle_info_storage;
    } else {
        handle_info = socket_i->cache.ipcc_handle_info;
    }

    /* check uv pending handle */
    CAT_ASSERT(uv_pipe_pending_count(&socket_i->u.pipe) > 0);
#ifdef CAT_DEBUG
    do {
        uv_handle_type uv_handle_type = uv_pipe_pending_type(&socket_i->u.pipe);
        cat_socket_type_t handle_type = 0xffffffff;
        if (uv_handle_type == UV_TCP) {
            handle_type = CAT_SOCKET_TYPE_TCP;
        } else if (uv_handle_type == UV_NAMED_PIPE) {
            handle_type = CAT_SOCKET_TYPE_PIPE;
        } else if (uv_handle_type == UV_UDP) {
            handle_type = CAT_SOCKET_TYPE_UDP;
        }
        CAT_ASSERT((handle_type & handle_info->type) == handle_type);
    } while (0);
#endif

    do {
        cat_socket_type_t server_type = cat_socket_type_simplify(handle_info->type);
        cat_socket_type_t handle_type = ihandle->type;
        if (unlikely(server_type != handle_type)) {
            cat_update_last_error(CAT_EINVAL, "Socket accept handle type mismatch, expect %s but got %s",
                cat_socket_type_get_name(server_type), cat_socket_type_get_name(handle_type));
            goto _recoverable_error;
        }
    } while (0);

    cat_bool_t ret = cat_socket_internal_accept(socket_i, ihandle, handle_info, timeout);

    if (unlikely(!ret)) {
        cat_errno_t error = cat_get_last_error_code();
        if (error == CAT_EINVAL || error == CAT_EMISUSE) {
            goto _recoverable_error;
        } else {
            goto _unrecoverable_error;
        }
    }

    if (handle_info == socket_i->cache.ipcc_handle_info) {
        cat_free(handle_info);
        socket_i->cache.ipcc_handle_info = NULL;
    }

    return cat_true;

    _recoverable_error:
    if (handle_info != socket_i->cache.ipcc_handle_info) {
        socket_i->cache.ipcc_handle_info =
            (cat_socket_inheritance_info_t *) cat_memdup(handle_info, sizeof(*handle_info));
#if CAT_ALLOC_HANDLE_ERRORS
        if (unlikely(socket_i->cache.ipcc_handle_info == NULL)) {
            /* dup failed, we can not re-accept it without handle info */
            goto _unrecoverable_error;
        }
#endif
    }
    if (0) {
        _unrecoverable_error:
        cat_socket_internal_unrecoverable_io_error(socket_i);
    }

    return cat_false;
}


#ifndef CAT_OS_WIN
# define CAT_SOCKET_NATIVE_SENDFILE 1
#endif
#if defined(CAT_OS_WIN) || defined(CAT_SSL)
# define CAT_SOCKET_MOCK_SENDFILE 1
#endif

static cat_always_inline void cat_socket_internal_sendfile_wait_start(cat_socket_internal_t *socket_i)
{
    socket_i->io_flags |= CAT_SOCKET_IO_FLAG_WRITE;
    cat_queue_push_back(&socket_i->context.io.write.coroutines, &CAT_COROUTINE_G(current)->waiter.node);
}

static cat_always_inline void cat_socket_internal_sendfile_wait_end(cat_socket_internal_t *socket_i)
{
    cat_queue_remove(&CAT_COROUTINE_G(current)->waiter.node);
    if (cat_queue_empty(&socket_i->context.io.write.coroutines)) {
        socket_i->io_flags ^= CAT_SOCKET_IO_FLAG_WRITE;
    }
}

#ifdef CAT_SOCKET_NATIVE_SENDFILE
static cat_always_inline ssize_t cat_socket_internal_native_sendfile(cat_socket_internal_t *socket_i, cat_file_t file, int64_t offset, size_t length, cat_timeout_t timeout)
{
    /*
     * Linux have a limit to INT32_MAX - 1:
     * @see: https://github.com/torvalds/linux/blob/38f8ccde04a3fa317b51b05e63c3cb57e1641931/include/linux/fs.h#L996
     * meanwhile, uv_fs_sendfile rejects any length above UV__IO_MAX_BYTES (0x7ffff000)
     */
    const size_t max_non_lfs = UV__IO_MAX_BYTES;
    cat_socket_fd_t fd = cat_socket_internal_get_fd_fast(socket_i);
    int64_t start = offset;
    size_t remain;

    // TODO: support timeout?
    (void) timeout;
    if (length == 0) {
        length = SIZE_MAX;
    }
    remain = length;
    while (remain > 0) {
        cat_socket_internal_sendfile_wait_start(socket_i);
        int written = cat_fs_sendfile(
            fd, file, start, CAT_MIN(remain, max_non_lfs)
        );
        cat_socket_internal_sendfile_wait_end(socket_i);
        CAT_LOG_DEBUG_V2(SOCKET,
            "fs_sendfile(" CAT_SOCKET_FD_FMT ", " CAT_OS_FD_FMT ", %" PRId64 ", %zu) = " CAT_LOG_INT_RET_FMT,
            fd, file, start, CAT_MIN(remain, max_non_lfs), CAT_LOG_INT_RET_C(written));
        if (unlikely(written < 0)) {
            if (cat_get_last_error_code() == CAT_EAGAIN) {
                cat_ret_t ret;
                cat_socket_internal_sendfile_wait_start(socket_i);
                CAT_TIME_WAIT_START() {
                    ret = cat_poll_one_ex(fd, POLLOUT, NULL, timeout, CAT_POLL_FLAG_RETRY_ON_INTERRUPT);
                } CAT_TIME_WAIT_END(timeout);
                cat_socket_internal_sendfile_wait_end(socket_i);
                if (unlikely(ret != CAT_RET_OK)) {
                    if (ret == CAT_RET_ERROR) {
                        cat_update_last_error_with_previous("Socket sendfile failed when poll writable");
                    } else {
                        cat_update_last_error(CAT_ETIMEDOUT, "Socket sendfile timedout when poll writable");
                    }
                    goto _io_error;
                }
                continue;
            } else {
                cat_update_last_error_with_previous("Socket sendfile failed");
                goto _io_error;
            }
        }
        if (written == 0) {
            break;
        }
        start += written;
        remain -= written;
    }

    return length - remain;

    _io_error:
    if (remain < length) {
        cat_socket_internal_unrecoverable_io_error(socket_i);
    }
    return -1;
}
#endif

#ifdef CAT_SOCKET_MOCK_SENDFILE
static cat_always_inline ssize_t cat_socket_mock_sendfile(cat_socket_t *socket, cat_file_t file, int64_t offset, size_t length, cat_timeout_t timeout)
{
    cat_socket_internal_t *socket_i = socket->internal;
    CAT_ASSERT(socket_i != NULL);
    char *buffer = NULL;
    /* TODO: libuv uses 64K, we may use a better value in the future */
    const size_t max_buffer_size = 65536;
    size_t remain;
    size_t n;

    if (length == 0) {
        length = SIZE_MAX;
    }
    remain = length;

    cat_socket_internal_sendfile_wait_start(socket_i);
    off_t position = cat_fs_lseek(file, (off_t) offset, SEEK_SET);
    cat_socket_internal_sendfile_wait_end(socket_i);
    if (unlikely(position < 0 || position != (off_t) offset)) {
        cat_update_last_error_with_previous("Socket sendfile failed when seek file");
        goto _error;
    }

    n = CAT_MIN(max_buffer_size, remain);
    buffer = cat_malloc(n);
    if (unlikely(buffer == NULL)) {
        cat_update_last_error_of_syscall("Socket sendfile failed when allocate buffer");
        goto _error;
    }

    while (remain > 0) {
        cat_socket_internal_sendfile_wait_start(socket_i);
        ssize_t read_n = cat_fs_read(file, buffer, n);
        cat_socket_internal_sendfile_wait_end(socket_i);
        if (unlikely(read_n < 0)) {
            cat_update_last_error_with_previous("Socket sendfile failed when read file");
            goto _io_error;
        }
        if (unlikely(read_n == 0)) {
            // EOF
            break;
        }
        cat_bool_t ret;
        CAT_TIME_WAIT_START() {
            ret = cat_socket_send_ex(socket, buffer, read_n, timeout);
        } CAT_TIME_WAIT_END(timeout);
        if (unlikely(!ret)) {
            cat_update_last_error_with_previous("Socket sendfile failed when send data");
            goto _io_error;
        }
        remain -= read_n;
        n = CAT_MIN(max_buffer_size, remain);
    }

    cat_free(buffer);
    return length - remain;

    _io_error:
    if (remain < length) {
        cat_socket_internal_unrecoverable_io_error(socket_i);
    }
    cat_free(buffer);
    _error:
    return -1;
}
#endif

static cat_always_inline ssize_t cat_socket_send_file_impl(cat_socket_t *socket, const char *filename, int64_t offset, size_t length, cat_timeout_t timeout)
{
    // we use IO_FLAG_WRITE instead of IO_FLAG_NONE here, because sendfile includes multi operations
    CAT_SOCKET_IO_CHECK(socket, socket_i, CAT_SOCKET_IO_FLAG_WRITE, timeout, return -1);
    cat_file_t file;
    ssize_t written;

    // File-system and poll waits must be canceled before close callbacks can free socket_i.
    // Register only these waits; the TLS send already registers the same coroutine node.
    cat_socket_internal_sendfile_wait_start(socket_i);
    file = cat_fs_open(filename, CAT_FS_OPEN_FLAG_RDONLY);
    cat_socket_internal_sendfile_wait_end(socket_i);
    if (unlikely(file < 0)) {
        cat_update_last_error_with_previous("Socket sendfile failed when open file");
        return -1;
    }

#ifdef CAT_SOCKET_NATIVE_SENDFILE
# ifdef CAT_SSL
    if (!socket_i->ssl)
# endif
    {
        written = cat_socket_internal_native_sendfile(socket_i, file, offset, length, timeout);
    }
#endif
#if defined(CAT_SSL) && defined(CAT_SOCKET_NATIVE_SENDFILE)
    else
#endif
#ifdef CAT_SOCKET_MOCK_SENDFILE
    {
        written = cat_socket_mock_sendfile(socket, file, offset, length, timeout);
    }
#endif

    cat_fs_close(file);
    return written;
}

CAT_API ssize_t cat_socket_send_file(cat_socket_t *socket, const char *filename, int64_t offset, size_t length)
{
    return cat_socket_send_file_ex(socket, filename, offset, length, cat_socket_get_write_timeout_fast(socket));
}

CAT_API ssize_t cat_socket_send_file_ex(cat_socket_t *socket, const char *filename, int64_t offset, size_t length, cat_timeout_t timeout)
{
#ifdef CAT_ENABLE_DEBUG_LOG
    cat_socket_id_t id = socket->id;
#endif
    CAT_LOG_DEBUG(SOCKET, "send_file(" CAT_SOCKET_ID_FMT ", \"%s\", %" PRId64 ", %zu, " CAT_TIMEOUT_FMT ") = " CAT_LOG_UNFINISHED_STR,
        id, filename, offset, length, timeout);

    ssize_t written = cat_socket_send_file_impl(socket, filename, offset, length, timeout);

    CAT_LOG_DEBUG(SOCKET, "send_file(" CAT_SOCKET_ID_FMT ", \"%s\", %" PRId64 ", %zu, " CAT_TIMEOUT_FMT ") = " CAT_LOG_SSIZE_RET_FMT,
        id, filename, offset, length, timeout, CAT_LOG_SSIZE_RET_C(written));

    return written;
}

static cat_always_inline void cat_socket_io_cancel(cat_coroutine_t *coroutine, const char *type_name)
{
    if (coroutine != NULL) {
        /* interrupt the operation */
        cat_coroutine_schedule(coroutine, SOCKET, "Cancel %s", type_name);
    } /* else: under which case will coroutine be null except we are in try_connect()? */
}

static void cat_socket_internal_cancel_try_connect_waiters(
    cat_socket_internal_t *socket_i,
    const cat_socket_t *owner
)
{
    cat_socket_try_connect_request_t *try_request;
    cat_queue_t pending;
    cat_queue_node_t *node;

    if (!cat_socket_internal_is_connecting(socket_i)) {
        return;
    }

    try_request = (cat_socket_try_connect_request_t *) socket_i->u.handle.data;
    cat_queue_init(&pending);
    node = cat_queue_next(&try_request->waiters);
    while (node != &try_request->waiters) {
        cat_queue_node_t *next = cat_queue_next(node);
        cat_socket_try_connect_waiter_t *waiter =
            cat_queue_data(node, cat_socket_try_connect_waiter_t, node);
        if (owner == NULL || waiter->owner == owner) {
            cat_queue_remove(node);
            cat_queue_push_back(&pending, node);
        }
        node = next;
    }

    while ((node = cat_queue_front(&pending)) != NULL) {
        cat_socket_try_connect_waiter_t *waiter =
            cat_queue_data(node, cat_socket_try_connect_waiter_t, node);
        cat_queue_remove(node);
        cat_queue_init(node);
        cat_socket_io_cancel(waiter->coroutine, "connect");
    }
}

#ifdef CAT_SSL
static void cat_socket_internal_cancel_ssl_read_waiters(
    cat_socket_internal_t *socket_i,
    const cat_socket_t *owner
)
{
    cat_socket_read_context_t *read_context;
    cat_queue_t pending;
    cat_queue_node_t *node;

    if (socket_i->ssl == NULL || !(socket_i->io_flags & CAT_SOCKET_IO_FLAG_READ)) {
        return;
    }
    read_context = (cat_socket_read_context_t *) socket_i->context.io.read.data.ptr;
    if (read_context == NULL) {
        return;
    }

    cat_queue_init(&pending);
    node = cat_queue_next(&read_context->ssl_waiters);
    while (node != &read_context->ssl_waiters) {
        cat_queue_node_t *next = cat_queue_next(node);
        cat_socket_ssl_read_waiter_t *waiter =
            cat_queue_data(node, cat_socket_ssl_read_waiter_t, node);
        if (owner == NULL || waiter->owner == owner) {
            cat_queue_remove(node);
            cat_queue_push_back(&pending, node);
        }
        node = next;
    }

    while ((node = cat_queue_front(&pending)) != NULL) {
        cat_socket_ssl_read_waiter_t *waiter =
            cat_queue_data(node, cat_socket_ssl_read_waiter_t, node);
        cat_queue_remove(node);
        cat_queue_init(node);
        cat_socket_io_cancel(waiter->coroutine, "read");
    }
}
#endif

/* An internal socket may be shared by several handles, so a close cancels only
 * the waits started by its own handle. Writes reference caller buffers and the
 * transport, so they stay on the last-reference teardown path. */
static cat_always_inline void cat_socket_internal_cancel_owned_io(cat_socket_internal_t *socket_i, const cat_socket_t *socket)
{
    cat_socket_internal_cancel_try_connect_waiters(socket_i, socket);
#ifdef CAT_SSL
    cat_socket_internal_cancel_ssl_read_waiters(socket_i, socket);
#endif
    if (socket_i->io_flags == CAT_SOCKET_IO_FLAG_BIND && socket_i->context.bind.owner == socket) {
        cat_socket_io_cancel(socket_i->context.bind.coroutine, "bind");
    } else if (socket_i->io_flags == CAT_SOCKET_IO_FLAG_ACCEPT && socket_i->context.accept.owner == socket) {
        cat_socket_io_cancel(socket_i->context.accept.coroutine, "accept");
    } else if (socket_i->io_flags == CAT_SOCKET_IO_FLAG_CONNECT && socket_i->context.connect.owner == socket) {
        cat_socket_io_cancel(socket_i->context.connect.coroutine, "connect");
    } else if ((socket_i->io_flags & CAT_SOCKET_IO_FLAG_READ) &&
               socket_i->context.io.read.owner == socket
#ifdef CAT_SSL
               && (socket_i->context.io.read.data.ptr == NULL ||
                   !((cat_socket_read_context_t *) socket_i->context.io.read.data.ptr)->is_writer_read)
#endif
    ) {
        cat_socket_io_cancel(socket_i->context.io.read.coroutine, "read");
    }
}

static void cat_socket_close_callback(uv_handle_t *handle)
{
    cat_socket_internal_t *socket_i = cat_container_of(handle, cat_socket_internal_t, u.handle);

#ifdef CAT_SSL
    if (socket_i->ssl_peer_name != NULL) {
        cat_free(socket_i->ssl_peer_name);
    }
    if (socket_i->ssl != NULL) {
        cat_ssl_close(socket_i->ssl);
    }
#endif

    if (socket_i->cache.write_request != NULL) {
        cat_free(socket_i->cache.write_request);
    }
    if (socket_i->cache.ipcc_handle_info != NULL) {
        cat_free(socket_i->cache.ipcc_handle_info);
    }
    if (socket_i->cache.sockname != NULL) {
        cat_free(socket_i->cache.sockname);
    }
    if (socket_i->cache.peername != NULL) {
        cat_free(socket_i->cache.peername);
    }

    cat_free(socket_i);
}

static cat_always_inline void cat_socket_soft_close(cat_socket_t *socket, cat_bool_t unrecoverable_error)
{
    socket->flags |= CAT_SOCKET_FLAG_CLOSED;
    if (unlikely(unrecoverable_error)) {
        socket->flags |= CAT_SOCKET_FLAG_UNRECOVERABLE_ERROR;
    }
    socket->internal = NULL;
    cat_queue_remove(&socket->node);
}

/* Notice: socket may be freed before socket_i closed, so we can not use socket anymore after IO wait failure  */
static void cat_socket_internal_close_impl(cat_socket_internal_t *socket_i, cat_socket_t *socket, cat_bool_t unrecoverable_error)
{
    CAT_ASSERT((CAT_REF_GET(socket_i) != 0 || (socket == NULL && cat_queue_empty(&socket_i->sockets))) && "internal_close() failed, internal socket has been already closed");
    CAT_ASSERT((unrecoverable_error ? socket == NULL : cat_true) && "socket must be NULL when unrecoverable error");

    if (socket_i->flags & CAT_SOCKET_INTERNAL_FLAG_CLOSED) {
        // another "thread" is in closing
        return;
    }
    if (likely(socket != NULL)) {
        CAT_ASSERT(!unrecoverable_error && "socket is not NULL means normal close, so unrecoverable error must be false");
        // normal close
        cat_socket_soft_close(socket, unrecoverable_error);
        if (CAT_REF_DEL(socket_i) != 0) {
            /* Other references keep the transport alive, so only this handle's
             * waits are canceled. Cancel after the reference drop: the resumed
             * wait may close the last reference and free the internal socket. */
            cat_socket_internal_cancel_owned_io(socket_i, socket);
            return;
        }
    }

    // mark socket_i as closed
    socket_i->flags |= CAT_SOCKET_INTERNAL_FLAG_CLOSED;

    do {
        cat_socket_t *socket_reference;
        while ((socket_reference = cat_queue_front_data(&socket_i->sockets, cat_socket_t, node))) {
            cat_socket_soft_close(socket_reference, unrecoverable_error);
            CAT_REF_DEL(socket_i);
        }
        CAT_ASSERT(CAT_REF_GET(socket_i) == 0 && "incorrect refcount, socket is still referenced");
        CAT_ASSERT(cat_queue_empty(&socket_i->sockets) && "incorrect bindings, socket is still referenced");
    } while (0);

    /* cleanup */
    if (unlikely(socket_i->flags & CAT_SOCKET_INTERNAL_FLAG_SERVER)) {
        /* note: only server socket would be added to tree for now */
        RB_REMOVE(cat_socket_internal_tree_s, &CAT_SOCKET_G(internal_tree), socket_i);
        /* unref in listen (references are idempotent) */
        uv_ref(&socket_i->u.handle);
    }

#ifdef CAT_SSL
    if (socket_i->ssl != NULL &&
        cat_ssl_get_shutdown(socket_i->ssl) != (CAT_SSL_SENT_SHUTDOWN | CAT_SSL_RECEIVED_SHUTDOWN)) {
        cat_ssl_set_quiet_shutdown(socket_i->ssl, cat_true);
    }
#endif

    /* cancel all IO operations */
    cat_socket_internal_cancel_try_connect_waiters(socket_i, NULL);
    if (socket_i->io_flags == CAT_SOCKET_IO_FLAG_BIND) {
        cat_socket_io_cancel(socket_i->context.bind.coroutine, "bind");
    } else if (socket_i->io_flags == CAT_SOCKET_IO_FLAG_ACCEPT) {
        cat_socket_io_cancel(socket_i->context.accept.coroutine, "accept");
    } else if (socket_i->io_flags == CAT_SOCKET_IO_FLAG_CONNECT) {
        cat_socket_io_cancel(socket_i->context.connect.coroutine, "connect");
    } else {
        /* Notice: we cancel write first */
        if (socket_i->io_flags & CAT_SOCKET_IO_FLAG_WRITE) {
            cat_queue_t *write_coroutines = &socket_i->context.io.write.coroutines;
            cat_coroutine_t *write_coroutine;
            while ((write_coroutine = cat_queue_front_data(write_coroutines, cat_coroutine_t, waiter.node))) {
                cat_socket_io_cancel(write_coroutine, "write");
            }
            CAT_ASSERT(cat_queue_empty(write_coroutines));
#ifdef CAT_OS_UNIX_LIKE
            if ((socket_i->type & CAT_SOCKET_TYPE_UDG) == CAT_SOCKET_TYPE_UDG) {
                /* Stop the active poll before closing its fd; queued writers are already canceled. */
                cat_socket_io_cancel(socket_i->u.udg.write_coroutine, "UDG write");
            }
#endif
        }
        if (socket_i->io_flags & CAT_SOCKET_IO_FLAG_READ) {
#ifdef CAT_SSL
            cat_socket_internal_cancel_ssl_read_waiters(socket_i, NULL);
#endif
            cat_socket_io_cancel(socket_i->context.io.read.coroutine, "read");
        }
    }

#ifdef CAT_OS_UNIX_LIKE
    if ((socket_i->type & CAT_SOCKET_TYPE_UDG) == CAT_SOCKET_TYPE_UDG) {
        if (socket_i->u.udg.readfd != CAT_OS_INVALID_FD) {
            (void) uv__close(socket_i->u.udg.readfd);
        }
        if (socket_i->u.udg.writefd != CAT_OS_INVALID_FD) {
            (void) uv__close(socket_i->u.udg.writefd);
        }
    }
#endif

    uv_close(&socket_i->u.handle, cat_socket_close_callback);
}

static cat_always_inline void cat_socket_internal_close(cat_socket_internal_t *socket_i, cat_socket_t *socket, cat_bool_t unrecoverable_error)
{
#ifdef CAT_ENABLE_DEBUG_LOG
    cat_socket_fd_t fd = cat_socket_internal_get_fd_fast(socket_i);
#endif
    CAT_LOG_DEBUG_VA_WITH_LEVEL(SOCKET, 3, {
        cat_buffer_t buffer = { 0 };
        cat_refcount_t refcount = CAT_REF_GET(socket_i);
        cat_buffer_create(&buffer, 32);
        CAT_QUEUE_FOREACH_DATA_START(&socket_i->sockets, cat_socket_t, node, socket_reference) {
            if (socket_reference == socket) {
                cat_buffer_append_printf(&buffer, CAT_SOCKET_ID_FMT "*, ", socket_reference->id);
            } else {
                cat_buffer_append_printf(&buffer, CAT_SOCKET_ID_FMT ", ", socket_reference->id);
            }
        } CAT_QUEUE_FOREACH_DATA_END();
        if (buffer.length > CAT_STRLEN(", ")) {
            buffer.length -= CAT_STRLEN(", ");
        }
        CAT_LOG_DEBUG_D(SOCKET, "internal_close(fd: " CAT_SOCKET_FD_FMT " => { ref: %u, sockets: [%.*s] }, unrecoverable_error: %s) = ...",
            fd, refcount, (int) buffer.length, buffer.value, cat_bool_str(unrecoverable_error));
        cat_buffer_close(&buffer);
    });

    cat_socket_internal_close_impl(socket_i, socket, unrecoverable_error);

    CAT_LOG_DEBUG_VA_WITH_LEVEL(SOCKET, 3, {
        CAT_LOG_DEBUG_D(SOCKET, "internal_close(fd: " CAT_SOCKET_FD_FMT " => { ref: 0, sockets: [] }, unrecoverable_error: %s) = done",
            fd, cat_bool_str(unrecoverable_error));
    });
}

static cat_always_inline cat_bool_t cat_socket_close_impl(cat_socket_t *socket)
{
    cat_socket_internal_t *socket_i = socket->internal;
#ifdef CAT_SSL
    if (socket_i != NULL && socket_i->ssl != NULL &&
        (socket_i->ssl->flags & CAT_SSL_FLAG_RENEGOTIATION_CALLBACK)) {
        cat_update_last_error(CAT_ELOCKED, "Cannot close a socket inside its TLS renegotiation callback");
        return cat_false;
    }
#endif
    cat_bool_t is_unrecoverable_error = socket->flags & CAT_SOCKET_FLAG_UNRECOVERABLE_ERROR;
    cat_bool_t ret = cat_true;

    /* native EBADF will be reported from now on */
    socket->flags &= ~CAT_SOCKET_FLAG_UNRECOVERABLE_ERROR;

    if (socket_i == NULL) {
         /* unrecoverable error is triggered by internal,
          * do not re-trigger EBADF when user call close(). */
        if (!is_unrecoverable_error && (socket->flags & CAT_SOCKET_FLAG_USER_CLOSED)) {
            cat_update_last_error(CAT_EBADF, NULL);
            ret = cat_false;
        }
    } else {
        socket->flags |= CAT_SOCKET_FLAG_USER_CLOSED;
        cat_socket_internal_close(socket_i, socket, cat_false);
    }

    if (socket->flags & CAT_SOCKET_FLAG_ALLOCATED) {
#if !defined(_MSC_VER) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wfree-nonheap-object"
#endif
        /* FIXME: maybe a bug of GCC-7.5.0
         * inlined from socket_get_local_free_port() */
        cat_free(socket);
#if !defined(_MSC_VER) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif
    }

    return ret;
}

CAT_API cat_bool_t cat_socket_close(cat_socket_t *socket)
{
#ifdef CAT_ENABLE_DEBUG_LOG
    cat_socket_id_t id = socket->id;
#endif

    cat_bool_t ret = cat_socket_close_impl(socket);

    CAT_LOG_DEBUG(SOCKET, "close(" CAT_SOCKET_ID_FMT ") = " CAT_LOG_BOOL_RET_FMT,
        id, CAT_LOG_BOOL_RET_C(ret));

    return ret;
}

static CAT_COLD void cat_socket_internal_unrecoverable_io_error(cat_socket_internal_t *socket_i)
{
#ifdef CAT_SSL
    if (socket_i->ssl != NULL) {
        cat_ssl_unrecoverable_error(socket_i->ssl);
    }
#endif
    cat_socket_internal_close(socket_i, NULL, cat_true);
}

#ifdef CAT_SSL
static cat_always_inline void cat_socket_internal_ssl_recoverability_check(cat_socket_internal_t *socket_i)
{
    if (!cat_ssl_is_down(socket_i->ssl)) {
        return;
    }
    cat_socket_internal_close(socket_i, NULL, cat_true);
}
#endif

/* getter / status / options */

CAT_API cat_bool_t cat_socket_is_available(const cat_socket_t *socket)
{
    return socket->internal != NULL;
}

CAT_API cat_bool_t cat_socket_is_open(const cat_socket_t *socket)
{
    return cat_socket_get_fd_fast(socket) != CAT_SOCKET_INVALID_FD;
}

CAT_API cat_bool_t cat_socket_is_established(const cat_socket_t *socket)
{
    cat_socket_internal_t *socket_i = socket->internal;
    return socket_i != NULL && cat_socket_internal_is_established(socket_i);
}

#ifdef CAT_SSL
CAT_API cat_bool_t cat_socket_has_crypto(const cat_socket_t *socket)
{
    cat_socket_internal_t *socket_i = socket->internal;
    return socket_i != NULL && socket_i->ssl != NULL;
}

CAT_API cat_bool_t cat_socket_is_encrypted(const cat_socket_t *socket)
{
    cat_socket_internal_t *socket_i = socket->internal;
    return socket_i != NULL && cat_socket_internal_is_established(socket_i) &&
           socket_i->ssl != NULL && cat_ssl_is_established(socket_i->ssl);
}
#endif

// TODO: internal version APIs
CAT_API cat_bool_t cat_socket_is_server(const cat_socket_t *socket)
{
    cat_socket_internal_t *socket_i = socket->internal;
    return socket_i != NULL && socket_i->flags & CAT_SOCKET_INTERNAL_FLAG_SERVER;
}

CAT_API cat_bool_t cat_socket_is_server_connection(const cat_socket_t *socket)
{
    cat_socket_internal_t *socket_i = socket->internal;
    return socket_i != NULL && socket_i->flags & CAT_SOCKET_INTERNAL_FLAG_SERVER_CONNECTION;
}

CAT_API cat_bool_t cat_socket_is_client(const cat_socket_t *socket)
{
    cat_socket_internal_t *socket_i = socket->internal;
    return socket_i != NULL && socket_i->flags & CAT_SOCKET_INTERNAL_FLAG_CLIENT;
}

CAT_API const char *cat_socket_get_role_name(const cat_socket_t *socket)
{
    if (cat_socket_is_server_connection(socket)) {
        return "server-connection";
    }
    if (cat_socket_is_client(socket)) {
        return "client";
    }
    if (cat_socket_is_server(socket)) {
        return "server";
    }

    return "unknown";
}

#ifndef CAT_SSL
#define CAT_SOCKET_INTERNAL_SSL_LIVENESS_FAST_CHECK(socket_i, on_success)
#else
#define CAT_SOCKET_INTERNAL_SSL_LIVENESS_FAST_CHECK(socket_i, on_success) do { \
    if (cat_socket_internal_ssl_get_liveness(socket_i)) { \
        on_success; \
    } \
} while (0)

static cat_always_inline cat_bool_t cat_socket_internal_ssl_get_liveness(const cat_socket_internal_t *socket_i)
{
    cat_ssl_t *ssl = socket_i->ssl;
    if (ssl == NULL) {
        return cat_false;
    }
    /* A closed transport can still have readable TLS data in any buffering layer. */
    if (ssl->read_buffer.length > 0 || SSL_pending(ssl->connection) > 0 ||
        BIO_ctrl_pending(SSL_get_rbio(ssl->connection)) > 0) {
        return cat_true;
    }
#if OPENSSL_VERSION_NUMBER >= 0x10100000L && !defined(LIBRESSL_VERSION_NUMBER)
    /* LibreSSL has no SSL_has_pending() */
    return SSL_has_pending(ssl->connection) ? cat_true : cat_false;
#else
    return cat_false;
#endif
}
#endif

CAT_API cat_bool_t cat_socket_has_buffered_data(const cat_socket_t *socket)
{
#ifdef CAT_SSL
    cat_ssl_t *ssl = socket->internal != NULL ? socket->internal->ssl : NULL;
    /* SSL_has_pending can report an incomplete record. That keeps a closed
     * transport alive for EOF checks, but does not make a read immediately ready. */
    return ssl != NULL && (ssl->read_buffer.length != 0 || SSL_pending(ssl->connection) > 0 ||
        BIO_ctrl_pending(SSL_get_rbio(ssl->connection)) > 0);
#else
    (void) socket;
    return cat_false;
#endif
}

static cat_errno_t cat_socket_check_liveness_by_fd(cat_socket_fd_t fd)
{
    char buffer;
    ssize_t error;

#ifdef CAT_OS_UNIX_LIKE
    do {
#endif
        error = recv(fd, &buffer, 1, MSG_PEEK);
#ifdef CAT_OS_UNIX_LIKE
    } while (unlikely(error < 0 && errno == EINTR));
#endif

    if (unlikely(error == 0)) {
        /* connection closed */
        error = CAT_ECONNRESET;
    } else if (unlikely(error < 0)) {
        error = cat_translate_sys_error(cat_sys_errno);
    } else {
        error = 0;
    }
    if (unlikely(error != 0 && error != CAT_EAGAIN && error != CAT_EMSGSIZE)) {
        return (cat_errno_t) error;
    }

    return 0;
}

CAT_API cat_errno_t cat_socket_get_connection_error(const cat_socket_t *socket)
{
    CAT_SOCKET_INTERNAL_GETTER_SILENT(socket, socket_i, return CAT_EBADF);
    CAT_SOCKET_INTERNAL_FD_GETTER_SILENT(socket_i, fd, return CAT_EBADF);
    CAT_SOCKET_INTERNAL_SSL_LIVENESS_FAST_CHECK(socket_i, return 0);

    return cat_socket_check_liveness_by_fd(fd);
}

CAT_API cat_bool_t cat_socket_check_liveness(const cat_socket_t *socket)
{
    CAT_SOCKET_INTERNAL_GETTER(socket, socket_i, return cat_false);
    CAT_SOCKET_INTERNAL_FD_GETTER(socket_i, fd, return cat_false);
    CAT_SOCKET_INTERNAL_SSL_LIVENESS_FAST_CHECK(socket_i, return cat_true);
    cat_errno_t error;

    error = cat_socket_check_liveness_by_fd(fd);

    if (unlikely(error != 0)) {
        /* there was an unrecoverable error */
        cat_update_last_error_with_reason(error, "Socket connection is unavailable");
        return cat_false;
    }

    return cat_true;
}

CAT_API cat_bool_t cat_socket_is_eof_error(cat_errno_t error)
{
    CAT_ASSERT(error < 0);
    CAT_ASSERT(error != CAT_EAGAIN);
    return error != CAT_ETIMEDOUT && error != CAT_ECANCELED;
}

CAT_API cat_bool_t cat_socket_get_address(cat_socket_t *socket, char *buffer, size_t *buffer_size, cat_bool_t is_peer)
{
    const cat_sockaddr_info_t *info;

    info = cat_socket_getname_fast(socket, is_peer);
    if (unlikely(info == NULL)) {
        return cat_false;
    }

    return cat_sockaddr_get_address(&info->address.common, info->length, buffer, buffer_size);
}

CAT_API cat_bool_t cat_socket_get_sock_address(cat_socket_t *socket, char *buffer, size_t *buffer_size)
{
    return cat_socket_get_address(socket, buffer, buffer_size, cat_false);
}

CAT_API cat_bool_t cat_socket_get_peer_address(cat_socket_t *socket, char *buffer, size_t *buffer_size)
{
    return cat_socket_get_address(socket, buffer, buffer_size, cat_true);
}

CAT_API int cat_socket_get_port(cat_socket_t *socket, cat_bool_t is_peer)
{
    const cat_sockaddr_info_t *address;

    address = cat_socket_getname_fast(socket, is_peer);
    if (unlikely(address == NULL)) {
        return -1;
    }

    return cat_sockaddr_get_port(&address->address.common);
}

CAT_API int cat_socket_get_sock_port(cat_socket_t *socket)
{
    return cat_socket_get_port(socket, cat_false);
}

CAT_API int cat_socket_get_peer_port(cat_socket_t *socket)
{
    return cat_socket_get_port(socket, cat_true);
}

CAT_API const char *cat_socket_io_state_name(cat_socket_io_flags_t io_state)
{
    switch (io_state) {
        case CAT_SOCKET_IO_FLAG_READ:
            return "read";
        case CAT_SOCKET_IO_FLAG_CONNECT:
            return "connect";
        case CAT_SOCKET_IO_FLAG_ACCEPT:
            return "accept";
        case CAT_SOCKET_IO_FLAG_WRITE:
            return "write";
        case CAT_SOCKET_IO_FLAG_RDWR:
            return "read or write";
        case CAT_SOCKET_IO_FLAG_BIND:
            return "bind";
        case CAT_SOCKET_IO_FLAG_NONE:
            return "idle";
    }
    CAT_NEVER_HERE("Unknown IO flags");
}

CAT_API const char *cat_socket_io_state_naming(cat_socket_io_flags_t io_state)
{
    switch (io_state) {
        case CAT_SOCKET_IO_FLAG_READ:
            return "reading";
        case CAT_SOCKET_IO_FLAG_CONNECT:
            return "connecting";
        case CAT_SOCKET_IO_FLAG_ACCEPT:
            return "accepting";
        case CAT_SOCKET_IO_FLAG_WRITE:
            return "writing";
        case CAT_SOCKET_IO_FLAG_RDWR:
            return "reading and writing";
        case CAT_SOCKET_IO_FLAG_BIND:
            return "binding";
        case CAT_SOCKET_IO_FLAG_NONE:
            return "idle";
    }
    CAT_NEVER_HERE("Unknown IO flags");
}

CAT_API cat_socket_io_flags_t cat_socket_get_io_state(const cat_socket_t *socket)
{
    CAT_SOCKET_INTERNAL_GETTER(socket, socket_i, return 0);

    return cat_socket_internal_get_io_flags(socket_i);
}

CAT_API const char *cat_socket_get_io_state_name(const cat_socket_t *socket)
{
    return cat_socket_io_state_name(cat_socket_get_io_state(socket));
}

CAT_API const char *cat_socket_get_io_state_naming(const cat_socket_t *socket)
{
    return cat_socket_io_state_naming(cat_socket_get_io_state(socket));
}

/* setter / options */

static cat_always_inline int cat_socket_align_buffer_size(int size)
{
    int pagesize = (int) cat_getpagesize();

    if (unlikely(size < pagesize)) {
        return pagesize;
    }

    return size;
}

static int cat_socket_buffer_size(const cat_socket_t *socket, cat_bool_t is_send, size_t size)
{
    CAT_SOCKET_INTERNAL_GETTER(socket, socket_i, return -1);
    int value = (int) size, error;

    if (size == 0) {
        /* try to get cache */
        int cache_size;
        if (!is_send) {
            cache_size = socket_i->cache.recv_buffer_size;
        } else {
            cache_size = socket_i->cache.send_buffer_size;
        }
        if (cache_size > 0) {
            return cache_size;
        }
    }

    if (!is_send) {
        error = uv_recv_buffer_size(&socket_i->u.handle, &value);
    } else {
        error = uv_send_buffer_size(&socket_i->u.handle, &value);
    }

    if (unlikely(error != 0)) {
        cat_update_last_error_with_reason(error, "Socket %s %s buffer size failed",
            size == 0 ? "get" : "set", is_send ? "send" : "recv");
        return -1;
    }

    /* update cache */
    if (size == 0) {
        value = cat_socket_align_buffer_size(value);
        /* get */
        if (!is_send) {
            socket_i->cache.recv_buffer_size = value;
        } else {
            socket_i->cache.send_buffer_size = value;
        }
    } else {
        /* set */
        if (!is_send) {
            socket_i->cache.recv_buffer_size = -1;
        } else {
            socket_i->cache.send_buffer_size = -1;
        }
    }

    return value;
}

CAT_API int cat_socket_get_recv_buffer_size(const cat_socket_t *socket)
{
    return cat_socket_buffer_size(socket, cat_false, 0);
}

CAT_API int cat_socket_get_send_buffer_size(const cat_socket_t *socket)
{
    return cat_socket_buffer_size(socket, cat_true, 0);
}

CAT_API int cat_socket_set_recv_buffer_size(cat_socket_t *socket, int size)
{
    return cat_socket_buffer_size(socket, cat_false, cat_socket_align_buffer_size(size));
}

CAT_API int cat_socket_set_send_buffer_size(cat_socket_t *socket, int size)
{
    return cat_socket_buffer_size(socket, cat_true, cat_socket_align_buffer_size(size));
}

/* we always set the flag for extending (whether it works or not) */
#define CAT_SOCKET_INTERNAL_SET_FLAG(_socket_i, _flag, _enable) do { \
    if (_enable) { \
        _socket_i->option_flags |= (CAT_SOCKET_OPTION_FLAG_##_flag); \
    } else { \
        _socket_i->option_flags &= ~(CAT_SOCKET_OPTION_FLAG_##_flag); \
    } \
} while (0)

CAT_API cat_bool_t cat_socket_get_tcp_nodelay(const cat_socket_t *socket)
{
    CAT_SOCKET_INTERNAL_GETTER_SILENT(socket, socket_i, return cat_false);

    return !(socket_i->option_flags & CAT_SOCKET_OPTION_FLAG_TCP_DELAY);
}

CAT_API cat_bool_t cat_socket_set_tcp_nodelay(cat_socket_t *socket, cat_bool_t enable)
{
    CAT_SOCKET_INTERNAL_GETTER(socket, socket_i, return cat_false);
    CAT_SOCKET_INTERNAL_TCP_ONLY(socket_i, return cat_false);

    CAT_SOCKET_INTERNAL_SET_FLAG(socket_i, TCP_DELAY, !enable);
    if (!cat_socket_is_open(socket)) {
        return cat_true;
    }
    if (!!(socket_i->u.tcp.flags & UV_HANDLE_TCP_NODELAY) != enable) {
        int error = uv_tcp_nodelay(&socket_i->u.tcp, enable);
        if (unlikely(error != 0)) {
            cat_update_last_error_with_reason(error, "Socket %s TCP nodelay failed", enable ? "enable" : "disable");
            return cat_false;
        }
    }

    return cat_true;
}

CAT_API cat_bool_t cat_socket_get_tcp_keepalive(const cat_socket_t *socket)
{
    CAT_SOCKET_INTERNAL_GETTER_SILENT(socket, socket_i, return cat_false);

    return socket_i->option_flags & CAT_SOCKET_OPTION_FLAG_TCP_KEEPALIVE;
}

CAT_API unsigned int cat_socket_get_tcp_keepalive_delay(const cat_socket_t *socket)
{
    CAT_SOCKET_INTERNAL_GETTER_SILENT(socket, socket_i, return 0);

    return socket_i->options.tcp_keepalive_delay;
}

CAT_API cat_bool_t cat_socket_set_tcp_keepalive(cat_socket_t *socket, cat_bool_t enable, unsigned int delay)
{
    CAT_SOCKET_INTERNAL_GETTER(socket, socket_i, return cat_false);
    CAT_SOCKET_INTERNAL_TCP_ONLY(socket_i, return cat_false);
    cat_bool_t changed;

    CAT_SOCKET_INTERNAL_SET_FLAG(socket_i, TCP_KEEPALIVE, enable);
    if (enable) {
        if (delay == 0) {
            delay = CAT_SOCKET_G(options.tcp_keepalive_delay);
        }
    } else {
        delay = 0;
    }
    changed = delay != socket_i->options.tcp_keepalive_delay;
    socket_i->options.tcp_keepalive_delay = delay;
    if (!cat_socket_is_open(socket)) {
        return cat_true;
    }
    if (!!(socket_i->u.tcp.flags & UV_HANDLE_TCP_KEEPALIVE) != enable || changed) {
        int error = uv_tcp_keepalive(&socket_i->u.tcp, enable, delay);
        if (unlikely(error != 0)) {
            cat_update_last_error_with_reason(error, "Socket %s TCP Keep-Alive to %u failed", enable ? "enable" : "disable", delay);
            return cat_false;
        }
    }

    return cat_true;
}

CAT_API cat_bool_t cat_socket_get_udp_broadcast(const cat_socket_t *socket)
{
    CAT_SOCKET_INTERNAL_GETTER_SILENT(socket, socket_i, return cat_false);

    return socket_i->option_flags & CAT_SOCKET_OPTION_FLAG_UDP_BROADCAST;
}

CAT_API cat_bool_t cat_socket_set_udp_broadcast(cat_socket_t *socket, cat_bool_t enable)
{
    CAT_SOCKET_INTERNAL_GETTER(socket, socket_i, return cat_false);
    CAT_SOCKET_INTERNAL_UDP_ONLY(socket_i, return cat_false);
    int error;

    CAT_SOCKET_INTERNAL_SET_FLAG(socket_i, UDP_BROADCAST, enable);
    if (!cat_socket_is_open(socket)) {
        return cat_true;
    }
    error = uv_udp_set_broadcast(&socket_i->u.udp, enable);
    if (unlikely(error != 0)) {
        cat_update_last_error_with_reason(error, "Socket %s UDP broadcast failed", enable ? "enable" : "disable");
        return cat_false;
    }

    return cat_true;
}

CAT_API cat_bool_t cat_socket_is_tcp_reuseport_load_balancing_supported(void)
{
#if defined(__FreeBSD__) && __FreeBSD__ >= 12 && defined(SO_REUSEPORT_LB)
    return cat_true;
#elif (defined(__linux__) || \
       defined(_AIX73) || \
       (defined(__DragonFly__) && __DragonFly_version >= 300600) || \
       (defined(UV__SOLARIS_11_4) && UV__SOLARIS_11_4)) && \
       defined(SO_REUSEPORT)
    return cat_true;
#else
    return cat_false;
#endif
}

/* helper */

CAT_API int cat_socket_get_local_free_port(void)
{
    cat_socket_t socket;
    int port = -1;

    if (cat_socket_create(&socket, CAT_SOCKET_TYPE_TCP) == &socket) {
        if (cat_socket_bind_to(&socket, CAT_STRL("127.0.0.1"), 0)) {
            port = cat_socket_get_sock_port(&socket);
        }
        cat_socket_close(&socket);
    }
    if (port < 0) {
        cat_update_last_error_with_previous("Socket get local free port failed");
    }

    return port;
}

static void cat_socket_dump_callback(uv_handle_t* handle, void* arg)
{
    (void) arg;

    cat_socket_internal_t *socket_i;

    // this convert makes MSVC happy (C4061)
    switch ((int) handle->type) {
        case UV_TCP:
            socket_i = cat_container_of(handle, cat_socket_internal_t, u.tcp);
            break;
        case UV_NAMED_PIPE:
            socket_i = cat_container_of(handle, cat_socket_internal_t, u.pipe);
            break;
        case UV_TTY:
            socket_i = cat_container_of(handle, cat_socket_internal_t, u.tty);
            break;
        case UV_UDP:
            socket_i = cat_container_of(handle, cat_socket_internal_t, u.udp);
            break;
        default:
            return;
    }

    CAT_QUEUE_FOREACH_DATA_START(&socket_i->sockets, cat_socket_t, node, socket) {
        cat_socket_fd_t fd = CAT_SOCKET_INVALID_FD;
        const char *type_name = "unknown", *io_state_naming = "unavailable", *role = "unknown";
        char sock_addr[CAT_SOCKADDR_MAX_PATH] = "unknown", peer_addr[CAT_SOCKADDR_MAX_PATH] = "unknown";
        size_t sock_addr_size = sizeof(sock_addr), peer_addr_size = sizeof(peer_addr);
        int sock_port = -1, peer_port = -1;
        CAT_ASSERT(socket->internal == socket_i && "Socket internal mismatch");
        fd = cat_socket_internal_get_fd_fast(socket_i);
        type_name = cat_socket_get_type_name(socket);
        io_state_naming = cat_socket_get_io_state_naming(socket);
        role = cat_socket_get_role_name(socket);
        (void) cat_socket_get_sock_address(socket, sock_addr, &sock_addr_size);
        sock_port = cat_socket_get_sock_port(socket);
        (void) cat_socket_get_sock_address(socket, peer_addr, &peer_addr_size);
        peer_port = cat_socket_get_peer_port(socket);
        CAT_LOG_INFO(SOCKET, "%-4s id:%-6d fd: %-6d io: %-12s role: %-7s addr: %s:%d, peer: %s:%d",
                        type_name, (int) socket->id, (int) fd, io_state_naming, role, sock_addr, sock_port, peer_addr, peer_port);
    } CAT_QUEUE_FOREACH_DATA_END();
}

CAT_API void cat_socket_dump_all(void)
{
    uv_walk(&CAT_EVENT_G(loop), cat_socket_dump_callback, NULL);
}

static void cat_socket_close_by_handle_callback(uv_handle_t* handle, void* arg)
{
    (void) arg;

    cat_socket_internal_t *socket_i;

    // this convert makes MSVC happy (C4061)
    switch ((int) handle->type) {
        case UV_TCP:
            socket_i = cat_container_of(handle, cat_socket_internal_t, u.tcp);
            break;
        case UV_NAMED_PIPE:
            socket_i = cat_container_of(handle, cat_socket_internal_t, u.pipe);
            break;
        case UV_TTY:
            socket_i = cat_container_of(handle, cat_socket_internal_t, u.tty);
            break;
        case UV_UDP:
            socket_i = cat_container_of(handle, cat_socket_internal_t, u.udp);
            break;
        default:
            return;
    }

    cat_socket_internal_close(socket_i, NULL, cat_false);
}

CAT_API void cat_socket_close_all(void)
{
    uv_walk(&CAT_EVENT_G(loop), cat_socket_close_by_handle_callback, NULL);
}

/* pipe */

CAT_API cat_bool_t cat_pipe(cat_os_fd_t fds[2], cat_pipe_flags read_flags, cat_pipe_flags write_flags)
{
    int error;

    error = uv_pipe(fds, read_flags, write_flags);

    if (unlikely(error != 0)) {
        cat_update_last_error_with_reason(error, "Pipe create failed");
        return cat_false;
    }

    return cat_true;
}

/* for poll emulation */

static cat_bool_t cat_socket_fd_has_accepted_fd(cat_socket_fd_t fd)
{
    cat_socket_internal_t lookup;
    cat_socket_internal_t *socket_i;
    lookup.cache.fd = fd;
    socket_i = RB_FIND(cat_socket_internal_tree_s, &CAT_SOCKET_G(internal_tree), &lookup);
    if (socket_i == NULL) {
        return cat_false;
    }
#ifndef CAT_OS_WIN
    if (socket_i->type & CAT_SOCKET_TYPE_FLAG_STREAM) {
        return socket_i->u.stream.accepted_fd != -1;
    }
#else
    if ((socket_i->type & CAT_SOCKET_TYPE_TCP) == CAT_SOCKET_TYPE_TCP) {
        uv_tcp_accept_t* req = socket_i->u.tcp.tcp.serv.pending_accepts;
        return req != NULL && req->accept_socket != INVALID_SOCKET;
    } else if ((socket_i->type & CAT_SOCKET_TYPE_PIPE) == CAT_SOCKET_TYPE_PIPE) {
        uv_pipe_accept_t* req = socket_i->u.pipe.pipe.serv.pending_accepts;
        if (socket_i->u.pipe.ipc) {
            return uv_pipe_pending_count(&socket_i->u.pipe) > 0;
        } else {
            return req != NULL;
        }
    }
#endif
    return cat_false;
}

static cat_ret_t cat_socket_poll_one_emulate(cat_os_socket_t fd, cat_pollfd_events_t events, cat_pollfd_events_t *revents)
{
    if (original_cat_poll_one_emulate != NULL) {
        cat_ret_t ret = original_cat_poll_one_emulate(fd, events, revents);
        if (ret != CAT_RET_NONE) {
            return ret;
        }
    }
    if ((events & POLLIN) && cat_socket_fd_has_accepted_fd(fd)) {
        *revents = POLLIN;
        return CAT_RET_OK;
    }
    return CAT_RET_NONE;
}

static int cat_socket_poll_emulate(cat_pollfd_t *fds, cat_nfds_t nfds)
{
    if (original_cat_poll_emulate != NULL) {
        int ret = original_cat_poll_emulate(fds, nfds);
        if (ret != 0) {
            return ret;
        }
    }
    cat_nfds_t i;
    int n = 0;
    for (i = 0; i < nfds; i++) {
        cat_pollfd_t *fd = &fds[i];
        if ((fd->events & POLLIN) &&
            cat_socket_fd_has_accepted_fd(fd->fd)) {
            fd->revents = POLLIN;
            n++;
        }
    }
    return n;
}
