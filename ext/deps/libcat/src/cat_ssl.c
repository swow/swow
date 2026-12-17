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

#include "cat_ssl.h"

#ifdef CAT_SSL
#include "cat_coroutine.h"

#if OPENSSL_VERSION_NUMBER < 0x40100000L
/* ASN1_STRING_get_length() arrived in OpenSSL 4.1 as the size_t replacement for
 * the then deprecated int-returning ASN1_STRING_length() */
#define ASN1_STRING_get_length(string) ((size_t) ASN1_STRING_length(string))
#endif
/*
This diagram shows how the read and write memory BIO's (rbio & wbio) are
associated with the socket read and write respectively.  On the inbound flow
(data into the program) bytes are read from the socket and copied into the rbio
via BIO_write.  This represents the the transfer of encrypted data into the SSL
object. The unencrypted data is then obtained through calling SSL_read.  The
reverse happens on the outbound flow to convey unencrypted user data into a
socket write of encrypted data.
  +------+                                    +-----+
  |......|--> read(fd) --> BIO_write(nbio) -->|.....|--> SSL_read(ssl)  --> IN
  |......|                                    |.....|
  |.sock.|                                    |.SSL.|
  |......|                                    |.....|
  |......|<-- write(fd) <-- BIO_read(nbio) <--|.....|<-- SSL_write(ssl) <-- OUT
  +------+                                    +-----+
          |                                  |       |                     |
          |<-------------------------------->|       |<------------------->|
          |         encrypted bytes          |       |  unencrypted bytes  |
*/

static int cat_ssl_get_error(const cat_ssl_t *ssl, int ret_code);
static void cat_ssl_clear_error(void);
static void cat_ssl_info_callback(const cat_ssl_connection_t *connection, int where, int ret);
#ifdef CAT_ENABLE_DEBUG_LOG
static void cat_ssl_handshake_log(cat_ssl_t *ssl);
#else
#define cat_ssl_handshake_log(ssl)
#endif

static int cat_ssl_index;
static int cat_ssl_context_index;

static cat_always_inline cat_ssl_t *cat_ssl_get_from_connection(const cat_ssl_connection_t *connection)
{
    return (cat_ssl_t *) SSL_get_ex_data(connection, cat_ssl_index);
}

#ifdef CAT_DEBUG
static cat_always_inline cat_ssl_context_t *cat_ssl_context_get_from_ctx(const cat_ssl_ctx_t *ctx)
{
    return (cat_ssl_context_t *) SSL_CTX_get_ex_data(ctx, cat_ssl_context_index);
}
#endif

CAT_API cat_bool_t cat_ssl_module_init(void)
{
#ifdef CAT_DEBUG
    // change one/both of the first two digits, which can break compatibility with previous versions
    if (cat_ssl_version_major() != CAT_SSL_VERSION_MAJOR ||
        cat_ssl_version_minor() != CAT_SSL_VERSION_MINOR) {
        CAT_MODULE_ERROR(SSL, "OpenSSL version mismatch, built with \"%s\", but running with \"%s\"",
            OPENSSL_VERSION_TEXT, cat_ssl_version());
    }
#endif

    /* SSL library initialisation */
#if CAT_SSL_VERSION_NUMBER >= 0x10100003L
    if (OPENSSL_init_ssl(OPENSSL_INIT_LOAD_CONFIG | OPENSSL_INIT_SSL_DEFAULT | OPENSSL_INIT_ADD_ALL_CIPHERS, NULL) == 0) {
        ERR_print_errors_fp(CAT_LOG_G(error_output));
        CAT_MODULE_ERROR(SSL, "OPENSSL_init_ssl() failed");
    }
#else
    OPENSSL_config(NULL);
    SSL_library_init();
    SSL_load_error_strings();
    OpenSSL_add_all_algorithms();
#endif
    /* initialisation may leave errors in the error queue while returning success */
    ERR_clear_error();

#ifndef SSL_OP_NO_COMPRESSION
    do {
        /* Disable gzip compression in OpenSSL prior to 1.0.0 version, this saves about 522K per connection */
        int n;
        STACK_OF(SSL_COMP)  *ssl_comp_methods;
        ssl_comp_methods = SSL_COMP_get_compression_methods();
        n = sk_SSL_COMP_num(ssl_comp_methods);
        while (n--) {
            (void) sk_SSL_COMP_pop(ssl_comp_methods);
        }
    } while (0);
#endif

    cat_ssl_index = SSL_get_ex_new_index(0, NULL, NULL, NULL, NULL);
    if (cat_ssl_index == -1) {
        ERR_print_errors_fp(CAT_LOG_G(error_output));
        CAT_MODULE_ERROR(SSL, "SSL_get_ex_new_index() failed");
    }
    cat_ssl_context_index = SSL_CTX_get_ex_new_index(0, NULL, NULL, NULL, NULL);
    if (cat_ssl_context_index == -1) {
        ERR_print_errors_fp(CAT_LOG_G(error_output));
        CAT_MODULE_ERROR(SSL, "SSL_CTX_get_ex_new_index() failed");
    }

    return cat_true;
}

CAT_API cat_ssl_context_t *cat_ssl_context_create(cat_ssl_method_t method, cat_ssl_protocols_t protocols)
{
    cat_ssl_context_t *context;
    cat_ssl_ctx_t *ctx;
    unsigned long options = 0;

    /* new SSL CTX */
    ctx = SSL_CTX_new(method == CAT_SSL_METHOD_TLS ? SSLv23_method() : DTLS_method());
    if (unlikely(ctx == NULL)) {
        cat_ssl_update_last_error(CAT_ESSL, "SSL_CTX_new() failed");
        goto _new_failed;
    }

    /* malloc for SSL context */
    context = (cat_ssl_context_t *) cat_malloc(sizeof(*context));
#if CAT_ALLOC_HANDLE_ERRORS
    if (unlikely(context == NULL)) {
        cat_update_last_error_of_syscall("Malloc for SSL context failed");
        goto _malloc_failed;
    }
#endif
    CAT_REF_INIT(context);
    context->ctx = ctx;

#ifdef CAT_DEBUG
    /* link context to SSL_CTX */
    if (unlikely(SSL_CTX_set_ex_data(ctx, cat_ssl_context_index, context) == 0)) {
        cat_ssl_update_last_error(CAT_ESSL, "SSL_CTX_set_ex_data() failed");
        goto _set_ex_data_failed;
    }
    CAT_ASSERT(cat_ssl_context_get_from_ctx(ctx) == context);
#endif

    /* set protocols */
    cat_ssl_context_set_protocols(context, protocols);
    /* client side options */
#ifdef SSL_OP_MICROSOFT_SESS_ID_BUG
    options |= SSL_OP_MICROSOFT_SESS_ID_BUG;
#endif
#ifdef SSL_OP_NETSCAPE_CHALLENGE_BUG
    options |= SSL_OP_NETSCAPE_CHALLENGE_BUG;
#endif
    /* server side options */
#ifdef SSL_OP_SSLREF2_REUSE_CERT_TYPE_BUG
    options |= SSL_OP_SSLREF2_REUSE_CERT_TYPE_BUG;
#endif
#ifdef SSL_OP_MICROSOFT_BIG_SSLV3_BUFFER
    options |= SSL_OP_MICROSOFT_BIG_SSLV3_BUFFER;
#endif
#ifdef SSL_OP_MSIE_SSLV2_RSA_PADDING
    options |= SSL_OP_MSIE_SSLV2_RSA_PADDING;
#endif
#ifdef SSL_OP_SSLEAY_080_CLIENT_DH_BUG
    options |= SSL_OP_SSLEAY_080_CLIENT_DH_BUG;
#endif
#ifdef SSL_OP_TLS_D5_BUG
    options |= SSL_OP_TLS_D5_BUG;
#endif
#ifdef SSL_OP_TLS_BLOCK_PADDING_BUG
    options |= SSL_OP_TLS_BLOCK_PADDING_BUG;
#endif
#ifdef SSL_OP_DONT_INSERT_EMPTY_FRAGMENTS
    options |= SSL_OP_DONT_INSERT_EMPTY_FRAGMENTS;
#endif
#ifdef SSL_OP_NO_COMPRESSION
    options |= SSL_OP_NO_COMPRESSION;
#endif
#ifdef SSL_OP_NO_ANTI_REPLAY
    options |= SSL_OP_NO_ANTI_REPLAY;
#endif
#ifdef SSL_OP_NO_CLIENT_RENEGOTIATION
    options |= SSL_OP_NO_CLIENT_RENEGOTIATION;
#endif
    SSL_CTX_set_options(ctx, options);
    /* set min/max proto version */
#ifdef SSL_CTX_set_min_proto_version
    SSL_CTX_set_min_proto_version(ctx, 0);
#endif
#ifdef SSL_CTX_set_max_proto_version
#ifndef TLS1_3_VERSION
    SSL_CTX_set_max_proto_version(ctx, TLS1_2_VERSION);
#else
    SSL_CTX_set_max_proto_version(ctx, TLS1_3_VERSION);
#endif
#endif
    /* set mode */
#ifdef SSL_MODE_RELEASE_BUFFERS
    SSL_CTX_set_mode(ctx, SSL_MODE_RELEASE_BUFFERS);
#endif
#ifdef SSL_MODE_NO_AUTO_CHAIN
    SSL_CTX_set_mode(ctx, SSL_MODE_NO_AUTO_CHAIN);
#endif
    /* set info_callback */
    SSL_CTX_set_info_callback(ctx, cat_ssl_info_callback);

    /* init extra info */
    cat_string_init(&context->passphrase);
    cat_string_init(&context->alpn);

    return context;

#ifdef CAT_DEBUG
    _set_ex_data_failed:
#endif
    cat_free(context);
#if CAT_ALLOC_HANDLE_ERRORS
    _malloc_failed:
#endif
    SSL_CTX_free(ctx);
    _new_failed:
    return NULL;
}

static cat_always_inline void cat_ssl_context_close_data(cat_ssl_context_t *context)
{
    if (CAT_REF_DEL(context) != 0) {
        return;
    }
    cat_string_close(&context->alpn);
    cat_string_close(&context->passphrase);
    cat_free(context);
}

CAT_API void cat_ssl_context_close(cat_ssl_context_t *context)
{
    SSL_CTX_free(context->ctx);
    cat_ssl_context_close_data(context);
}

CAT_API void cat_ssl_context_set_protocols(cat_ssl_context_t *context, cat_ssl_protocols_t protocols)
{
    cat_ssl_ctx_t *ctx = context->ctx;
    unsigned long options = 0;

#ifdef SSL_OP_NO_SSL_MASK
    SSL_CTX_clear_options(ctx, SSL_OP_NO_SSL_MASK);
#else
    SSL_CTX_clear_options(ctx,
        SSL_OP_NO_SSLv2 |
        SSL_OP_NO_SSLv3 |
        SSL_OP_NO_TLSv1 |
#ifdef SSL_OP_NO_TLSv1_1
        SSL_OP_NO_TLSv1_1|
#endif
#ifdef SSL_OP_NO_TLSv1_2
        SSL_OP_NO_TLSv1_2|
#endif
#ifdef SSL_OP_NO_TLSv1_3
        SSL_OP_NO_TLSv1_3|
#endif
        0
    );
#endif
    if (!(protocols & CAT_SSL_PROTOCOL_SSLv2)) {
        options |= SSL_OP_NO_SSLv2;
    }
    if (!(protocols & CAT_SSL_PROTOCOL_SSLv3)) {
        options |= SSL_OP_NO_SSLv3;
    }
    if (!(protocols & CAT_SSL_PROTOCOL_TLSv1)) {
        options |= SSL_OP_NO_TLSv1;
    }
#ifdef SSL_OP_NO_TLSv1_1
    if (!(protocols & CAT_SSL_PROTOCOL_TLSv1_1)) {
        options |= SSL_OP_NO_TLSv1_1;
    }
#endif
#ifdef SSL_OP_NO_TLSv1_2
    if (!(protocols & CAT_SSL_PROTOCOL_TLSv1_2)) {
        options |= SSL_OP_NO_TLSv1_2;
    }
#endif
#ifdef SSL_OP_NO_TLSv1_3
    if (!(protocols & CAT_SSL_PROTOCOL_TLSv1_3)) {
        options |= SSL_OP_NO_TLSv1_3;
    }
#endif
    SSL_CTX_set_options(ctx, options);
}

CAT_API cat_bool_t cat_ssl_context_set_client_ca_list(cat_ssl_context_t *context, const char *ca_file)
{
    /* Servers need to load and assign CA names from the cafile */
    CAT_LOG_DEBUG(SSL, "SSL_load_client_CA_file(%p, \"%s\")", context, ca_file);
    STACK_OF(X509_NAME) *cert_names = SSL_load_client_CA_file(ca_file);
    if (cert_names == NULL) {
        cat_ssl_update_last_error(CAT_ESSL, "SSL_load_client_CA_file(\"%s\") failed", ca_file);
        return cat_false;
    }
    CAT_LOG_DEBUG(SSL, "SSL_CTX_set_client_CA_list(%p)", context);
    SSL_CTX_set_client_CA_list(context->ctx, cert_names);
    return cat_true;
}

CAT_API cat_bool_t cat_ssl_context_set_default_verify_paths(cat_ssl_context_t *context)
{
    CAT_LOG_DEBUG(SSL, "SSL_CTX_set_default_verify_paths(%p)", context);
    if (SSL_CTX_set_default_verify_paths(context->ctx) != 1) {
        cat_ssl_update_last_error(CAT_EINVAL, "SSL_CTX_set_default_verify_paths() failed");
        return cat_false;
    }
    return cat_true;
}

CAT_API cat_bool_t cat_ssl_context_load_verify_locations(cat_ssl_context_t *context, const char *ca_file, const char *ca_path)
{
    CAT_LOG_DEBUG(SSL, "SSL_CTX_load_verify_locations(%p, ca_file: " CAT_LOG_STRING_OR_NULL_FMT ", ca_path: " CAT_LOG_STRING_OR_NULL_FMT ")",
        context, CAT_LOG_STRING_OR_NULL_PARAM(ca_file), CAT_LOG_STRING_OR_NULL_PARAM(ca_path));
    if (SSL_CTX_load_verify_locations(context->ctx, ca_file, ca_path) != 1) {
        cat_ssl_update_last_error(CAT_ESSL, "SSL_CTX_load_verify_locations() failed");
        return cat_false;
    }
    return cat_true;
}

static int cat_ssl_context_password_callback(char *buf, int length, int verify, void *data)
{
    (void) verify;
    cat_ssl_context_t *context = (cat_ssl_context_t *) data;

    if (length <= 1) {
        return 0;
    }
    if (context->passphrase.length < (size_t) length - 1) {
        memcpy(buf, context->passphrase.value, context->passphrase.length);
        return (int) context->passphrase.length;
    }

    return 0;
}

CAT_API cat_bool_t cat_ssl_context_set_passphrase(cat_ssl_context_t *context, const char *passphrase, size_t passphrase_length)
{
    cat_ssl_ctx_t *ctx = context->ctx;
    cat_string_t passphrase_storage;
    cat_bool_t ret;

    CAT_LOG_DEBUG(SSL, "SSL_set_default_passwd(%p, passphrase=%s)", context, passphrase != NULL ? "<REDEACTED>" : "(not set)");
    ret = cat_string_create(&passphrase_storage, passphrase, passphrase_length);
#if CAT_ALLOC_HANDLE_ERRORS
    if (unlikely(!ret)) {
        cat_update_last_error_of_syscall("Malloc for SSL passphrase failed");
        return cat_false;
    }
#endif
    cat_string_move_uncleaned(&passphrase_storage, &context->passphrase);
    SSL_CTX_set_default_passwd_cb_userdata(ctx, context);
    SSL_CTX_set_default_passwd_cb(ctx, cat_ssl_context_password_callback);

    return ret;
}

#ifdef CAT_SSL_HAVE_SECURITY_LEVEL
CAT_API void cat_ssl_context_set_security_level(cat_ssl_context_t *context, int level)
{
    CAT_LOG_DEBUG(SSL, "SSL_CTX_set_security_level(%p, %d)", context, level);
    if (level < 0 || level > 5) {
        level = 5;
    }
    SSL_CTX_set_security_level(context->ctx, level);
}
#endif

#ifdef CAT_SSL_HAVE_TLS_ALPN
/**
 * Parses a comma-separated list of strings into a string suitable for SSL_CTX_set_next_protos_advertised
 *   outlen: (output) set to the length of the resulting buffer on success.
 *   err: (maybe NULL) on failure, an error message line is written to this BIO.
 *   in: a NULL terminated string like "abc,def,ghi"
 *
 *   returns: an cat_malloc() buffer or NULL on failure.
 */
static cat_bool_t cat_ssl_alpn_protos_parse(cat_string_t *alpn, const char *alpn_protocols)
{
    size_t len;
    size_t i, start = 0;
    cat_bool_t ret;

    len = strlen(alpn_protocols);
    if (len >= 65535) {
        cat_update_last_error(CAT_EINVAL, "SSL alpn protocols too long");
        return cat_false;
    }
    ret = cat_string_alloc(alpn, len);
#if CAT_ALLOC_HANDLE_ERRORS
    if (unlikely(!ret)) {
        cat_update_last_error_of_syscall("Malloc for SSL alpn failed");
        return cat_false;
    }
#endif
    for (i = 0; i <= len; i++) {
        if (i == len || alpn_protocols[i] == ',') {
            if (i == start) {
                cat_update_last_error(CAT_EINVAL, "TLS ALPN protocol names must not be empty");
                cat_string_close(alpn);
                return cat_false;
            }
            if (i - start > 255) {
                cat_update_last_error(CAT_EINVAL, "TLS ALPN protocol names must not exceed 255 bytes");
                cat_string_close(alpn);
                return cat_false;
            }
            ((unsigned char *) alpn->value)[start] = (unsigned char) (i - start);
            start = i + 1;
        } else {
            alpn->value[i + 1] = alpn_protocols[i];
        }
    }
    alpn->length = len + 1;

    return ret;
}

static int cat_ssl_server_alpn_callback(
    cat_ssl_connection_t *connection,
    const unsigned char **out, unsigned char *outlen,
    const unsigned char *in, unsigned int inlen, void *arg
)
{
    (void) connection;
    cat_string_t *alpn = (cat_string_t *) arg;

    if (SSL_select_next_proto(
        (unsigned char **) out, outlen,
        (unsigned char *) alpn->value, (unsigned int) alpn->length,
        in, inlen) != OPENSSL_NPN_NEGOTIATED
    ) {
        return SSL_TLSEXT_ERR_NOACK;
    }

    return SSL_TLSEXT_ERR_OK;
}

CAT_API cat_bool_t cas_ssl_context_set_alpn_protocols(cat_ssl_context_t *context, cat_bool_t is_client, const char *alpn_protocols)
{
    CAT_LOG_DEBUG(SSL, "SSL_CTX_set_alpn_protos(%p, \"%s\")", context, alpn_protocols);
    cat_string_t alpn;
    if (!cat_ssl_alpn_protos_parse(&alpn, alpn_protocols)) {
        return cat_false;
    }
    if (is_client) {
        /* Unlike most OpenSSL setters, this API returns zero on success. */
        if (SSL_CTX_set_alpn_protos(context->ctx, (unsigned char *) alpn.value, (unsigned int) alpn.length) != 0) {
            cat_ssl_update_last_error(CAT_ESSL, "SSL_CTX_set_alpn_protos() failed");
            cat_string_close(&alpn);
            return cat_false;
        }
    } else {
        SSL_CTX_set_alpn_select_cb(context->ctx, cat_ssl_server_alpn_callback, &context->alpn);
    }
    cat_string_move_uncleaned(&alpn, &context->alpn);
    return cat_true;
}
#endif

CAT_API cat_bool_t cat_ssl_context_set_certificate(cat_ssl_context_t *context, const char *certificate, const char *certificate_key)
{
    cat_ssl_ctx_t *ctx = context->ctx;

    /* a certificate to use for authentication */
    CAT_LOG_DEBUG(SSL, "SSL_CTX_use_certificate_chain_file(%p, \"%s\")", context, certificate);
    if (SSL_CTX_use_certificate_chain_file(ctx, certificate) != 1) {
        cat_ssl_update_last_error(CAT_ESSL,  "SSL_CTX_use_certificate_chain_file(\"%s\") failed, "
            "check that your ca_file/ca_path settings include details of your certificate and its issuer", certificate);
        return cat_false;
    }
    if (certificate_key == NULL) {
        certificate_key = certificate;
    }
    CAT_LOG_DEBUG(SSL, "SSL_CTX_use_PrivateKey_file(%p, \"%s\")", context, certificate_key);
    if (SSL_CTX_use_PrivateKey_file(ctx, certificate_key, SSL_FILETYPE_PEM) != 1) {
        cat_ssl_update_last_error(CAT_ESSL, "SSL_CTX_use_PrivateKey_file(\"%s\") failed", certificate_key);
        return cat_false;
    }
    if (!SSL_CTX_check_private_key(ctx)) {
        cat_ssl_update_last_error(CAT_ESSL, "SSL private key does not match certificate");
        return cat_false;
    }
    return cat_true;
}

CAT_API void cat_ssl_context_set_verify_depth(cat_ssl_context_t *context, int depth)
{
    CAT_LOG_DEBUG(SSL, "SSL_CTX_set_verify_depth(%p, %d)", context, depth);
    SSL_CTX_set_verify_depth(context->ctx, depth);
}

/* The peer name and the fingerprints come from the caller's options, so they are
 * checked even when chain validation is off. Returns 0 and sets the store error
 * on a mismatch. */
static int cat_ssl_check_peer_identity(cat_ssl_t *ssl, X509 *cert, X509_STORE_CTX *ctx);

#ifdef CAT_OS_WIN
static int cat_ssl_win_cert_verify(X509_STORE_CTX *x509_store_ctx, cat_ssl_t *ssl) /* {{{ */
{
    PCCERT_CONTEXT cert_ctx = NULL;
    PCCERT_CHAIN_CONTEXT cert_chain_ctx = NULL;
#if CAT_SSL_VERSION_NUMBER < 0x10100000L
    X509 *cert = x509_store_ctx->cert;
#else
    X509 *cert = X509_STORE_CTX_get0_cert(x509_store_ctx);
#endif
    cat_ssl_connection_t *connection = X509_STORE_CTX_get_ex_data(x509_store_ctx, SSL_get_ex_data_X509_STORE_CTX_idx());
    cat_bool_t is_self_signed = 0;

    CAT_LOG_DEBUG(SSL, "SSL_cert_verify_callback(%p)", ssl);
    { /* First convert the x509 struct back to a DER encoded buffer and let Windows decode it into a form it can work with */
        unsigned char *der_buf = NULL;
        int der_len;

        der_len = i2d_X509(cert, &der_buf);
        if (der_len < 0) {
            unsigned long err_code = 0, e;
            char err_buf[512];

            while ((e = ERR_get_error()) != 0) {
                err_code = e;
            }

            cat_update_last_error(CAT_ECERT, "Error encoding X509 certificate: %d: %s", err_code, ERR_error_string(err_code, err_buf));
            X509_STORE_CTX_set_error(x509_store_ctx, X509_V_ERR_UNSPECIFIED);
            return cat_false;
        }

        cert_ctx = CertCreateCertificateContext(X509_ASN_ENCODING, der_buf, der_len);
        OPENSSL_free(der_buf);

        if (cert_ctx == NULL) {
            cat_update_last_error_of_syscall("Error creating certificate context");
            X509_STORE_CTX_set_error(x509_store_ctx, X509_V_ERR_UNSPECIFIED);
            return cat_false;
        }
    }

    { /* Next fetch the relevant cert chain from the store */
        CERT_ENHKEY_USAGE enhkey_usage = {0};
        CERT_USAGE_MATCH cert_usage = {0};
        CERT_CHAIN_PARA chain_params = {sizeof(CERT_CHAIN_PARA)};
        LPSTR usages[] = {szOID_PKIX_KP_SERVER_AUTH, szOID_SERVER_GATED_CRYPTO, szOID_SGC_NETSCAPE};
        DWORD chain_flags = 0;
        int allowed_depth;
        unsigned int i;

        enhkey_usage.cUsageIdentifier = 3;
        enhkey_usage.rgpszUsageIdentifier = usages;
        cert_usage.dwType = USAGE_MATCH_TYPE_OR;
        cert_usage.Usage = enhkey_usage;
        chain_params.RequestedUsage = cert_usage;
        chain_flags = CERT_CHAIN_CACHE_END_CERT | CERT_CHAIN_REVOCATION_CHECK_CHAIN_EXCLUDE_ROOT;

        if (!CertGetCertificateChain(NULL, cert_ctx, NULL, NULL, &chain_params, chain_flags, NULL, &cert_chain_ctx)) {
            cat_update_last_error_of_syscall("Error getting certificate chain");
            CertFreeCertificateContext(cert_ctx);
            X509_STORE_CTX_set_error(x509_store_ctx, X509_V_ERR_UNSPECIFIED);
            return cat_false;
        }

        /* check if the cert is self-signed */
        if (cert_chain_ctx->cChain > 0 && cert_chain_ctx->rgpChain[0]->cElement > 0
            && (cert_chain_ctx->rgpChain[0]->rgpElement[0]->TrustStatus.dwInfoStatus & CERT_TRUST_IS_SELF_SIGNED) != 0) {
            is_self_signed = 1;
        }

        /* check the depth */
        allowed_depth = SSL_get_verify_depth(connection);
        if (allowed_depth < 0) {
            allowed_depth = CAT_SSL_DEFAULT_STREAM_VERIFY_DEPTH;
        }
        CAT_LOG_DEBUG(SSL, "SSL allowed depth is %d", allowed_depth);
        for (i = 0; i < cert_chain_ctx->cChain; i++) {
            int depth = (int) cert_chain_ctx->rgpChain[i]->cElement;
            if (depth > allowed_depth) {
                CAT_LOG_DEBUG(SSL, "SSL cert depth is %d, exceeded allowed_depth, abort", depth);
                CertFreeCertificateChain(cert_chain_ctx);
                CertFreeCertificateContext(cert_ctx);
                X509_STORE_CTX_set_error(x509_store_ctx, X509_V_ERR_CERT_CHAIN_TOO_LONG);
                goto _cert_error;
            }
        }
    }

    { /* Then verify it against a policy */
        SSL_EXTRA_CERT_CHAIN_POLICY_PARA ssl_policy_params = {sizeof(SSL_EXTRA_CERT_CHAIN_POLICY_PARA)};
        CERT_CHAIN_POLICY_PARA chain_policy_params = {sizeof(CERT_CHAIN_POLICY_PARA)};
        CERT_CHAIN_POLICY_STATUS chain_policy_status = {sizeof(CERT_CHAIN_POLICY_STATUS)};
        BOOL verify_result;

        /* an accepting socket talks to a client, so the peer role is the other
         * side of the local one */
        ssl_policy_params.dwAuthType = (ssl->flags & CAT_SSL_FLAG_ACCEPT_STATE) ? AUTHTYPE_CLIENT : AUTHTYPE_SERVER;
        /* we validate the name ourselves using the peer_name
           ctx option, so no need to use a server name here */
        ssl_policy_params.pwszServerName = NULL;
        chain_policy_params.pvExtraPolicyPara = &ssl_policy_params;

        verify_result = CertVerifyCertificateChainPolicy(CERT_CHAIN_POLICY_SSL, cert_chain_ctx, &chain_policy_params, &chain_policy_status);

        CertFreeCertificateChain(cert_chain_ctx);
        CertFreeCertificateContext(cert_ctx);

        if (!verify_result) {
            cat_update_last_error_of_syscall("Error verifying certificate chain policy");
            X509_STORE_CTX_set_error(x509_store_ctx, X509_V_ERR_UNSPECIFIED);
            return cat_false;
        }

        if (chain_policy_status.dwError != 0) {
            /* The chain does not match the policy */
            if (is_self_signed && chain_policy_status.dwError == CERT_E_UNTRUSTEDROOT
                && ssl->allow_self_signed) {
                /* allow self-signed certs */
                CAT_LOG_DEBUG(SSL, "SSL connection use self-signed cert but we allowed");
                X509_STORE_CTX_set_error(x509_store_ctx, X509_V_ERR_DEPTH_ZERO_SELF_SIGNED_CERT);
            } else {
                X509_STORE_CTX_set_error(x509_store_ctx, X509_V_ERR_CERT_UNTRUSTED);
                goto _cert_error;
            }
        }
    }

    /* the chain is trusted here, the caller's name and fingerprints are not */
    if (!cat_ssl_check_peer_identity(ssl, cert, x509_store_ctx)) {
        goto _cert_error;
    }

    return cat_true;

_cert_error:
    {
        int err = X509_STORE_CTX_get_error(x509_store_ctx);
        cat_update_last_error(CAT_ECERT, "SSL verify callback failed: (%d, %s)",
            err, X509_verify_cert_error_string(err));
        return cat_false;
    }
}

static int cat_ssl_win_cert_verify_callback(X509_STORE_CTX *x509_store_ctx, void *data)
{
    cat_ssl_connection_t *connection;
    cat_ssl_t *ssl;
    int ret;

    (void) data;

    connection = X509_STORE_CTX_get_ex_data(x509_store_ctx, SSL_get_ex_data_X509_STORE_CTX_idx());
    ssl = cat_ssl_get_from_connection(connection);

    ret = cat_ssl_win_cert_verify(x509_store_ctx, ssl);

    if (!ret) {
        /* a rejected handshake must still expose the received leaf to the
         * diagnostic callbacks */
        if (ssl->failed_peer_certificate == NULL) {
            X509 *peer = X509_STORE_CTX_get0_cert(x509_store_ctx);
            if (peer != NULL) {
                ssl->failed_peer_certificate = X509_dup(peer);
            }
        }
    }

    return ret;
}

CAT_API void cat_ssl_context_configure_cert_verify_callback(cat_ssl_context_t *context)
{
    CAT_LOG_DEBUG(SSL, "SSL_CTX_set_cert_verify_callback(%p)", context);
    SSL_CTX_set_cert_verify_callback(context->ctx, cat_ssl_win_cert_verify_callback, NULL);
}
#endif

static inline cat_bool_t _cat_ssl_check_host(X509 *cert, const char *name, size_t name_length,
    cat_ssl_check_host_flags_t flags);

static int cat_ssl_check_peer_identity(cat_ssl_t *ssl, X509 *cert, X509_STORE_CTX *ctx)
{
    /* check peer name */
    if (ssl->expected_peer_name != NULL &&
        !_cat_ssl_check_host(cert, ssl->expected_peer_name, strlen(ssl->expected_peer_name),
            ssl->peer_name_check_flags)
    ) {
        CAT_LOG_DEBUG(SSL, "SSL cert name mismatch, abort");
        X509_STORE_CTX_set_error(ctx, X509_V_ERR_HOSTNAME_MISMATCH);
        return 0;
    }

    /* check peer fingerprints */
    if (ssl->peer_fingerprints != NULL) {
        unsigned int fingerprint_length;
        unsigned char fingerprint[EVP_MAX_MD_SIZE];
        const EVP_MD *md;

        for (int i = 0; ssl->peer_fingerprints[i].algorithm != NULL; i++) {
            md = EVP_get_digestbyname(ssl->peer_fingerprints[i].algorithm);
            if (md == NULL) {
                /* this should never happen */
                X509_STORE_CTX_set_error(ctx, X509_V_ERR_UNSPECIFIED);
                return 0;
            }
            fingerprint_length = sizeof(fingerprint);
            if (!X509_digest(cert, md, fingerprint, &fingerprint_length)) {
                X509_STORE_CTX_set_error(ctx, X509_V_ERR_UNSPECIFIED);
                return 0;
            }
            if (
                CRYPTO_memcmp(fingerprint, ssl->peer_fingerprints[i].fingerprint, fingerprint_length) != 0
            ) {
                X509_STORE_CTX_set_error(ctx, X509_V_ERR_UNSPECIFIED);
                return 0;
            }
        }
    }

    return 1;
}

static int cat_ssl_verify_callback(int preverify_ok, X509_STORE_CTX *ctx) /* {{{ */
{
    /* conjure the stream & context to use */
    cat_ssl_connection_t *connection = X509_STORE_CTX_get_ex_data(ctx, SSL_get_ex_data_X509_STORE_CTX_idx());
    cat_ssl_t *ssl = cat_ssl_get_from_connection(connection);
    int depth, allowed_depth;
    int err;
    /* Disabling chain validation must not disable peer name or fingerprint checks. */
    int ret = ssl->verify_peer ? preverify_ok : 1;
    X509 *cert;

    /* determine the status for the current cert */
    err = X509_STORE_CTX_get_error(ctx);
    depth = X509_STORE_CTX_get_error_depth(ctx);

    CAT_LOG_DEBUG(SSL, "SSL_cert_verify_callback(%p, preverify_ok: %d, err: \"%s\")", ssl, preverify_ok, X509_verify_cert_error_string(err));

    /* if allow_self_signed is set, make sure that verification succeeds */
    switch (err) {
        case X509_V_ERR_DEPTH_ZERO_SELF_SIGNED_CERT:
        case X509_V_ERR_SELF_SIGNED_CERT_IN_CHAIN:
        case X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT_LOCALLY:
        case X509_V_ERR_CERT_UNTRUSTED:
        case X509_V_ERR_UNABLE_TO_VERIFY_LEAF_SIGNATURE:
            if (ssl->allow_self_signed) {
                CAT_LOG_DEBUG(SSL, "SSL connection use self-signed cert but we allowed: %d", err);
                ret = 1;
            }
            break;
    }

    /* check the depth */
    if (ssl->verify_peer) {
        allowed_depth = SSL_get_verify_depth(connection);
        if (allowed_depth < 0) {
            allowed_depth = CAT_SSL_DEFAULT_STREAM_VERIFY_DEPTH;
        }
        if (depth > allowed_depth) {
            CAT_LOG_DEBUG(SSL, "SSL cert depth is %d, exceeded allowed_depth %d, abort", depth, allowed_depth);
            X509_STORE_CTX_set_error(ctx, X509_V_ERR_CERT_CHAIN_TOO_LONG);
            ret = 0;
            goto _out;
        }
    }

    /* get current verifying cert */
    cert = X509_STORE_CTX_get0_cert(ctx);
    if (cert == NULL) {
        /* this should never happen */
        CAT_LOG_DEBUG(SSL, "SSL cert is NULL, abort");
        X509_STORE_CTX_set_error(ctx, X509_V_ERR_UNSPECIFIED);
        ret = 0;
        goto _out;
    }

    if (!cat_ssl_check_peer_identity(ssl, cert, ctx)) {
        ret = 0;
        goto _out;
    }

_out:
    if (!ret) {
        /* A rejected handshake must still expose the received leaf to diagnostic callbacks. */
        if (ssl->failed_peer_certificate == NULL) {
            X509 *peer = X509_STORE_CTX_get0_cert(ctx);
            if (peer != NULL) {
                ssl->failed_peer_certificate = X509_dup(peer);
            }
        }
        err = X509_STORE_CTX_get_error(ctx);
        cat_update_last_error(CAT_ECERT, "SSL verify callback failed: (%d, %s)", err, X509_verify_cert_error_string(err));
    }
    return ret;
}

CAT_API void cat_ssl_context_enable_verify_peer(cat_ssl_context_t *context)
{
    CAT_LOG_DEBUG(SSL, "SSL_CTX_set_verify(%p, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT | SSL_VERIFY_CLIENT_ONCE, ssl_verify_callback)", context);
    SSL_CTX_set_verify(context->ctx, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT | SSL_VERIFY_CLIENT_ONCE, cat_ssl_verify_callback);
}

CAT_API void cat_ssl_context_disable_verify_peer(cat_ssl_context_t *context)
{
    CAT_LOG_DEBUG(SSL, "SSL_CTX_set_verify(%p, SSL_VERIFY_NONE, NULL)", context);
    SSL_CTX_set_verify(context->ctx, SSL_VERIFY_NONE, NULL);
}

CAT_API void cat_ssl_context_set_no_ticket(cat_ssl_context_t *context)
{
    CAT_LOG_DEBUG(SSL, "SSL_CTX_set_options(%p, SSL_OP_NO_TICKET)", context);
    SSL_CTX_set_options(context->ctx, SSL_OP_NO_TICKET);
}

CAT_API void cat_ssl_context_set_no_compression(cat_ssl_context_t *context)
{
    CAT_LOG_DEBUG(SSL, "SSL_CTX_set_options(%p, SSL_OP_NO_COMPRESSION)", context);
    SSL_CTX_set_options(context->ctx, SSL_OP_NO_COMPRESSION);
}

CAT_API cat_ssl_t *cat_ssl_create(cat_ssl_t *ssl, cat_ssl_context_t *context)
{
    cat_ssl_connection_t *connection;

    /* new connection */
    connection = SSL_new(context->ctx);
    if (unlikely(connection == NULL)) {
        cat_ssl_update_last_error(CAT_ESSL, "SSL_new() failed");
        goto _new_failed;
    }
    CAT_REF_ADD(context);

    /* malloc for SSL handle */
    if (ssl == NULL) {
        ssl = (cat_ssl_t *) cat_malloc(sizeof(*ssl));
#if CAT_ALLOC_HANDLE_ERRORS
        if (unlikely(ssl == NULL)) {
            cat_update_last_error_of_syscall("Malloc for SSL failed");
            goto _malloc_failed;
        }
#endif
        ssl->flags = CAT_SSL_FLAG_ALLOC;
    } else {
        ssl->flags = CAT_SSL_FLAG_NONE;
    }

    /* link ssl to connection */
    if (unlikely(SSL_set_ex_data(connection, cat_ssl_index, ssl) == 0)) {
        cat_ssl_update_last_error(CAT_ESSL, "SSL_set_ex_data() failed");
        goto _set_ex_data_failed;
    }

    /* new BIO */
    do {
        cat_ssl_bio_t *ibio;
        if (unlikely(!BIO_new_bio_pair(&ibio, 0, &ssl->nbio, 0))) {
            cat_ssl_update_last_error(CAT_ESSL, "BIO_new_bio_pair() failed");
            goto _new_bio_pair_failed;
        }
        SSL_set_bio(connection, ibio, ibio);
    } while (0);

    /* new buffers */
    if (unlikely(!cat_buffer_make_pair(&ssl->read_buffer, CAT_SSL_BUFFER_SIZE, &ssl->write_buffer, CAT_SSL_BUFFER_SIZE))) {
        cat_update_last_error_with_previous("SSL create buffer failed");
        goto _alloc_buffer_failed;
    }

    /* init ssl fields */
    ssl->connection = connection;
    ssl->context = context;
    ssl->verify_peer = cat_true;
    ssl->allow_self_signed = cat_false;
    ssl->expected_peer_name = NULL;
    ssl->peer_name_check_flags = CAT_SSL_CHECK_HOST_FLAG_NONE;
    ssl->failed_peer_certificate = NULL;
    ssl->handshake_error = 0;
    ssl->renegotiation_callback = NULL;
    ssl->renegotiation_callback_data = NULL;
    ssl->pending_renegotiations = 0;
    ssl->owned_data = NULL;
    ssl->owned_data_free = NULL;
    ssl->peer_fingerprints = NULL;

    return ssl;

    _alloc_buffer_failed:
    /* ibio will be free'd by SSL_free */
    BIO_free(ssl->nbio);
    _set_ex_data_failed:
    _new_bio_pair_failed:
    CAT_REF_DEL(context);
    /* When context can be passed as a parameter,
     * its reference count must be greater than or equal to 1. */
    CAT_ASSERT(CAT_REF_GET(context) >= 1);
    SSL_free(connection);
#if CAT_ALLOC_HANDLE_ERRORS
    _malloc_failed:
#endif
    if (ssl->flags & CAT_SSL_FLAG_ALLOC) {
        cat_free(ssl);
    }
    _new_failed:
    return NULL;
}

CAT_API void cat_ssl_close(cat_ssl_t *ssl)
{
    cat_buffer_close(&ssl->write_buffer);
    cat_buffer_close(&ssl->read_buffer);
    /* ibio will be free'd by SSL_free */
    BIO_free(ssl->nbio);
    cat_ssl_context_close_data(ssl->context);
    /* implicitly frees internal_bio */
    SSL_free(ssl->connection);
    if (ssl->owned_data_free != NULL) {
        ssl->owned_data_free(ssl->owned_data);
    }
    X509_free(ssl->failed_peer_certificate);
    /* free peer name */
    if (ssl->expected_peer_name != NULL) {
        cat_free((void *) ssl->expected_peer_name);
    }
    /* free peer fingerprints */
    if (ssl->peer_fingerprints != NULL) {
        cat_free((void *) ssl->peer_fingerprints);
    }
    /* free */
    if (ssl->flags & CAT_SSL_FLAG_ALLOC) {
        cat_free(ssl);
    } else {
        ssl->flags = CAT_SSL_FLAG_NONE;
    }
}

CAT_API void cat_ssl_set_accept_state(cat_ssl_t *ssl)
{
    cat_ssl_connection_t *connection = ssl->connection;

    if (unlikely(ssl->flags & CAT_SSL_FLAGS_STATE)) {
        if (ssl->flags & CAT_SSL_FLAG_CONNECT_STATE) {
            ssl->flags ^= CAT_SSL_FLAG_CONNECT_STATE;
        } else /* if (ssl->flags & CAT_SSL_FLAG_ACCEPT_STATE) */ {
            return;
        }
    }

    CAT_LOG_DEBUG(SSL, "SSL_set_accept_state(%p)", ssl);
    SSL_set_accept_state(connection); /* sets ssl to work in server mode. */
#ifdef SSL_OP_NO_RENEGOTIATION
    CAT_LOG_DEBUG(SSL, "SSL_set_options(%p, SSL_OP_NO_RENEGOTIATION)", ssl);
    SSL_set_options(connection, SSL_OP_NO_RENEGOTIATION);
#endif
    ssl->flags |= CAT_SSL_FLAG_ACCEPT_STATE;
}

CAT_API void cat_ssl_set_connect_state(cat_ssl_t *ssl)
{
    cat_ssl_connection_t *connection = ssl->connection;

    if (unlikely(ssl->flags & CAT_SSL_FLAGS_STATE)) {
        if (ssl->flags & CAT_SSL_FLAG_ACCEPT_STATE) {
#ifdef SSL_OP_NO_RENEGOTIATION
            SSL_clear_options(connection, SSL_OP_NO_RENEGOTIATION);
#endif
            ssl->flags ^= CAT_SSL_FLAG_ACCEPT_STATE;
        } else /* if (ssl->flags & CAT_SSL_FLAG_CONNECT_STATE) */ {
            return;
        }
    }

    CAT_LOG_DEBUG(SSL, "SSL_set_connect_state(%p)", ssl);
    SSL_set_connect_state(connection); /* sets ssl to work in client mode. */
    ssl->flags |= CAT_SSL_FLAG_CONNECT_STATE;
}

CAT_API void cat_ssl_configure_renegotiation(cat_ssl_t *ssl, cat_bool_t enable,
    cat_ssl_renegotiation_callback_t callback, void *data)
{
    ssl->renegotiation_callback = callback;
    ssl->renegotiation_callback_data = data;
    if (enable) {
        ssl->flags |= CAT_SSL_FLAG_ALLOW_RENEGOTIATION;
        /* Keep partially received records out of OpenSSL's read-ahead buffer;
         * readiness must become false again when more transport bytes are needed. */
        SSL_set_read_ahead(ssl->connection, 0);
#ifdef SSL_OP_NO_RENEGOTIATION
        SSL_clear_options(ssl->connection, SSL_OP_NO_RENEGOTIATION);
#endif
#ifdef SSL_OP_NO_CLIENT_RENEGOTIATION
        SSL_clear_options(ssl->connection, SSL_OP_NO_CLIENT_RENEGOTIATION);
#endif
#ifdef SSL_OP_ALLOW_CLIENT_RENEGOTIATION
        SSL_set_options(ssl->connection, SSL_OP_ALLOW_CLIENT_RENEGOTIATION);
#endif
        /* A new client certificate must pass the same verification callback. */
        SSL_set_verify(ssl->connection, SSL_get_verify_mode(ssl->connection) & ~SSL_VERIFY_CLIENT_ONCE,
            SSL_get_verify_callback(ssl->connection));
    } else {
        ssl->flags &= ~CAT_SSL_FLAG_ALLOW_RENEGOTIATION;
#ifdef SSL_OP_NO_RENEGOTIATION
        SSL_set_options(ssl->connection, SSL_OP_NO_RENEGOTIATION);
#endif
#ifdef SSL_OP_ALLOW_CLIENT_RENEGOTIATION
        SSL_clear_options(ssl->connection, SSL_OP_ALLOW_CLIENT_RENEGOTIATION);
#endif
    }
}

CAT_API cat_bool_t cat_ssl_pause_renegotiation(cat_ssl_t *ssl)
{
    if (!(ssl->flags & CAT_SSL_FLAG_RENEGOTIATION_CALLBACK)) {
        cat_update_last_error(CAT_EINVAL, "TLS renegotiation can only be paused by its notification callback");
        return cat_false;
    }
    ssl->flags |= CAT_SSL_FLAG_RENEGOTIATION_PAUSED;
    return cat_true;
}

CAT_API cat_bool_t cat_ssl_set_owned_data(cat_ssl_t *ssl, void *data, cat_ssl_owned_data_free_t free_function)
{
    if (ssl->owned_data != NULL || ssl->owned_data_free != NULL) {
        cat_update_last_error(CAT_EALREADY, "TLS connection metadata already has an owner");
        return cat_false;
    }
    if (free_function == NULL) {
        cat_update_last_error(CAT_EINVAL, "TLS connection metadata requires a cleanup function");
        return cat_false;
    }
    ssl->owned_data = data;
    ssl->owned_data_free = free_function;
    return cat_true;
}

static void cat_ssl_discard_encrypted_bytes(cat_ssl_t *ssl)
{
    char discard[1024];
    while (BIO_ctrl_pending(ssl->nbio) != 0) {
        if (BIO_read(ssl->nbio, discard, sizeof(discard)) <= 0) {
            break;
        }
    }
}

CAT_API cat_bool_t cat_ssl_resume_renegotiation(cat_ssl_t *ssl, cat_bool_t allow)
{
    if (!(ssl->flags & CAT_SSL_FLAG_RENEGOTIATION_PAUSED)) {
        cat_update_last_error(CAT_EINVAL, "TLS renegotiation is not paused");
        return cat_false;
    }
    ssl->flags &= ~CAT_SSL_FLAG_RENEGOTIATION_PAUSED;
    if (!allow) {
        cat_ssl_discard_encrypted_bytes(ssl);
        cat_ssl_set_shutdown(ssl, CAT_SSL_SENT_SHUTDOWN | CAT_SSL_RECEIVED_SHUTDOWN);
    }
    return cat_true;
}

static cat_bool_t cat_ssl_notify_renegotiation(cat_ssl_t *ssl)
{
    /* User callbacks may yield. Never invoke them with OpenSSL on the stack. */
    while (ssl->pending_renegotiations != 0) {
        ssl->pending_renegotiations--;
        if (ssl->renegotiation_callback != NULL) {
            cat_bool_t switch_denied = cat_coroutine_switch_denied();
            cat_coroutine_switch_deny();
            ssl->flags |= CAT_SSL_FLAG_RENEGOTIATION_CALLBACK;
            cat_bool_t ret = ssl->renegotiation_callback(ssl, ssl->renegotiation_callback_data);
            ssl->flags &= ~CAT_SSL_FLAG_RENEGOTIATION_CALLBACK;
            if (!switch_denied) {
                cat_coroutine_switch_allow();
            }
            if (!ret) {
                ssl->flags &= ~CAT_SSL_FLAG_RENEGOTIATION_PAUSED;
                cat_ssl_discard_encrypted_bytes(ssl);
                cat_ssl_set_shutdown(ssl, CAT_SSL_SENT_SHUTDOWN | CAT_SSL_RECEIVED_SHUTDOWN);
                return cat_false;
            }
            if (ssl->flags & CAT_SSL_FLAG_RENEGOTIATION_PAUSED) {
                return cat_true;
            }
        }
    }
    return cat_true;
}

CAT_API cat_bool_t cat_ssl_set_sni_server_name(cat_ssl_t *ssl, const char *name)
{
#ifdef SSL_CTRL_SET_TLSEXT_HOSTNAME
    int error;

    CAT_LOG_DEBUG(SSL, "SSL_set_tlsext_host_name(%p, \"%s\")", ssl, name);

    error = SSL_set_tlsext_host_name(ssl->connection, name);

    if (unlikely(error != 1)) {
        cat_ssl_update_last_error(CAT_ESSL, "SSL_set_tlsext_host_name(\"%s\") failed", name);
        return cat_false;
    }
#else
#warning "SSL library version is too low to support sni server name"
#endif

    return cat_true;
}

CAT_API cat_bool_t cat_ssl_is_established(const cat_ssl_t *ssl)
{
    return ssl->flags & CAT_SSL_FLAG_HANDSHAKE_OK;
}

CAT_API cat_ssl_ret_t cat_ssl_handshake(cat_ssl_t *ssl)
{
    cat_ssl_connection_t *connection = ssl->connection;

    if ((ssl->flags & CAT_SSL_FLAG_HANDSHAKE_OK) && !SSL_in_init(connection)) {
        return CAT_SSL_RET_OK;
    }

    cat_ssl_clear_error();

    int n = SSL_do_handshake(connection);

    CAT_LOG_DEBUG(SSL, "SSL_do_handshake(%p): %d", ssl, n);
    if (n == 1) {
        ssl->flags |= CAT_SSL_FLAG_HANDSHAKE_OK;
        CAT_LOG_DEBUG_VA(SSL, {
            cat_ssl_handshake_log(ssl);
        });
#ifndef SSL_OP_NO_RENEGOTIATION
#if CAT_SSL_VERSION_NUMBER < 0x10100000L
#ifdef SSL3_FLAGS_NO_RENEGOTIATE_CIPHERS
        /* initial handshake done, disable renegotiation (CVE-2009-3555) */
        if (connection->s3 && SSL_is_server((SSL *) connection) &&
            !(ssl->flags & CAT_SSL_FLAG_ALLOW_RENEGOTIATION)) {
            connection->s3->flags |= SSL3_FLAGS_NO_RENEGOTIATE_CIPHERS;
        }
#endif
#endif
#endif
        CAT_LOG_DEBUG(SSL, "SSL handshake succeeded");
        return CAT_SSL_RET_OK;
    }

    int error = cat_ssl_get_error(ssl, n);
    ssl->handshake_error = ERR_peek_error();

    if (error == SSL_ERROR_WANT_WRITE) {
        return CAT_SSL_RET_WANT_WRITE;
    } else if (error == SSL_ERROR_WANT_READ) {
        return CAT_SSL_RET_WANT_READ;
    } else if (error == SSL_ERROR_SYSCALL) {
        cat_update_last_error_of_syscall("SSL_do_handshake() failed");
    } else if (error == SSL_ERROR_ZERO_RETURN || ERR_peek_error() == 0) {
        cat_update_last_error_with_reason(CAT_ECONNRESET, "SSL_do_handshake() failed");
    } else {
        cat_ssl_update_last_error(CAT_ESSL, "SSL_do_handshake() failed");
    }

    return CAT_SSL_RET_ERROR;
}

CAT_API cat_bool_t cat_ssl_verify_peer(cat_ssl_t *ssl, cat_bool_t allow_self_signed)
{
    cat_ssl_connection_t *connection = ssl->connection;
    X509 *cert;
    long err;
    const char *errmsg;

#if OPENSSL_VERSION_NUMBER >= 0x30000000L
    cert = SSL_get0_peer_certificate(connection);
#else
    cert = SSL_get_peer_certificate(connection);
#endif

    if (cert == NULL) {
        long err_code;
        while ((err_code = ERR_get_error()) != 0);
        cat_update_last_error(CAT_ENOCERT, "SSL certificate not found: %s", ERR_error_string(err_code, NULL));
        return cat_false;
    }

#if OPENSSL_VERSION_NUMBER < 0x30000000L
    X509_free(cert);
#endif

    err = SSL_get_verify_result(connection);

    switch (err) {
        case X509_V_OK:
            return cat_true;
        case X509_V_ERR_DEPTH_ZERO_SELF_SIGNED_CERT:
        case X509_V_ERR_SELF_SIGNED_CERT_IN_CHAIN:
        case X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT_LOCALLY:
        case X509_V_ERR_CERT_UNTRUSTED:
        case X509_V_ERR_UNABLE_TO_VERIFY_LEAF_SIGNATURE:
            if (allow_self_signed) {
                return cat_true;
            }
            errmsg = "self-signed certificate is not allowed";
            break;
        default:
            errmsg = "certificate verify error";
    }
    cat_update_last_error(CAT_ECERT, "SSL %s: (%ld, %s)", errmsg, err, X509_verify_cert_error_string(err));

    return cat_false;
}

/* A DNS label holds letters, digits and hyphens only. A label cannot start or
 * end with a hyphen. A wildcard label cannot be an A-label */
static cat_bool_t _cat_ssl_is_valid_label(const char *label, size_t length, cat_bool_t allow_wildcard)
{
    size_t i;

    if (length == 0) {
        return cat_false;
    }
    if (label[0] == '-' || label[length - 1] == '-') {
        return cat_false;
    }
    for (i = 0; i < length; i++) {
        char c = label[i];
        if (('a' <= c && c <= 'z') || ('A' <= c && c <= 'Z') || ('0' <= c && c <= '9')
            || c == '-') {
            continue;
        }
        if (c == '*' && allow_wildcard) {
            continue;
        }
        return cat_false;
    }
    /* RFC 5890: a label that starts with "xn--" is an A-label. An A-label is
     * never a wildcard pattern */
    if (allow_wildcard && length >= 4
        && cat_strncasecmp(label, "xn--", 4) == 0) {
        return cat_false;
    }

    return cat_true;
}

/* The wildcard grammar follows wildcard_match() and valid_star() in OpenSSL.
 * This function accepts a name when X509_check_host() accepts it */
static cat_bool_t _cat_ssl_match_dns(const char *name, size_t name_length,
    const char *pattern, size_t pattern_length, cat_ssl_check_host_flags_t flags)
{
    size_t i, start, prefix_length, suffix_length, wildcard_length, dot_count = 0;
    const char *star, *label_start, *label_end, *suffix;

    if (name_length == pattern_length
        && cat_strncasecmp(name, pattern, name_length) == 0) {
        return cat_true;
    }

    star = (const char *) memchr(pattern, '*', pattern_length);
    if (star == NULL) {
        return cat_false;
    }
    /* At most one wildcard. It sits in the left-most label, not at either end
     * of the pattern and not inside a label */
    if (memchr(star + 1, '*', pattern_length - (size_t) (star + 1 - pattern)) != NULL) {
        return cat_false;
    }
    prefix_length = (size_t) (star - pattern);
    if (memchr(pattern, '.', prefix_length) != NULL) {
        return cat_false;
    }
    label_start = pattern;
    label_end = (const char *) memchr(star, '.', pattern_length - prefix_length);
    if (label_end == NULL) {
        return cat_false;
    }
    /* The pattern needs a domain below the wildcard. It never ends in the root
     * dot */
    for (i = 0; i < pattern_length; i++) {
        if (pattern[i] == '.') {
            dot_count++;
        }
    }
    if (dot_count < 2 || pattern[pattern_length - 1] == '.') {
        return cat_false;
    }
    /* The wildcard covers the whole label or a part of it. It never covers the
     * middle of a label */
    wildcard_length = (size_t) (label_end - (star + 1));
    if (prefix_length != 0 && wildcard_length != 0) {
        return cat_false;
    }
    if (flags & CAT_SSL_CHECK_HOST_FLAG_STRICT_WILDCARD) {
        if (prefix_length != 0 || wildcard_length != 0) {
            return cat_false;
        }
    }
    if (!_cat_ssl_is_valid_label(label_start, (size_t) (label_end - label_start), cat_true)) {
        return cat_false;
    }
    /* Every label of the pattern must be well formed */
    start = (size_t) (label_end - pattern) + 1;
    while (start < pattern_length) {
        const char *next = (const char *) memchr(pattern + start, '.',
            pattern_length - start);
        size_t stop = next == NULL ? pattern_length : (size_t) (next - pattern);
        if (!_cat_ssl_is_valid_label(pattern + start, stop - start, cat_false)) {
            return cat_false;
        }
        start = stop + 1;
    }

    suffix = label_end;
    suffix_length = pattern_length - (size_t) (label_end - pattern);
    if (name_length < prefix_length + wildcard_length + suffix_length) {
        return cat_false;
    }
    if (prefix_length != 0 && cat_strncasecmp(name, pattern, prefix_length) != 0) {
        return cat_false;
    }
    if (cat_strncasecmp(name + name_length - suffix_length, suffix, suffix_length) != 0) {
        return cat_false;
    }
    if (wildcard_length != 0
        && cat_strncasecmp(name + name_length - suffix_length - wildcard_length,
            star + 1, wildcard_length) != 0) {
        return cat_false;
    }
    /* The text that the wildcard covers holds letters, digits and hyphens
     * only */
    for (i = prefix_length; i < name_length - suffix_length; i++) {
        char c = name[i];
        if (('a' <= c && c <= 'z') || ('A' <= c && c <= 'Z') || ('0' <= c && c <= '9')
            || c == '-') {
            continue;
        }
        return cat_false;
    }
    /* A whole label wildcard covers at least one character. A partial
     * wildcard never matches an A-label */
    if (prefix_length == 0 && wildcard_length == 0
        && name_length == suffix_length) {
        return cat_false;
    }
    if ((prefix_length != 0 || wildcard_length != 0) && name_length >= 4
        && cat_strncasecmp(name, "xn--", 4) == 0) {
        return cat_false;
    }
    return memchr(name + prefix_length, '.',
        name_length - prefix_length - wildcard_length - suffix_length) == NULL;
}

/* Parse a reference name into a binary address. An address has more textual
 * spellings than the SAN comparison allows, so this function decides what
 * counts as numeric. The IP entries are then compared as bytes */
static cat_bool_t _cat_ssl_name_to_ip(const char *name, size_t name_length,
    unsigned char *address, size_t *address_length)
{
    char *text = cat_strndup(name, name_length);

#if CAT_ALLOC_HANDLE_ERRORS
    if (text == NULL) {
        return cat_false;
    }
#endif
    /* A reference name is a string. It never carries brackets */
    if (inet_pton(AF_INET, text, address) == 1) {
        *address_length = 4;
        cat_free(text);
        return cat_true;
    }
    if (inet_pton(AF_INET6, text, address) == 1) {
        *address_length = 16;
        cat_free(text);
        return cat_true;
    }
    cat_free(text);

    return cat_false;
}

static cat_bool_t _cat_ssl_match_ip(const ASN1_STRING *entry,
    const unsigned char *address, size_t address_length)
{
    /* ASN1_STRING_get_length() returns a size_t, so both sides of the
     * comparison stay unsigned: address_length is 4 or 16 here */
    return ASN1_STRING_get_length((ASN1_STRING *) entry) == address_length
        && memcmp(ASN1_STRING_get0_data(entry), address, address_length) == 0;
}

/* The caller reaches this function after no subjectAltName entry named the host,
 * and only when CAT_SSL_CHECK_HOST_FLAG_ALLOW_COMMON_NAME is set */
static cat_bool_t _cat_ssl_match_common_name(X509 *cert, const char *name, size_t name_length,
    cat_ssl_check_host_flags_t flags)
{
    const X509_NAME *subject;
    const X509_NAME_ENTRY *entry;
    const ASN1_STRING *data;
    const unsigned char *text;
    size_t text_length;
    int index;

    subject = X509_get_subject_name(cert);
    index = X509_NAME_get_index_by_NID((X509_NAME *) subject, NID_commonName, -1);
    if (index < 0) {
        return cat_false;
    }
    entry = X509_NAME_get_entry(subject, index);
    if (entry == NULL) {
        return cat_false;
    }
    data = X509_NAME_ENTRY_get_data(entry);
    text_length = ASN1_STRING_get_length((ASN1_STRING *) data);
    text = ASN1_STRING_get0_data(data);
    /* OpenSSL terminates the value. A shorter string therefore holds an
     * embedded NUL */
    if (text_length == 0 || strlen((const char *) text) != text_length) {
        return cat_false;
    }

    return _cat_ssl_match_dns(name, name_length, (const char *) text, text_length, flags);
}

static inline cat_bool_t _cat_ssl_check_host(X509 *cert, const char *name, size_t name_length,
    cat_ssl_check_host_flags_t flags)
{
    GENERAL_NAMES *names;
    unsigned char address[16];
    size_t address_length = 0;
    cat_bool_t numeric, has_service_id = cat_false;
    cat_bool_t matched = cat_false;
    int i;

    if (name_length == 0 || memchr(name, '\0', name_length) != NULL) {
        return cat_false;
    }

    numeric = _cat_ssl_name_to_ip(name, name_length, address, &address_length);
    names = X509_get_ext_d2i(cert, NID_subject_alt_name, NULL, NULL);
    for (i = 0; names != NULL && i < sk_GENERAL_NAME_num(names); i++) {
        GENERAL_NAME *san = sk_GENERAL_NAME_value(names, i);

        if (san->type == GEN_DNS) {
            const ASN1_STRING *dns = san->d.dNSName;
            const char *text = (const char *) ASN1_STRING_get0_data(dns);
            size_t text_length = ASN1_STRING_get_length((ASN1_STRING *) dns);

            has_service_id = cat_true;
            /* An entry that holds an embedded NUL names nothing */
            if (strlen(text) != text_length) {
                continue;
            }
            /* A trailing dot marks a fully qualified name. Drop it, because a
             * reference name rarely carries it. A wildcard pattern keeps it,
             * because the pattern check then rejects the pattern */
            if (text_length != 0 && text[text_length - 1] == '.'
                && memchr(text, '*', text_length) == NULL) {
                text_length--;
            }
            if (!numeric
                && _cat_ssl_match_dns(name, name_length, text, text_length, flags)) {
                matched = cat_true;
                break;
            }
        } else if (san->type == GEN_IPADD) {
            if (numeric && _cat_ssl_match_ip(san->d.iPAddress, address, address_length)) {
                matched = cat_true;
                break;
            }
        } else if (san->type == GEN_URI) {
            has_service_id = cat_true;
        } else if (san->type == GEN_OTHERNAME) {
            static const char srv_name_oid[] = "1.3.6.1.5.5.7.8.7";
            char oid[sizeof(srv_name_oid)];

            if (OBJ_obj2txt(oid, (int) sizeof(oid), san->d.otherName->type_id, 1)
                == (int) (sizeof(srv_name_oid) - 1)
                && strcmp(oid, srv_name_oid) == 0) {
                has_service_id = cat_true;
            }
        }
    }
    if (names != NULL) {
        GENERAL_NAMES_free(names);
    }
    if (matched) {
        CAT_LOG_DEBUG(SSL, "peer name \"%.*s\": subjectAltName match", (int) name_length, name);
        return cat_true;
    }

    /* By default only a subjectAltName names a host, as in current browsers */
    if ((flags & CAT_SSL_CHECK_HOST_FLAG_ALLOW_COMMON_NAME) == 0) {
        CAT_LOG_DEBUG(SSL, "peer name \"%.*s\": subjectAltName did not match", (int) name_length, name);
        return cat_false;
    }
    /* A certificate that presents a DNS-ID, a URI-ID or a SRV-ID names a host
     * through that entry only, as RFC 6125 6.4.4 and the PHP stream layer
     * require. An IP entry is not such an identity, so the common name still
     * names a host then */
    if (has_service_id) {
        CAT_LOG_DEBUG(SSL, "peer name \"%.*s\": service identity did not match", (int) name_length, name);
        return cat_false;
    }
    /* A numeric reference name is an IP identity. Only an IP SAN names it, also
     * when the caller asks for the common name */
    if (numeric) {
        return cat_false;
    }
    matched = _cat_ssl_match_common_name(cert, name, name_length, flags);
    CAT_LOG_DEBUG(SSL, "peer name \"%.*s\": subject common name %s", (int) name_length, name,
        matched ? "match" : "did not match");

    return matched;
}

CAT_API cat_bool_t cat_ssl_check_host(cat_ssl_t *ssl, const char *name, size_t name_length)
{
    return cat_ssl_check_host_ex(ssl, name, name_length, CAT_SSL_CHECK_HOST_FLAG_NONE);
}

CAT_API cat_bool_t cat_ssl_check_host_ex(cat_ssl_t *ssl, const char *name, size_t name_length,
    cat_ssl_check_host_flags_t flags)
{
    X509 *cert;

#if OPENSSL_VERSION_NUMBER >= 0x30000000L
    cert = SSL_get0_peer_certificate(ssl->connection);
#else
    cert = SSL_get_peer_certificate(ssl->connection);
#endif

    if (cert == NULL) {
        return cat_false;
    }

    cat_bool_t ret = _cat_ssl_check_host(cert, name, name_length, flags);

#if OPENSSL_VERSION_NUMBER < 0x30000000L
    X509_free(cert);
#endif
    return ret;
}

CAT_API int cat_ssl_read_encrypted_bytes(cat_ssl_t *ssl, char *buffer, size_t size)
{
    int n;

    if (size == 0) {
        return CAT_RET_NONE;
    }
    if (unlikely(size > INT_MAX)) {
        cat_ssl_update_last_error(CAT_ESSL, "BIO_read size %zu is too large", size);
        return CAT_RET_ERROR;
    }

    cat_ssl_clear_error();

    n = BIO_read(ssl->nbio, buffer, (int) size);
    CAT_LOG_DEBUG(SSL, "BIO_read(%p, %zu) = %d", ssl, size, n);
    if (unlikely(n <= 0)) {
        if (unlikely(!BIO_should_retry(ssl->nbio))) {
            cat_ssl_update_last_error(CAT_ESSL, "BIO_read(%zu) failed", size);
            cat_ssl_unrecoverable_error(ssl);
            return CAT_RET_ERROR;
        }
        CAT_LOG_DEBUG(SSL, "BIO_read(%p) should retry", ssl);
        return CAT_RET_NONE;
    }

    return n;
}

CAT_API int cat_ssl_write_encrypted_bytes(cat_ssl_t *ssl, const char *buffer, size_t length)
{
    int n;

    if (length == 0) {
        return CAT_RET_NONE;
    }
    if (unlikely(length > INT_MAX)) {
        cat_ssl_update_last_error(CAT_ESSL, "BIO_write size %zu is too large", length);
        return CAT_RET_ERROR;
    }

    cat_ssl_clear_error();

    n = BIO_write(ssl->nbio, buffer, (int) length);
    CAT_LOG_DEBUG(SSL, "BIO_write(%p, %zu) = %d", ssl, length, n);
    if (unlikely(n <= 0)) {
        if (unlikely(!BIO_should_retry(ssl->nbio))) {
            cat_ssl_update_last_error(CAT_ESSL, "BIO_write(%zu) failed", length);
            cat_ssl_unrecoverable_error(ssl);
            return CAT_RET_ERROR;
        }
        CAT_LOG_DEBUG(SSL, "BIO_write(%p) should retry", ssl);
        return CAT_RET_NONE;
    }

    return n;
}

CAT_API cat_bool_t cat_ssl_encrypt(
    cat_ssl_t *ssl,
    const cat_io_vector_t *vector_in, unsigned int vector_in_count,
    char **encrypted_data, size_t *encrypted_length
)
{
    if (unlikely(ssl->flags & (CAT_SSL_FLAG_RENEGOTIATION_CALLBACK | CAT_SSL_FLAG_RENEGOTIATION_PAUSED))) {
        cat_update_last_error(CAT_ELOCKED, "TLS I/O is not allowed inside a renegotiation callback");
        return cat_false;
    }
    // Initial buffer allocation with reasonable size
    size_t encrypted_buffer_size = CAT_MEMORY_ALIGNED_SIZE_EX(CAT_SSL_BUFFER_SIZE, cat_getpagesize());
    char *encrypted_buffer = (char *) cat_malloc(encrypted_buffer_size);
#if CAT_ALLOC_HANDLE_ERRORS
    if (unlikely(encrypted_buffer == NULL)) {
        cat_update_last_error_of_syscall("Malloc for SSL encrypted buffer failed");
        return cat_false;
    }
#endif

    size_t encrypted_total_length = 0;

    // Process all input vectors
    unsigned int i;
    for (i = 0; i < vector_in_count; i++) {
        const cat_io_vector_t *current_vector = &vector_in[i];
        size_t offset = 0;

        while (offset < current_vector->length) {
            if (SSL_in_init(ssl->connection) && ssl->read_buffer.length != 0) {
                size_t feed_offset = 0;
                while (feed_offset < ssl->read_buffer.length) {
                    size_t write_size = ssl->read_buffer.length - feed_offset;
                    if (write_size > INT_MAX) {
                        write_size = INT_MAX;
                    }
                    int n = cat_ssl_write_encrypted_bytes(ssl, ssl->read_buffer.value + feed_offset, write_size);
                    if (n > 0) {
                        feed_offset += (size_t) n;
                    } else if (n == CAT_RET_NONE) {
                        break;
                    } else {
                        cat_buffer_truncate_from(&ssl->read_buffer, feed_offset, SIZE_MAX);
                        goto error_free;
                    }
                }
                cat_buffer_truncate_from(&ssl->read_buffer, feed_offset, SIZE_MAX);
            }

            cat_ssl_clear_error();

            /* OpenSSL takes an int length; feed the vector in int-sized chunks */
            size_t write_chunk = current_vector->length - offset;
            if (write_chunk > INT_MAX) {
                write_chunk = INT_MAX;
            }
            int nwrote = SSL_write(ssl->connection, current_vector->base + offset, (int) write_chunk);

            CAT_LOG_DEBUG_VA(SSL, {
                char *s;
                CAT_LOG_DEBUG_D(SSL, "SSL_write(%p, %s, %zu) = %d",
                    ssl, cat_log_str_quote(current_vector->base + offset, nwrote < 0 ? 0 : nwrote, &s),
                    current_vector->length - offset, nwrote);
                cat_free(s);
            });

            int error = SSL_ERROR_NONE;
            if (unlikely(nwrote <= 0)) {
                error = cat_ssl_get_error(ssl, nwrote);
            }
            if ((error == SSL_ERROR_NONE || error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE) &&
                !cat_ssl_notify_renegotiation(ssl)) {
                cat_update_last_error(CAT_ECONNRESET, "TLS renegotiation rejected by the application");
                goto error_free;
            }
            if (ssl->flags & CAT_SSL_FLAG_RENEGOTIATION_PAUSED) {
                cat_update_last_error(CAT_EAGAIN, "TLS renegotiation awaits an application decision");
                goto error_free;
            }
            switch (error) {
                case SSL_ERROR_NONE:
                    // success wrote
                    offset += nwrote;
                    CAT_ASSERT(offset <= current_vector->length);
                    // needs to get the encrypted data
                    /* fall through */
                case SSL_ERROR_WANT_WRITE:
                    if (error == SSL_ERROR_WANT_WRITE && SSL_in_init(ssl->connection)) {
                        CAT_ASSERT(encrypted_total_length == 0);
                        cat_update_last_error(CAT_EAGAIN, "SSL_write() needs to flush TLS handshake output");
                        goto error_free;
                    }
                    // ssl bio buffer is full, clear it
                    while (1) {
                        if (encrypted_total_length == encrypted_buffer_size) {
                            // buffer is full, expand it
                            // fprintf(stderr, "cat_ssl_encrypt: buffer is full, %zu -> %zu\n", encrypted_buffer_size, encrypted_buffer_size * 2);
                            encrypted_buffer_size *= 2;
                            encrypted_buffer = (char *) cat_realloc(encrypted_buffer, encrypted_buffer_size);
#if CAT_ALLOC_HANDLE_ERRORS
                            if (unlikely(encrypted_buffer == NULL)) {
                                cat_update_last_error_of_syscall("Realloc for SSL encrypted buffer failed");
                                goto error_free;
                            }
#endif
                        }
                        /* BIO_read() takes an int length; the spare space may be larger */
                        size_t read_size = encrypted_buffer_size - encrypted_total_length;
                        if (read_size > INT_MAX) {
                            read_size = INT_MAX;
                        }
                        int n = cat_ssl_read_encrypted_bytes(
                            ssl,
                            encrypted_buffer + encrypted_total_length,
                            read_size
                        );
                        // fprintf(stderr, "cat_ssl_encrypt: error: %d, bufsize: %zu, length: %zu, n: %d\n", error, encrypted_buffer_size, encrypted_total_length, n);

                        CAT_LOG_DEBUG_VA(SSL, {
                            char *s;
                            CAT_LOG_DEBUG_D(SSL, "BIO_read(%p, %s, %zu) = %d",
                                ssl, cat_log_str_quote(encrypted_buffer + encrypted_total_length, n < 0 ? 0 : n, &s),
                                read_size, n);
                            cat_free(s);
                        });

                        if (n > 0) {
                            // success read
                            encrypted_total_length += n;
                            CAT_ASSERT(encrypted_total_length <= encrypted_buffer_size);
                            if (encrypted_total_length == encrypted_buffer_size) {
                                // buffer is full, there may be more data, try again
                                continue;
                            }
                            break;
                        }
                        if (n == CAT_RET_NONE) {
                            /* the last record ended exactly at the buffer end, so
                             * there is nothing left to read */
                            break;
                        }
                        CAT_ASSERT(n == CAT_RET_ERROR);
                        cat_update_last_error_with_previous("BIO_read() error");
                        goto error_free;
                    }
                    break;
                case SSL_ERROR_WANT_READ:
                    CAT_ASSERT(encrypted_total_length == 0);
                    if (ssl->read_buffer.length != 0 && BIO_ctrl_pending(ssl->nbio) == 0) {
                        continue;
                    }
                    cat_update_last_error(CAT_EAGAIN, "SSL_write() needs more TLS handshake input");
                    goto error_free;
                default:
                    cat_ssl_update_last_error(CAT_ESSL, "SSL_write() error");
                    cat_ssl_unrecoverable_error(ssl);
                    goto error_free;
            }
        }
    }

    // Return the single buffer
    *encrypted_data = encrypted_buffer;
    *encrypted_length = encrypted_total_length;
    // fprintf(stderr, "cat_ssl_encrypt: encrypted_total_length: %zu\n", encrypted_total_length);

    return cat_true;

error_free:
    cat_free(encrypted_buffer);
    return cat_false;
}

CAT_API cat_bool_t cat_ssl_decrypt(cat_ssl_t *ssl, char *out, size_t *out_length, cat_bool_t *eof)
{
    if (unlikely(ssl->flags & (CAT_SSL_FLAG_RENEGOTIATION_CALLBACK | CAT_SSL_FLAG_RENEGOTIATION_PAUSED))) {
        cat_update_last_error(CAT_ELOCKED, "TLS I/O is not allowed inside a renegotiation callback");
        return cat_false;
    }
    cat_buffer_t *buffer = &ssl->read_buffer;
    size_t nread = 0, nwrite = 0;
    size_t out_size = *out_length;
    cat_bool_t have_encrypted_data = buffer->length != 0;
    cat_bool_t ret = cat_false;

    *out_length = 0;
    *eof = cat_false;

    while (1) {
        int n;

        if (have_encrypted_data) {
            /* BIO_write() takes an int length; feed the buffer in int-sized chunks */
            size_t write_size = buffer->length - nwrite;
            if (write_size > INT_MAX) {
                write_size = INT_MAX;
            }
            n = cat_ssl_write_encrypted_bytes(
                ssl, buffer->value + nwrite, write_size
            );
            if (n > 0) {
                nwrite += n;
                have_encrypted_data = buffer->length - nwrite > 0;
            } else if (n == CAT_RET_NONE) {
                // continue to SSL_read()
            } else {
                break;
            }
        }

        cat_ssl_clear_error();

        /* OpenSSL takes an int length; read in int-sized chunks */
        size_t read_chunk = out_size - nread;
        if (read_chunk > INT_MAX) {
            read_chunk = INT_MAX;
        }
        n = SSL_read(ssl->connection, out + nread, (int) read_chunk);

        CAT_LOG_DEBUG_VA(SSL, {
            char *s;
            CAT_LOG_DEBUG_D(SSL, "SSL_read(%p, %s, %zu) = %d",
                ssl, cat_log_str_quote(out + nread, n < 0 ? 0 : n, &s), out_size - nread, n);
            cat_free(s);
        });

        int error = n <= 0 ? cat_ssl_get_error(ssl, n) : SSL_ERROR_NONE;
        if ((error == SSL_ERROR_NONE || error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE) &&
            !cat_ssl_notify_renegotiation(ssl)) {
            *eof = cat_true;
            nread = 0;
            ret = cat_true;
            break;
        }
        if (ssl->flags & CAT_SSL_FLAG_RENEGOTIATION_PAUSED) {
            /* Preserve plaintext received before the handshake request. The
             * socket returns it without flushing any undecided handshake reply. */
            if (n > 0) {
                nread += n;
            }
            ret = nread > 0;
            if (!ret) {
                cat_update_last_error(CAT_EAGAIN, "TLS renegotiation awaits an application decision");
            }
            break;
        }

        if (unlikely(n <= 0)) {

            if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE) {
                CAT_LOG_DEBUG(SSL, "SSL_read(%p) want %s", ssl, error == SSL_ERROR_WANT_READ ? "read" : "write");
                if (error == SSL_ERROR_WANT_WRITE) {
                    /* The write BIO is full. Let the transport flush it before
                     * retrying, even if encrypted input remains buffered. */
                    ret = cat_true;
                    break;
                }
                // continue to SSL_write_encrypted_bytes()
            } else if (error == SSL_ERROR_ZERO_RETURN) {
                // Connection closed normally
                CAT_LOG_DEBUG(SSL, "SSL(%p) connection closed by peer", ssl);
                *eof = cat_true;
                ret = cat_true;
                break;
            } else if (error == SSL_ERROR_SYSCALL) {
                cat_update_last_error_of_syscall("SSL_read() error");
                break;
            } else {
                cat_ssl_update_last_error(CAT_ESSL, "SSL_read() error");
                cat_ssl_unrecoverable_error(ssl);
                break;
            }
            if (!have_encrypted_data) {
                /* need more encrypted data */
                ret = cat_true;
                break;
            }
        } else {
            nread += n;
            if (nread == out_size) {
                /* out buffer is full */
                ret = cat_true;
                break;
            }
        }
    }

    cat_buffer_truncate_from(buffer, nwrite, SIZE_MAX);

    *out_length = nread;

    return ret;
}

CAT_API cat_ssl_shutdown_masks_t cat_ssl_get_shutdown(const cat_ssl_t *ssl)
{
    return SSL_get_shutdown(ssl->connection);
}

CAT_API void cat_ssl_set_shutdown(cat_ssl_t *ssl, cat_ssl_shutdown_masks_t mode)
{
    CAT_ASSERT((mode &~ (CAT_SSL_SENT_SHUTDOWN | CAT_SSL_RECEIVED_SHUTDOWN)) == 0);
    SSL_set_shutdown(ssl->connection, mode);
}

CAT_API void cat_ssl_set_quiet_shutdown(cat_ssl_t *ssl, cat_bool_t enable)
{
    SSL_set_quiet_shutdown(ssl->connection, enable);
}

#if 0 /* Enable it when we implement it in socket */
CAT_API cat_ssl_ret_t cat_ssl_shutdown(cat_ssl_t *ssl)
{
    int error, ret;

    if (!cat_ssl_is_established(ssl)) {
        return CAT_SSL_RET_OK;
    }

    ret = SSL_shutdown(ssl->connection);
    CAT_LOG_DEBUG(SSL, "SSL_shutdown(%p) = %d", ret);
    if (ret == 1) {
        return CAT_SSL_RET_OK;
    } else if (ret == 0) {
        return CAT_SSL_RET_NONE;
    }

    error = cat_ssl_get_error(ssl, n);
    if (error == SSL_ERROR_WANT_READ) {
        CAT_LOG_DEBUG(SSL, "SSL_shutdown(%p) want read", ssl);
        return CAT_SSL_RET_WANT_READ;
    } else if (error == SSL_ERROR_WANT_WRITE) {
        CAT_LOG_DEBUG(SSL, "SSL_shutdown(%p) want write", ssl);
        return CAT_SSL_RET_WANT_WRITE;
    } else if (error == SSL_ERROR_SYSCALL) {
        cat_update_last_error_of_syscall("SSL_shutdown() failed");
    } else if (ssl_error == SSL_ERROR_ZERO_RETURN || ERR_peek_error() == 0) {
        cat_update_last_error_with_reason(CAT_ECONNRESET, "SSL_shutdown() failed");
    } else {
        cat_ssl_update_last_error(CAT_ESSL, "SSL_shutdown() error");
    }
    return CAT_RET_ERROR;
}
#endif

#ifdef CAT_ENABLE_DEBUG_LOG
static const char *cat_ssl_error_to_str(int error)
{
    switch (error)
    {
    case SSL_ERROR_NONE:
        return "SSL_ERROR_NONE";
    case SSL_ERROR_SSL:
        return "SSL_ERROR_SSL";
    case SSL_ERROR_WANT_READ:
        return "SSL_ERROR_WANT_READ";
    case SSL_ERROR_WANT_WRITE:
        return "SSL_ERROR_WANT_WRITE";
    case SSL_ERROR_WANT_X509_LOOKUP:
        return "SSL_ERROR_WANT_X509_LOOKUP";
    case SSL_ERROR_SYSCALL:
        return "SSL_ERROR_SYSCALL";
    case SSL_ERROR_ZERO_RETURN:
        return "SSL_ERROR_ZERO_RETURN";
    case SSL_ERROR_WANT_CONNECT:
        return "SSL_ERROR_WANT_CONNECT";
    case SSL_ERROR_WANT_ACCEPT:
        return "SSL_ERROR_WANT_ACCEPT";
#if defined(SSL_ERROR_WANT_ASYNC)
    case SSL_ERROR_WANT_ASYNC:
        return "SSL_ERROR_WANT_ASYNC";
#endif
#if defined(SSL_ERROR_WANT_ASYNC_JOB)
    case SSL_ERROR_WANT_ASYNC_JOB:
        return "SSL_ERROR_WANT_ASYNC_JOB";
#endif
#if defined(SSL_ERROR_WANT_EARLY)
    case SSL_ERROR_WANT_EARLY:
        return "SSL_ERROR_WANT_EARLY";
#endif
#if defined(SSL_ERROR_WANT_CLIENT_HELLO_CB)
    case SSL_ERROR_WANT_CLIENT_HELLO_CB:
        return "SSL_ERROR_WANT_CLIENT_HELLO_CB";
#endif
    default:
        return "SSL_ERROR unknown";
    }
}
#endif

static int cat_ssl_get_error(const cat_ssl_t *ssl, int ret_code)
{
    int error = SSL_get_error(ssl->connection, ret_code);
    CAT_LOG_DEBUG(SSL, "SSL_get_error(%p, %d) = %d (%s)", ssl, ret_code, error, cat_ssl_error_to_str(error));
    return error;
}

#if CAT_SSL_VERSION_NUMBER < 0x30000000L && !defined(ERR_peek_error_data)
# define ERR_peek_error_data(data, flags) ERR_peek_error_line_data(NULL, NULL, data, flags)
#endif

static CAT_COLD char *cat_ssl_get_error_reason(void)
{
    char *error_str = NULL;

    if (!ERR_peek_error()) {
        return NULL;
    }

    while (1) {
        char buffer[1024];
        char *tmp_str;
        const char *data;
        int flags;
        unsigned long n = ERR_peek_error_data(&data, &flags);
        if (n == 0) {
            break;
        }
        if (!(flags & ERR_TXT_STRING) || !*data) {
            data = NULL;
        }
        buffer[0] = '\0';
        ERR_error_string_n(n, buffer, sizeof(buffer));
        tmp_str = cat_sprintf("%s (SSL: %s%s%s)",
            error_str != NULL ? error_str : "",
            buffer,
            data != NULL ? ":" : "",
            data != NULL ? data : ""
        );
        if (unlikely(tmp_str == NULL)) {
            ERR_print_errors_fp(CAT_LOG_G(error_output));
            break;
        }
        cat_free(error_str);
        error_str = tmp_str;
        (void) ERR_get_error();
    }

    return error_str;
}

CAT_API CAT_COLD void cat_ssl_update_last_error(cat_errno_t error, const char *format, ...)
{
    va_list args;
    char *message, *reason;

    va_start(args, format);
    message = cat_vsprintf(format, args);
    va_end(args);

    if (unlikely(message == NULL)) {
        ERR_print_errors_fp(CAT_LOG_G(error_output));
        return;
    }

    reason = cat_ssl_get_error_reason();
    if (reason != NULL) {
        char *output;
        output = cat_sprintf("%s%s", message, reason);
        if (output != NULL) {
            cat_free(message);
            message = output;
        }
        cat_free(reason);
    }

    cat_set_last_error(error, message);
}

static void cat_ssl_clear_error(void)
{
    while (unlikely(ERR_peek_error())) {
        char *reason = cat_ssl_get_error_reason();
        /*
         * The queue may hold errors that this library did not raise, for example
         * a failed configuration load during OPENSSL_init_ssl(). Clearing them is
         * required to attribute the next error correctly, so this is a diagnostic
         * detail and not a notice for the application
         */
        CAT_LOG_DEBUG(SSL, "Ignoring stale global SSL error%s", reason != NULL ? reason : " (SSL: Unknown)");
        if (reason != NULL) {
            cat_free(reason);
        }
    }
    ERR_clear_error();
}

CAT_API CAT_COLD cat_bool_t cat_ssl_is_down(const cat_ssl_t *ssl)
{
    return !!(ssl->flags & CAT_SSL_FLAG_UNRECOVERABLE_ERROR);
}

CAT_API CAT_COLD void cat_ssl_unrecoverable_error(cat_ssl_t *ssl)
{
    ssl->flags |= CAT_SSL_FLAG_UNRECOVERABLE_ERROR;
    cat_ssl_set_shutdown(ssl, CAT_SSL_SENT_SHUTDOWN | CAT_SSL_RECEIVED_SHUTDOWN);
}

static void cat_ssl_info_callback(const cat_ssl_connection_t *connection, int where, int ret)
{
    (void) ret;

    if ((where & SSL_CB_HANDSHAKE_START) && SSL_is_server((SSL *) connection)) {
        cat_ssl_t *ssl = cat_ssl_get_from_connection(connection);
        if (ssl->flags & CAT_SSL_FLAG_HANDSHAKE_OK) {
            ssl->flags |= CAT_SSL_FLAG_RENEGOTIATION;
            if (ssl->flags & CAT_SSL_FLAG_ALLOW_RENEGOTIATION) {
                ssl->pending_renegotiations++;
            }
            CAT_LOG_DEBUG(SSL, "SSL#(%p) renegotiation", ssl);
        }
    }

    if ((where & SSL_CB_ACCEPT_LOOP) == SSL_CB_ACCEPT_LOOP) {
        cat_ssl_t *ssl = cat_ssl_get_from_connection(connection);
        if (!(ssl->flags & CAT_SSL_FLAG_HANDSHAKE_BUFFER_SET)) {
            /*
             * By default OpenSSL uses 4k buffer during a handshake,
             * which is too low for long certificate chains and might
             * result in extra round-trips.
             *
             * To adjust a buffer size we detect that buffering was added
             * to write side of the connection by comparing rbio and wbio.
             * If they are different, we assume that it's due to buffering
             * added to wbio, and set buffer size.
             */
            BIO *rbio, *wbio;

            rbio = SSL_get_rbio(connection);
            wbio = SSL_get_wbio(connection);

            if (rbio != wbio) {
                (void) BIO_set_write_buffer_size(wbio, CAT_SSL_BUFFER_SIZE);
                ssl->flags |= CAT_SSL_FLAG_HANDSHAKE_BUFFER_SET;
            }
        }
    }
}

#ifdef CAT_ENABLE_DEBUG_LOG
static void cat_ssl_handshake_log(cat_ssl_t *ssl)
{
    const char *cipher_str = NULL;
    char buf[129], *s, *d;
#if CAT_SSL_VERSION_NUMBER >= 0x10000000L
    const
#endif
    SSL_CIPHER *cipher = SSL_get_current_cipher(ssl->connection);
    if (cipher != NULL) {
        SSL_CIPHER_description(cipher, &buf[1], 128);
        for (s = &buf[1], d = buf; *s; s++) {
            if (*s == ' ' && *d == ' ') {
                continue;
            }
            if (*s == '\n' || *s == '\r') {
                continue;
            }
            *++d = *s;
        }
        if (*d != ' ') {
            d++;
        }
        *d = '\0';
        cipher_str = &buf[1];
    }
    CAT_LOG_DEBUG_D(SSL, "SSL(%p) version: %s, cipher: " CAT_LOG_STRING_OR_NULL_FMT ", reused: %u",
        ssl, SSL_get_version(ssl->connection), CAT_LOG_STRING_OR_NULL_PARAM(cipher_str), !!SSL_session_reused(ssl->connection));
}
#endif

/* utils */

CAT_API char *cat_ssl_protocols_str(cat_ssl_protocols_t protocols)
{
    cat_buffer_t buffer;
    cat_buffer_create(&buffer, 32);
#define CAT_SSL_PROTOCOL_APPEND_GEN(name, value) \
    if (protocols & value) { \
        cat_buffer_append_str(&buffer, #name "|"); \
    }
    CAT_SSL_PROTOCOL_MAP(CAT_SSL_PROTOCOL_APPEND_GEN)
#undef CAT_SSL_PROTOCOL_APPEND_GEN
    if (buffer.length == 0) {
        cat_buffer_append_str(&buffer, "NONE");
    } else {
        buffer.length--;
    }
    return cat_buffer_export_str(&buffer);
}

#endif /* CAT_SSL */
