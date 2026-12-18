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
  | Author: dixyes <dixyes@gmail.com>                                        |
  +--------------------------------------------------------------------------+
 */

#include "swow_stream.h"

#include "cat.h"
#include "cat_ssl.h"
#include "cat_socket.h"

#include "swow_ssl.h"
#include "swow_socket.h"
#include "swow_utils.h"

#include "streams/php_streams_int.h"
#include "zend_hash.h"
#include "zend_portability.h"
#include "main/fopen_wrappers.h"

#ifdef CAT_SSL

#if OPENSSL_VERSION_NUMBER < 0x40100000L
/* ASN1_STRING_get_length() arrived in OpenSSL 4.1 as the size_t replacement for
 * the now deprecated int-returning ASN1_STRING_length() */
#define ASN1_STRING_get_length(string) ((size_t) ASN1_STRING_length(string))
#endif

bool swow_ssl_resolve_stream_path(zend_string *path, const char *option_name, char *resolved_path)
{
    if (ZSTR_LEN(path) == 0) {
        resolved_path[0] = '\0';
        return true;
    }
    // Keep PHP path length and open_basedir checks before OpenSSL consumes a C string.
    if (swow_check_null_path(ZSTR_VAL(path), ZSTR_LEN(path))) {
        php_error_docref(NULL, E_WARNING,
            "Path for %s in ssl stream context option must not contain any null bytes", option_name);
        return false;
    }
    return expand_filepath(ZSTR_VAL(path), resolved_path) != NULL && php_check_open_basedir(resolved_path) == 0;
}

cat_bool_t swow_load_stream_cafile(cat_ssl_context_t *context, struct cat_socket_crypto_options_s *options)
{
    php_stream *stream;
    X509 *cert;
    BIO *buffer;
    int buffer_active = 0;
    char *line = NULL;
    size_t line_len;
    long certs_added = 0;
    X509_STORE *cert_store = SSL_CTX_get_cert_store(context->ctx);

    if (options->ca_file == NULL || options->ca_file[0] == '\0') {
        return cat_false;
    }

    // printf("load file %s\n", cafile);
    cat_bool_t hooking_plain_wrapper = SWOW_STREAM_G(hooking_plain_wrapper);
    cat_bool_t hooking_stdio_ops = SWOW_STREAM_G(hooking_stdio_ops);
    SWOW_STREAM_G(hooking_plain_wrapper) = cat_false;
    SWOW_STREAM_G(hooking_stdio_ops) = cat_false;

    stream = php_stream_open_wrapper(options->ca_file, "rb", 0, NULL);

    if (stream == NULL) {
        php_error(E_WARNING, "failed loading cafile stream: `%s'", options->ca_file);
        goto end;
    } else if (stream->wrapper->is_url) {
        php_stream_close(stream);
        php_error(E_WARNING, "remote cafile streams are disabled for security purposes");
        goto end;
    }

    cert_start: {
        line = php_stream_get_line(stream, NULL, 0, &line_len);
        if (line == NULL) {
            goto stream_complete;
        } else if (!strcmp(line, "-----BEGIN CERTIFICATE-----\n") ||
            !strcmp(line, "-----BEGIN CERTIFICATE-----\r\n")
        ) {
            buffer = BIO_new(BIO_s_mem());
            buffer_active = 1;
            goto cert_line;
        } else {
            efree(line);
            goto cert_start;
        }
    }

    cert_line: {
        BIO_puts(buffer, line);
        efree(line);
        line = php_stream_get_line(stream, NULL, 0, &line_len);
        if (line == NULL) {
            goto stream_complete;
        } else if (!strcmp(line, "-----END CERTIFICATE-----") ||
            !strcmp(line, "-----END CERTIFICATE-----\n") ||
            !strcmp(line, "-----END CERTIFICATE-----\r\n")
        ) {
            goto add_cert;
        } else {
            goto cert_line;
        }
    }

    add_cert: {
        BIO_puts(buffer, line);
        efree(line);
        cert = PEM_read_bio_X509(buffer, NULL, 0, NULL);
        BIO_free(buffer);
        buffer_active = 0;
        if (cert != NULL) {
            if (X509_STORE_add_cert(cert_store, cert)) {
                ++certs_added;
            } else {
                ERR_clear_error();
            }
            X509_free(cert);
        }
        goto cert_start;
    }

    stream_complete: {
        php_stream_close(stream);
        if (buffer_active == 1) {
            BIO_free(buffer);
        }
    }

    if (certs_added == 0) {
        php_error(E_WARNING, "no valid certs found cafile stream: `%s'", options->ca_file);
    }

end:
    SWOW_STREAM_G(hooking_plain_wrapper) = hooking_plain_wrapper;
    SWOW_STREAM_G(hooking_stdio_ops) = hooking_stdio_ops;
    return certs_added > 0;
}

cat_bool_t swow_ssl_enable_peer_fingerprint_verify(zval *zpeer_fingerprint, cat_ssl_peer_fingerprint_t **pfingerprints, int php_warning) {
    cat_bool_t ret = cat_false;
    cat_ssl_peer_fingerprint_t *fingerprints = NULL;
    ZVAL_DEREF(zpeer_fingerprint);
    /*
     * according to PHP documentation:
     * When a string is used, the length will determine which hashing algorithm is applied, either "md5" (32) or "sha1" (40).
     * When an array is used, the keys indicate the hashing algorithm name and each corresponding value is the expected digest. 
     * but this error handling behavior is not confirmed to PHP
     * we error here right now, donot continue
     * (PHP will try to connect/accept then verify the fingerprint and it will fail)
     */
    if (Z_TYPE_P(zpeer_fingerprint) == IS_STRING) {
        // single kind of fingerprint
        fingerprints = (cat_ssl_peer_fingerprint_t *) cat_calloc(2 * sizeof(cat_ssl_peer_fingerprint_t) + EVP_MAX_MD_SIZE, 1);
#if CAT_ALLOC_HANDLE_ERRORS
        if (unlikely(fingerprints == NULL)) {
            if (php_warning) {
                cat_update_last_error(CAT_ENOMEM, "failed to allocate memory for peer fingerprints");
            } else {
                swow_throw_exception(swow_socket_exception_ce, CAT_ENOMEM, "failed to allocate memory for peer fingerprints");
            }
            goto _cleanup;
        }
#endif
        switch (Z_STRLEN_P(zpeer_fingerprint)) {
        case 32:
            fingerprints[0].algorithm = "md5";
            break;
        case 40:
            fingerprints[0].algorithm = "sha1";
            break;
        default:
            if (php_warning) {
                // php will try to get the digest with algorithm (const char *) NULL, then fail
                // so we fail here right now with "Unknown digest algorithm" error
                cat_update_last_error(CAT_EINVAL, "Unknown digest algorithm");
            } else {
                swow_throw_exception(swow_socket_exception_ce, CAT_EINVAL, "invalid peer fingerprint length: %zu, only md5 (32) or sha1 (40) are supported", Z_STRLEN_P(zpeer_fingerprint));
            }
            goto _cleanup;
        }
        if (swow_utils_parse_hex_string(
            (unsigned char *) (fingerprints + 2),
            Z_STRVAL_P(zpeer_fingerprint),
            Z_STRLEN_P(zpeer_fingerprint)
        ) < 0) {
            if (php_warning) {
                // php will try to get the digest with algorithm (const char *) NULL, then fail
                // so we fail here right now with "peer_fingerprint match failure" error
                cat_update_last_error(CAT_EINVAL, "peer_fingerprint match failure");
            } else {
                swow_throw_exception(swow_socket_exception_ce, CAT_EINVAL, "invalid peer fingerprint, expected hex string");
            }
            goto _cleanup;
        }
        fingerprints[0].fingerprint = (unsigned char *) (fingerprints + 2);
        ret = cat_true;
        goto _cleanup;
    } else if (Z_TYPE_P(zpeer_fingerprint) == IS_ARRAY) {
        uint32_t count = zend_hash_num_elements(Z_ARR_P(zpeer_fingerprint));
        if (count == 0) {
            if (php_warning) {
                php_error_docref(NULL, E_WARNING, "Invalid peer_fingerprint array; [algo => fingerprint] form required");
                // php will try to compare the fingerprint, so we warn here
                cat_update_last_error(CAT_EINVAL, "peer_fingerprint match failure");
            } else {
                swow_throw_exception(swow_socket_exception_ce, CAT_EINVAL, "invalid peer fingerprint, expected array with at least one element");
            }
            goto _cleanup;
        }
        fingerprints = (cat_ssl_peer_fingerprint_t *) cat_calloc(
            count * (EVP_MAX_MD_SIZE + sizeof(cat_ssl_peer_fingerprint_t)) + sizeof(cat_ssl_peer_fingerprint_t),
            1
        );
#if CAT_ALLOC_HANDLE_ERRORS
        if (unlikely(fingerprints == NULL)) {
            if (php_warning) {
                cat_update_last_error(CAT_ENOMEM, "failed to allocate memory for peer fingerprints");
            } else {
                swow_throw_exception(swow_socket_exception_ce, CAT_ENOMEM, "failed to allocate memory for peer fingerprints");
            }
            goto _cleanup;
        }
#endif
        unsigned char *p_binary_digest = (unsigned char *) (fingerprints + count + 1);
        size_t i = 0;
        ZEND_HASH_FOREACH_STR_KEY_VAL(Z_ARRVAL_P(zpeer_fingerprint), zend_string *key, zval *value) {
            if (value != NULL) {
                ZVAL_DEREF(value);
            }
            if (key == NULL || value == NULL || Z_TYPE_P(value) != IS_STRING) {
                if (php_warning) {
                    php_error_docref(NULL, E_WARNING, "Invalid peer_fingerprint array; [algo => fingerprint] form required");
                    // php will try to compare the fingerprint, so we warn here
                    cat_update_last_error(CAT_EINVAL, "peer_fingerprint match failure");
                } else {
                    swow_throw_exception(swow_socket_exception_ce, CAT_EINVAL, "invalid peer fingerprint, expected array with string key and hex string value");
                }
                goto _cleanup;
            }
            // I'm not sure if ZSTR_VAL(key) is null-terminated
            // but PHP passes it to EVP_get_digestbyname/OBJ_NAME_get
            // so we assume it is null-terminated
            fingerprints[i].algorithm = ZSTR_VAL(key);

            // check if the algo is supported
            const EVP_MD *md = (const EVP_MD *) OBJ_NAME_get(fingerprints[i].algorithm, OBJ_NAME_TYPE_MD_METH);
            if (md == NULL) {
                if (php_warning) {
                    cat_update_last_error(CAT_EINVAL, "Unknown digest algorithm");
                } else {
                    swow_throw_exception(swow_socket_exception_ce, CAT_EINVAL, "invalid peer fingerprint algorithm \"%s\"", ZSTR_VAL(key));
                }
                goto _cleanup;
            }
            size_t digest_length = (size_t) EVP_MD_size(md);
            if (2 * digest_length != Z_STRLEN_P(value)) {
                if (php_warning) {
                    cat_update_last_error(CAT_EINVAL, "peer_fingerprint match failure");
                } else {
                    swow_throw_exception(swow_socket_exception_ce, CAT_EINVAL, "invalid peer fingerprint hex string length, expected %zu, got %zu", 2 * digest_length, Z_STRLEN_P(value));
                }
                goto _cleanup;
            }

            if (swow_utils_parse_hex_string(
                p_binary_digest + (i * EVP_MAX_MD_SIZE),
                Z_STRVAL_P(value),
                Z_STRLEN_P(value)
            ) < 0) {
                if (php_warning) {
                    cat_update_last_error(CAT_EINVAL, "peer_fingerprint match failure");
                } else {
                    swow_throw_exception(swow_socket_exception_ce, CAT_EINVAL, "invalid peer fingerprint value, expected hex string");
                }
                goto _cleanup;
            }
            fingerprints[i].fingerprint = p_binary_digest + (i * EVP_MAX_MD_SIZE);
            i++;
        } ZEND_HASH_FOREACH_END();
        ret = cat_true;
        goto _cleanup;
    } else {
        if (php_warning) {
            cat_update_last_error(CAT_EINVAL, "Expected peer fingerprint must be a string or an array");
        } else {
            swow_throw_exception(swow_socket_exception_ce, CAT_EINVAL, "invalid peer fingerprint, expected string or array");
        }
        goto _cleanup;
    }
_cleanup:
    if (ret == cat_false && fingerprints != NULL) {
        cat_free(fingerprints);
        fingerprints = NULL;
    }
    *pfingerprints = fingerprints;
    return ret;
}

#ifndef OPENSSL_NO_TLSEXT

// TODO: implement this (open_basedir limitation)
// // from ext/openssl/openssl.c @ 2d50c06de5ff038b71be6304b47021ac3be02572

// /* openssl file path check error function */
// static void swow_php_openssl_check_path_error(uint32_t arg_num, int type, const char *format, ...)
// {
//     va_list va;

//     va_start(va, format);

//     if (type == E_ERROR) {
//         zend_argument_error_variadic(zend_ce_value_error, zend_active_function(), arg_num, format, va);
//     } else {
//         php_verror(NULL, type, format, va);
//     }
//     va_end(va);
// }

// /* openssl file path check extended */
// static bool swow_php_openssl_check_path_ex(
//         const char *file_path, size_t file_path_len, char *real_path, uint32_t arg_num,
//         bool contains_file_protocol, bool is_from_array, const char *option_name,
//         php_stream *stream)
// {
//     const char *fs_file_path;
//     size_t fs_file_path_len;
//     const char *error_msg = NULL;
//     int error_type = E_WARNING;

//     if (file_path_len == 0) {
//         real_path[0] = '\0';
//         return true;
//     }

//     if (contains_file_protocol) {
//         size_t path_prefix_len = sizeof("file://") - 1;
//         if (file_path_len <= path_prefix_len) {
//             return false;
//         }
//         fs_file_path = file_path + path_prefix_len;
//         fs_file_path_len = file_path_len - path_prefix_len;
//     } else {
//         fs_file_path = file_path;
//         fs_file_path_len = file_path_len;
//     }

//     if (zend_char_has_nul_byte(fs_file_path, fs_file_path_len)) {
//         error_msg = "must not contain any null bytes";
//         error_type = E_ERROR;
//     } else if (expand_filepath(fs_file_path, real_path) == NULL) {
//         error_msg = "must be a valid file path";
//     }

//     if (error_msg != NULL) {
//         if (arg_num == 0) {
//             const char *option_title = option_name ? option_name : "unknown";
//             const char *option_label = is_from_array ? "array item" : "option";
//             if (stream != NULL) {
//                 php_stream_warn(stream, InvalidPath, "Path for %s %s %s",
//                         option_title, option_label, error_msg);
//             } else {
//                 php_error_docref(NULL, E_WARNING, "Path for %s %s %s",
//                         option_title, option_label, error_msg);
//             }
//         } else if (is_from_array && option_name != NULL) {
//             swow_php_openssl_check_path_error(
//                     arg_num, error_type, "option %s array item %s", option_name, error_msg);
//         } else if (is_from_array) {
//             swow_php_openssl_check_path_error(arg_num, error_type, "array item %s", error_msg);
//         } else if (option_name != NULL) {
//             swow_php_openssl_check_path_error(
//                     arg_num, error_type, "option %s %s", option_name, error_msg);
//         } else {
//             swow_php_openssl_check_path_error(arg_num, error_type, "%s", error_msg);
//         }
//     } else if (!php_check_open_basedir(real_path)) {
//         return true;
//     }

//     return false;
// }

// // from ext/openssl/php_openssl.h @ 6aca6e30bb4ecf062d3d863de254b8b1d0914a8f

// /* openssl file path extra check with zend string */
// static inline bool swow_php_openssl_check_path_str_ex(
//     zend_string *file_path, char *real_path, uint32_t arg_num,
//     bool contains_file_protocol, bool is_from_array, const char *option_name,
//     struct _php_stream *stream)
// {
//     return swow_php_openssl_check_path_ex(
//         ZSTR_VAL(file_path), ZSTR_LEN(file_path), real_path, arg_num, contains_file_protocol,
//         is_from_array, option_name, stream);
// }

static void swow_ssl_server_sni_data_destructor(zval *zcontext) {
    cat_ssl_context_t *context = (cat_ssl_context_t *) Z_PTR_P(zcontext);
    cat_ssl_context_close(context);
}

swow_ssl_server_sni_data_t *swow_ssl_server_sni_data_alloc(void) {
    swow_ssl_server_sni_data_t *contexts =
        (swow_ssl_server_sni_data_t *) cat_calloc(1, sizeof(swow_ssl_server_sni_data_t));
#if CAT_ALLOC_HANDLE_ERRORS
    // let caller handle the error
    if (unlikely(contexts == NULL)) {
        return NULL;
    }
#endif
    zend_hash_init(&contexts->fullmatch, 0, NULL, NULL, true);
    zend_hash_init(&contexts->wildcard, 0, NULL, NULL, true);
    zend_hash_init(&contexts->contexts, 0, NULL, swow_ssl_server_sni_data_destructor, true);
    return contexts;
}

static inline void swow_ssl_server_sni_data_add_cert(
    swow_ssl_server_sni_data_t *contexts,
    const char *matcher, size_t matcher_len, cat_ssl_context_t *ctx
) {
    if (matcher_len > 2 && matcher[0] == '*' && matcher[1] == '.') {
        // wildcard matcher
        zend_hash_str_add_new_ptr(&contexts->wildcard, matcher + 2, matcher_len - 2, ctx);
    } else {
        // fullmatch matcher
        zend_hash_str_add_new_ptr(&contexts->fullmatch, matcher, matcher_len, ctx);
    }
}


void swow_ssl_server_sni_data_free(swow_ssl_server_sni_data_t *contexts) {
    if (contexts == NULL) {
        return;
    }
    zend_hash_destroy(&contexts->fullmatch);
    zend_hash_destroy(&contexts->wildcard);
    zend_hash_destroy(&contexts->contexts);
    cat_free(contexts);
}

static zend_always_inline cat_bool_t load_sni_server_cert_and_key_from_file(
    SSL_CTX *ctx, const char *cert_path, const char *key_path, int php_warning
) {
    if (SSL_CTX_use_certificate_chain_file(ctx, cert_path) != 1) {
        if (php_warning) {
            php_error_docref(NULL, E_WARNING,
                "Failed setting local cert chain file `%s'; " \
                "check that your cafile/capath settings include " \
                "details of your certificate and its issuer",
                cert_path
            );
        } else {
            swow_throw_exception(swow_socket_exception_ce, CAT_ESSL, "Failed setting local cert chain file '%s'", cert_path);
        }
        return cat_false;
    }
    if (SSL_CTX_use_PrivateKey_file(ctx, key_path, SSL_FILETYPE_PEM) != 1) {
        if (php_warning) {
            php_error_docref(NULL, E_WARNING,
                "Failed setting private key from file `%s'",
                key_path
            );
        } else {
            swow_throw_exception(swow_socket_exception_ce, CAT_ESSL, "Failed setting private key from file '%s'", key_path);
        }
        return cat_false;
    }

    return cat_true;
}

static bool swow_ssl_resolve_sni_path(zend_string *path, const char *option_name, char *resolved_path, bool php_warning)
{
    if (php_warning) {
        if (!swow_ssl_resolve_stream_path(path, option_name, resolved_path)) {
            cat_update_last_error(CAT_EINVAL, "Invalid path for %s in SNI_server_certs", option_name);
            return false;
        }
        return true;
    }
    if (ZSTR_LEN(path) == 0) {
        resolved_path[0] = '\0';
        return true;
    }
    if (swow_check_null_path(ZSTR_VAL(path), ZSTR_LEN(path))) {
        zend_value_error("Path for %s in SNI_server_certs must not contain any null bytes", option_name);
        return false;
    }
    if (expand_filepath(ZSTR_VAL(path), resolved_path) == NULL || php_check_open_basedir(resolved_path) != 0) {
        if (!EG(exception)) {
            swow_throw_exception(swow_socket_exception_ce, CAT_EINVAL, "Invalid path for %s in SNI_server_certs", option_name);
        }
        return false;
    }
    return true;
}

cat_bool_t swow_ssl_enable_server_sni(const zval *zconfig, swow_ssl_server_sni_data_t *contexts, bool php_warning) {
    ZVAL_DEREF(zconfig);
    if (Z_TYPE_P(zconfig) != IS_ARRAY) {
        // not supported
        if (php_warning) {
            cat_update_last_error(CAT_EINVAL, "SNI_server_certs requires an array mapping host names to cert paths");
        } else {
            swow_throw_exception(swow_socket_exception_ce, CAT_EINVAL, "SNI_server_certs requires an array of configs");
        }
        return cat_false;
    }

    if (zend_hash_num_elements(Z_ARRVAL_P(zconfig)) == 0) {
        // empty array
        if (php_warning) {
            cat_update_last_error(CAT_EINVAL, "SNI_server_certs host cert array must not be empty");
        } else {
            swow_throw_exception(swow_socket_exception_ce, CAT_EINVAL, "SNI_server_certs host cert array must not be empty");
        }
        return cat_false;
    }

    ZEND_HASH_REVERSE_FOREACH_STR_KEY_VAL(Z_ARRVAL_P(zconfig), zend_string *key, zval *config) {
        cat_ssl_context_t *ctx = cat_ssl_context_create(CAT_SSL_METHOD_TLS, CAT_SSL_PROTOCOLS_ALL); // TODO: DTLS
        if (ctx == NULL) {
            if (php_warning) {
                cat_update_last_error(CAT_ESSL, "Failed creating SSL context");
            } else {
                swow_throw_exception(swow_socket_exception_ce, CAT_ESSL, "Failed creating SSL context");
            }
            return cat_false;
        }
        zend_hash_next_index_insert_ptr(&contexts->contexts, ctx);

        ZVAL_DEREF(config);
        if (Z_TYPE_P(config) == IS_ARRAY) {
            // if it is an array, it is a config like { "local_cert" => "path/to/cert.pem", "local_pk" => "path/to/key.pem" }
            // we need to load the cert and key from the array
            zval *zcert, *zpkey;
            const char *cert_opt_name, *key_opt_name;
            char resolved_cert[MAXPATHLEN];
            char resolved_key[MAXPATHLEN];
            if (php_warning) {
                // for PHP stream, uses "local_cert" and "local_pk"
                cert_opt_name = "local_cert";
                key_opt_name = "local_pk";
                zcert = zend_hash_str_find(Z_ARRVAL_P(config), CAT_STRL("local_cert"));
                zpkey = zend_hash_str_find(Z_ARRVAL_P(config), CAT_STRL("local_pk"));
            } else {
                // for Swow, uses "certificate" and "certificate_key"
                cert_opt_name = "certificate";
                key_opt_name = "certificate_key";
                zcert = zend_hash_str_find(Z_ARRVAL_P(config), CAT_STRL("certificate"));
                zpkey = zend_hash_str_find(Z_ARRVAL_P(config), CAT_STRL("certificate_key"));
            }

            if (zcert == NULL) {
                if (php_warning) {
                    cat_update_last_error(CAT_EINVAL, "local_cert not present in the array");
                } else {
                    swow_throw_exception(swow_socket_exception_ce, CAT_EINVAL, "certificate not present in SNI_server_certs");
                }
                goto _failed;
            }
            if (zpkey == NULL) {
                if (php_warning) {
                    cat_update_last_error(CAT_EINVAL, "local_pk not present in the array");
                } else {
                    swow_throw_exception(swow_socket_exception_ce, CAT_EINVAL, "certificate_key not present in SNI_server_certs");
                }
                goto _failed;
            }

            ZVAL_DEREF(zcert);
            ZVAL_DEREF(zpkey);
            if (Z_TYPE_P(zcert) != IS_STRING) {
                if (php_warning) {
                    cat_update_last_error(CAT_EINVAL, "local_cert must be a string");
                } else {
                    swow_throw_exception(swow_socket_exception_ce, CAT_EINVAL, "certificate must be a string in SNI_server_certs");
                }
                goto _failed;
            }
            if (Z_TYPE_P(zpkey) != IS_STRING) {
                if (php_warning) {
                    cat_update_last_error(CAT_EINVAL, "local_pk must be a string");
                } else {
                    swow_throw_exception(swow_socket_exception_ce, CAT_EINVAL, "certificate_key must be a string in SNI_server_certs");
                }
                goto _failed;
            }

            if (!swow_ssl_resolve_sni_path(Z_STR_P(zcert), cert_opt_name, resolved_cert, php_warning) ||
                !swow_ssl_resolve_sni_path(Z_STR_P(zpkey), key_opt_name, resolved_key, php_warning)) {
                goto _failed;
            }
            if (!load_sni_server_cert_and_key_from_file(ctx->ctx, resolved_cert, resolved_key, php_warning)) {
                goto _failed;
            }

        } else if (Z_TYPE_P(config) == IS_STRING) {
            char resolved_path[MAXPATHLEN];
            if (!swow_ssl_resolve_sni_path(Z_STR_P(config), "SNI_server_certs", resolved_path, php_warning)) {
                goto _failed;
            }
            if (!load_sni_server_cert_and_key_from_file(ctx->ctx, resolved_path, resolved_path, php_warning)) {
                goto _failed;
            }
        } else {
            // not supported
            if (php_warning) {
                cat_update_last_error(CAT_ENOENT, "SNI_server_certs options values must be of type array|string");
            } else {
                swow_throw_exception(swow_socket_exception_ce, CAT_ENOENT, "SNI_server_certs value must be a string or array");
            }
            goto _failed;
        }

        // handle the key
        int matchers = 0;
        if (!key) {
            // no key specified, use the cert name (SAN only, not CN) as matcher
            X509 *cert = SSL_CTX_get0_certificate(ctx->ctx);
            if (cert != NULL) {
                STACK_OF(GENERAL_NAME) *san_names =
                    X509_get_ext_d2i(cert, NID_subject_alt_name, NULL, NULL);
                if (san_names != NULL) {
                    for (int j = 0; j < sk_GENERAL_NAME_num(san_names); j++) {
                        GENERAL_NAME *name = sk_GENERAL_NAME_value(san_names, j);
                        if (name->type == GEN_DNS && name->d.ia5 != NULL) {
#if OPENSSL_VERSION_NUMBER >= 0x10100000L
                            const char *name_data = (const char *) ASN1_STRING_get0_data(name->d.ia5);
#else
                            const char *name_data = (const char *) ASN1_STRING_data(name->d.ia5);
#endif
                            matchers++;
                            swow_ssl_server_sni_data_add_cert(contexts,
                                name_data, ASN1_STRING_get_length(name->d.ia5), ctx);
                        }
                    }
                    GENERAL_NAMES_free(san_names);
                }
            }
        } else {
            // key specified, use the key as matcher
            matchers++;
            swow_ssl_server_sni_data_add_cert(contexts, ZSTR_VAL(key), ZSTR_LEN(key), ctx);
        }
        if (matchers == 0) {
            // no matchers found, throw error
            if (php_warning) {
                cat_update_last_error(CAT_EINVAL, "SNI_server_certs array requires string host name keys");
            } else {
                swow_throw_exception(swow_socket_exception_ce, CAT_EINVAL, "No dns name SAN found for cert in SNI_server_certs");
            }
            goto _failed;
        }
    } ZEND_HASH_FOREACH_END();

    if (0) {
_failed:
        return cat_false;
    }

    return cat_true;
}

static int swow_openssl_server_sni_callback(SSL *ssl_handle, int *al, void *arg)
{
    size_t i;
    const char *server_name;
    size_t server_name_len;
    swow_ssl_server_sni_data_t *contexts;
    zval *zcontext;
    cat_ssl_context_t *context;

    contexts = (swow_ssl_server_sni_data_t *)arg;
    if (contexts == NULL) {
        // no contexts, use the default context
        return SSL_TLSEXT_ERR_OK;
    }

    server_name = SSL_get_servername(ssl_handle, TLSEXT_NAMETYPE_host_name);
    if (!server_name) {
        return SSL_TLSEXT_ERR_NOACK;
    }
    server_name_len = strlen(server_name);

    // try full match first
    zcontext = zend_hash_str_find(&contexts->fullmatch, server_name, server_name_len);
    if (zcontext != NULL) {
        context = (cat_ssl_context_t *)Z_PTR_P(zcontext);
        return SSL_set_SSL_CTX(ssl_handle, context->ctx) ? SSL_TLSEXT_ERR_OK : SSL_TLSEXT_ERR_NOACK;
    }

    // try wildcard match
    // remove first domain part some.example.com -> example.com
    for (i = 0; i < server_name_len; i++) {
        if (server_name[i] == '.') {
            break;
        }
    }
    if (i < server_name_len) {
        server_name = server_name + i + 1;
        server_name_len = server_name_len - i - 1;
    } else {
        // bad domain, nothing can match
        return SSL_TLSEXT_ERR_NOACK;
    }
    zcontext = zend_hash_str_find(&contexts->wildcard, server_name, server_name_len);
    if (zcontext != NULL) {
        context = (cat_ssl_context_t *)Z_PTR_P(zcontext);
        return SSL_set_SSL_CTX(ssl_handle, context->ctx) ? SSL_TLSEXT_ERR_OK : SSL_TLSEXT_ERR_NOACK;
    }

    return SSL_TLSEXT_ERR_NOACK;
}

cat_bool_t swow_ssl_before_handshake_callback(cat_ssl_t* ssl, void * data) {
    SSL_CTX *ctx = SSL_get_SSL_CTX(ssl->connection);
    swow_ssl_server_sni_data_t *contexts = (swow_ssl_server_sni_data_t *) data;
    X509_STORE *verify_store = NULL;
#ifdef SSL_get0_verify_cert_store
    SSL_get0_verify_cert_store(ssl->connection, &verify_store);
#endif
    if (verify_store == NULL) {
        verify_store = SSL_CTX_get_cert_store(ctx);
    }

    // SNI contexts belong to this handshake; switching contexts replaces certificate data and its verification store.
    // Retain the original store so certificate selection preserves the trust source for client authentication.
    if (contexts != NULL) {
        ZEND_HASH_FOREACH_PTR(&contexts->contexts, cat_ssl_context_t *context) {
            if (!SSL_CTX_set1_verify_cert_store(context->ctx, verify_store)) {
                cat_update_last_error(CAT_ESSL, "Failed retaining certificate verification store for SNI");
                return cat_false;
            }
        } ZEND_HASH_FOREACH_END();
    }

    SSL_CTX_set_tlsext_servername_callback(ctx, swow_openssl_server_sni_callback);
    SSL_CTX_set_tlsext_servername_arg(ctx, data);
    return cat_true;
}

# endif // OPENSSL_NO_TLSEXT

// from ext/openssl/php_openssl.h @ 6aca6e30bb4ecf062d3d863de254b8b1d0914a8f
typedef struct _php_openssl_certificate_object {
    X509 *x509;
    zend_object std;
} php_openssl_certificate_object;

static zend_class_entry *swow_php_openssl_certificate_ce = NULL;

#define php_openssl_certificate_from_obj(obj) ZEND_CONTAINER_OF(obj, php_openssl_certificate_object, std)

#define Z_OPENSSL_CERTIFICATE_P(zv) php_openssl_certificate_from_obj(Z_OBJ_P(zv))


static zend_string *swow_ssl_peer_verification_error(cat_ssl_t *ssl)
{
    X509 *peer = ssl->failed_peer_certificate;
    long error = SSL_get_verify_result(ssl->connection);

    if (peer == NULL) {
        return NULL;
    }
    /* Describe OpenSSL's rejection without repeating or relaxing its verification policy. */
    if (error == X509_V_ERR_HOSTNAME_MISMATCH && ssl->expected_peer_name != NULL) {
        GENERAL_NAMES *names = X509_get_ext_d2i(peer, NID_subject_alt_name, NULL, NULL);
        bool has_service_id = false;
        for (int i = 0; names != NULL && i < sk_GENERAL_NAME_num(names); i++) {
            GENERAL_NAME *name = sk_GENERAL_NAME_value(names, i);
            if (name->type == GEN_DNS || name->type == GEN_URI) {
                has_service_id = true;
            } else if (name->type == GEN_OTHERNAME) {
                char oid[32];
                if (OBJ_obj2txt(oid, sizeof(oid), name->d.otherName->type_id, 1) > 0 &&
                    strcmp(oid, "1.3.6.1.5.5.7.8.7") == 0) {
                    has_service_id = true;
                }
            }
        }
        GENERAL_NAMES_free(names);
        if (has_service_id) {
            return strpprintf(0, "Peer certificate subjectAltName did not match expected name `%s'", ssl->expected_peer_name);
        }
        const X509_NAME *subject = X509_get_subject_name(peer);
        /* OpenSSL 1.1 declares the lookup with a non-const name; it never modifies it */
        int cn_index = X509_NAME_get_index_by_NID((X509_NAME *) subject, NID_commonName, -1);
        if (cn_index < 0) {
            return ZSTR_INIT_LITERAL("Unable to locate peer certificate CN", 0);
        }
        const ASN1_STRING *cn = X509_NAME_ENTRY_get_data(X509_NAME_get_entry(subject, cn_index));
        const unsigned char *cn_data = ASN1_STRING_get0_data(cn);
        size_t cn_length = ASN1_STRING_get_length(cn);
        /* ASN1_STRING_get0_data() does not terminate the value, so look for an
         * embedded NUL inside the recorded length instead of calling strlen() */
        zend_string *message;
        if (cn_length > 0 && memchr(cn_data, '\0', cn_length) != NULL) {
            message = strpprintf(0, "Peer certificate CN=`%.*s' is malformed", (int) cn_length, (const char *) cn_data);
        } else {
            message = strpprintf(0, "Peer certificate CN=`%.*s' did not match expected CN=`%s'",
                (int) cn_length, (const char *) cn_data, ssl->expected_peer_name);
        }
        return message;
    }
    if (error == X509_V_ERR_UNSPECIFIED && ssl->peer_fingerprints != NULL) {
        unsigned char digest[EVP_MAX_MD_SIZE];
        for (int i = 0; ssl->peer_fingerprints[i].algorithm != NULL; i++) {
            const EVP_MD *md = EVP_get_digestbyname(ssl->peer_fingerprints[i].algorithm);
            unsigned int length = sizeof(digest);
            if (md != NULL && X509_digest(peer, md, digest, &length) &&
                CRYPTO_memcmp(digest, ssl->peer_fingerprints[i].fingerprint, length) != 0) {
                return ZSTR_INIT_LITERAL("peer_fingerprint match failure", 0);
            }
        }
    }
    if (ERR_GET_REASON(ssl->handshake_error) == SSL_R_CERTIFICATE_VERIFY_FAILED) {
        char message[256];
        ERR_error_string_n(ssl->handshake_error, message, sizeof(message));
        return strpprintf(0, "SSL operation failed with code %d. OpenSSL Error messages:\n%s", SSL_ERROR_SSL, message);
    }
    return NULL;
}

void swow_ssl_after_handshake_callback(cat_ssl_t* ssl, cat_bool_t success, void * data) {
    swow_ssl_handshake_data_t *handshake_data = (swow_ssl_handshake_data_t *) data;
    php_stream *stream = handshake_data->stream;
    X509 *peer_cert = NULL;
    zval zcert;
    zval *val;
    php_openssl_certificate_object *cert_object;

    // we need to get the peer cert, regardless of success or not
    if (!success) {
        handshake_data->verification_error = swow_ssl_peer_verification_error(ssl);
    }

    if (swow_php_openssl_certificate_ce == NULL) {
        // we cannot initialize openssl certificate object, cannot capture peer certificate
        // TODO: throw exception ?
        php_error_docref(NULL, E_WARNING, "PHP openssl extension is not loaded or version mismatch with Swow, cannot capture peer certificate");
        return;
    }

    if (
        NULL != PHP_STREAM_CONTEXT(stream) &&
        NULL != (val = php_stream_context_get_option(PHP_STREAM_CONTEXT(stream),
            "ssl", "capture_peer_cert")) &&
        zend_is_true(val)
    ) {
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
        peer_cert = SSL_get1_peer_certificate(ssl->connection);
#else
        peer_cert = SSL_get_peer_certificate(ssl->connection);
#endif
        if (peer_cert == NULL && ssl->failed_peer_certificate != NULL) {
            // Verification failure can discard OpenSSL's peer; capture preserves diagnostics, not trust.
            peer_cert = X509_dup(ssl->failed_peer_certificate);
        }
        if (peer_cert != NULL) {
            object_init_ex(&zcert, swow_php_openssl_certificate_ce);
            cert_object = Z_OPENSSL_CERTIFICATE_P(&zcert);
            cert_object->x509 = peer_cert;

            php_stream_context_set_option(PHP_STREAM_CONTEXT(stream), "ssl", "peer_certificate", &zcert);
            zval_ptr_dtor(&zcert);
        }
    }
    
    if (
        NULL != PHP_STREAM_CONTEXT(stream) &&
        NULL != (val = php_stream_context_get_option(PHP_STREAM_CONTEXT(stream),
    "ssl", "capture_peer_cert_chain")) &&
        zend_is_true(val)
    ) {
        zval arr;
        STACK_OF(X509) *chain;

        chain = SSL_get_peer_cert_chain(ssl->connection);

        if (chain && sk_X509_num(chain) > 0) {
            int i;
            array_init(&arr);

            for (i = 0; i < sk_X509_num(chain); i++) {
                X509 *mycert = X509_dup(sk_X509_value(chain, i));

                object_init_ex(&zcert, swow_php_openssl_certificate_ce);
                cert_object = Z_OPENSSL_CERTIFICATE_P(&zcert);
                cert_object->x509 = mycert;
                add_next_index_zval(&arr, &zcert);
            }

        } else {
            ZVAL_NULL(&arr);
        }

        php_stream_context_set_option(PHP_STREAM_CONTEXT(stream), "ssl", "peer_certificate_chain", &arr);
        zval_ptr_dtor(&arr);
    }
}

zend_result swow_ssl_module_init(INIT_FUNC_ARGS)
{
    if (!cat_ssl_module_init()) {
        return FAILURE;
    }

    // get php_openssl_certificate_ce from php
    swow_php_openssl_certificate_ce = (zend_class_entry *) zend_hash_str_find_ptr(
        CG(class_table), ZEND_STRL("opensslcertificate")
    );
    if (swow_php_openssl_certificate_ce == NULL) {
        return SUCCESS;
    }

    // check if the offset matches our version
#if PHP_VERSION_ID < 80300
    if (
        swow_php_openssl_certificate_ce->properties_info_table == NULL ||
        swow_php_openssl_certificate_ce->properties_info_table[0]->offset != offsetof(php_openssl_certificate_object, std)
    )
#else
    if (
        swow_php_openssl_certificate_ce->default_object_handlers == NULL ||
        swow_php_openssl_certificate_ce->default_object_handlers->offset != offsetof(php_openssl_certificate_object, std)
    )
#endif
    {
        return SUCCESS;
    }

    return SUCCESS;
}

#endif
