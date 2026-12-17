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

#include "swow_http.h"

#include "swow_buffer.h"

#include "swow_errno.h" /* for errno register */

SWOW_API zend_class_entry *swow_http_http_ce;

SWOW_API zend_class_entry *swow_http_status_ce;

SWOW_API zend_class_entry *swow_http_parser_ce;
SWOW_API zend_object_handlers swow_http_parser_handlers;
SWOW_API zend_class_entry *swow_http_parser_exception_ce;

/* Status */

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Swow_Http_Status_getReasonPhraseOf, 0, 1, IS_STRING, 0)
    ZEND_ARG_TYPE_INFO(0, statusCode, IS_LONG, 0)
ZEND_END_ARG_INFO()

static PHP_METHOD(Swow_Http_Status, getReasonPhraseOf)
{
    zend_long status_code;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_LONG(status_code)
    ZEND_PARSE_PARAMETERS_END();

    RETURN_STRING(cat_http_status_get_reason(status_code));
}

static const zend_function_entry swow_http_status_methods[] = {
    PHP_ME(Swow_Http_Status, getReasonPhraseOf, arginfo_class_Swow_Http_Status_getReasonPhraseOf, ZEND_ACC_PUBLIC | ZEND_ACC_STATIC)
    PHP_FE_END
};

/* Parser */

static zend_object *swow_http_parser_create_object(zend_class_entry *ce)
{
    swow_http_parser_t *s_parser = swow_object_alloc(swow_http_parser_t, ce, swow_http_parser_handlers);

    cat_http_parser_init(&s_parser->parser);
    s_parser->data_offset = 0;

    return &s_parser->std;
}

#define getThisParser() (swow_http_parser_get_from_object(Z_OBJ_P(ZEND_THIS)))

#define SWOW_HTTP_PARSER_GETTER(_sparser, _parser) \
    swow_http_parser_t *_sparser = getThisParser(); \
    cat_http_parser_t *_parser = &_sparser->parser

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Swow_Http_Parser_getType, 0, 0, IS_LONG, 0)
ZEND_END_ARG_INFO()

static PHP_METHOD(Swow_Http_Parser, getType)
{
    SWOW_HTTP_PARSER_GETTER(s_parser, parser);

    ZEND_PARSE_PARAMETERS_NONE();

    RETURN_LONG(cat_http_parser_get_type(parser));
}

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Swow_Http_Parser_setType, 0, 1, IS_STATIC, 0)
    ZEND_ARG_TYPE_INFO(0, type, IS_LONG, 0)
ZEND_END_ARG_INFO()

static PHP_METHOD(Swow_Http_Parser, setType)
{
    SWOW_HTTP_PARSER_GETTER(s_parser, parser);
    zend_long ptype;
    cat_http_parser_type_t type;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_LONG(ptype)
    ZEND_PARSE_PARAMETERS_END();

    switch (ptype) {
        case CAT_HTTP_PARSER_TYPE_BOTH:
            type = CAT_HTTP_PARSER_TYPE_BOTH;
            break;
        case CAT_HTTP_PARSER_TYPE_REQUEST:
            type = CAT_HTTP_PARSER_TYPE_REQUEST;
            break;
        case CAT_HTTP_PARSER_TYPE_RESPONSE:
            type = CAT_HTTP_PARSER_TYPE_RESPONSE;
            break;
        default:
            zend_argument_value_error(1, "Unknown HTTP-Parser type " ZEND_LONG_FMT, ptype);
            RETURN_THROWS();
    }
    cat_http_parser_set_type(parser, type);

    RETURN_THIS();
}

#define arginfo_class_Swow_Http_Parser_getEvents arginfo_class_Swow_Http_Parser_getType

static PHP_METHOD(Swow_Http_Parser, getEvents)
{
    SWOW_HTTP_PARSER_GETTER(s_parser, parser);

    ZEND_PARSE_PARAMETERS_NONE();

    RETURN_LONG(cat_http_parser_get_events(parser));
}

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Swow_Http_Parser_setEvents, 0, 1, IS_STATIC, 0)
    ZEND_ARG_TYPE_INFO(0, events, IS_LONG, 0)
ZEND_END_ARG_INFO()

static PHP_METHOD(Swow_Http_Parser, setEvents)
{
    SWOW_HTTP_PARSER_GETTER(s_parser, parser);
    zend_long events;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_LONG(events)
    ZEND_PARSE_PARAMETERS_END();

    cat_http_parser_set_events(parser, events);

    RETURN_THIS();
}

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Swow_Http_Parser_execute, 0, 1, IS_LONG, 0)
    ZEND_ARG_OBJ_TYPE_MASK(0, data, Stringable, MAY_BE_STRING, NULL)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, start, IS_LONG, 0, "0")
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, length, IS_LONG, 0, "-1")
ZEND_END_ARG_INFO()

static PHP_METHOD(Swow_Http_Parser, execute)
{
    SWOW_HTTP_PARSER_GETTER(s_parser, parser);
    zend_string *string;
    zend_long start = 0;
    zend_long length = -1;
    const char *ptr;
    ssize_t ret;

    ZEND_PARSE_PARAMETERS_START(1, 3)
        SWOW_PARAM_STRINGABLE_EXPECT_BUFFER_FOR_READING(string)
        Z_PARAM_OPTIONAL
        Z_PARAM_LONG(start)
        Z_PARAM_LONG(length)
    ZEND_PARSE_PARAMETERS_END();

    /* check args and initialize */
    ptr = swow_string_get_readable_space(string, start, &length, 1);

    if (UNEXPECTED(ptr == NULL)) {
        RETURN_THROWS();
    }

    ret = cat_http_parser_execute(parser, ptr, length);

    if (UNEXPECTED(!ret)) {
        s_parser->data_offset = 0;
        swow_throw_exception_with_last(swow_http_parser_exception_ce);
        RETURN_THROWS();
    }

    /* Only data events update parser->data for the current buffer; non-data
     * events may still hold a pointer from an earlier chunk */
    if ((parser->event & CAT_HTTP_PARSER_EVENT_FLAG_DATA) && parser->data != NULL) {
        s_parser->data_offset = parser->data - ZSTR_VAL(string);
    } else {
        s_parser->data_offset = 0;
    }

    RETURN_LONG(parser->parsed_length);
}

#define arginfo_class_Swow_Http_Parser_getEvent arginfo_class_Swow_Http_Parser_getType

static PHP_METHOD(Swow_Http_Parser, getEvent)
{
    SWOW_HTTP_PARSER_GETTER(s_parser, parser);

    ZEND_PARSE_PARAMETERS_NONE();

    RETURN_LONG(parser->event);
}

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Swow_Http_Parser_getEventName, 0, 0, IS_STRING, 0)
ZEND_END_ARG_INFO()

static PHP_METHOD(Swow_Http_Parser, getEventName)
{
    SWOW_HTTP_PARSER_GETTER(s_parser, parser);

    ZEND_PARSE_PARAMETERS_NONE();

    // TODO: interned strings?
    RETURN_STRING(cat_http_parser_get_event_name(parser));
}

#define arginfo_class_Swow_Http_Parser_getPreviousEvent arginfo_class_Swow_Http_Parser_getType

static PHP_METHOD(Swow_Http_Parser, getPreviousEvent)
{
    SWOW_HTTP_PARSER_GETTER(s_parser, parser);

    ZEND_PARSE_PARAMETERS_NONE();

    RETURN_LONG(parser->previous_event);
}

#define arginfo_class_Swow_Http_Parser_getPreviousEventName arginfo_class_Swow_Http_Parser_getEventName

static PHP_METHOD(Swow_Http_Parser, getPreviousEventName)
{
    SWOW_HTTP_PARSER_GETTER(s_parser, parser);

    ZEND_PARSE_PARAMETERS_NONE();

    // TODO: interned strings?
    RETURN_STRING(cat_http_parser_get_previous_event_name(parser));
}

#define arginfo_class_Swow_Http_Parser_getDataOffset arginfo_class_Swow_Http_Parser_getType

static PHP_METHOD(Swow_Http_Parser, getDataOffset)
{
    ZEND_PARSE_PARAMETERS_NONE();

    RETURN_LONG(getThisParser()->data_offset);
}

#define arginfo_class_Swow_Http_Parser_getDataLength arginfo_class_Swow_Http_Parser_getType

static PHP_METHOD(Swow_Http_Parser, getDataLength)
{
    SWOW_HTTP_PARSER_GETTER(s_parser, parser);

    ZEND_PARSE_PARAMETERS_NONE();

    RETURN_LONG((parser->event & CAT_HTTP_PARSER_EVENT_FLAG_DATA) ? parser->data_length : 0);
}

#define arginfo_class_Swow_Http_Parser_getParsedLength arginfo_class_Swow_Http_Parser_getType

static PHP_METHOD(Swow_Http_Parser, getParsedLength)
{
    SWOW_HTTP_PARSER_GETTER(s_parser, parser);

    ZEND_PARSE_PARAMETERS_NONE();

    RETURN_LONG(cat_http_parser_get_parsed_length(parser));
}

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Swow_Http_Parser_isCompleted, 0, 0, _IS_BOOL, 0)
ZEND_END_ARG_INFO()

static PHP_METHOD(Swow_Http_Parser, isCompleted)
{
    SWOW_HTTP_PARSER_GETTER(s_parser, parser);

    ZEND_PARSE_PARAMETERS_NONE();

    RETURN_BOOL(cat_http_parser_is_completed(parser));
}

#define arginfo_class_Swow_Http_Parser_shouldKeepAlive arginfo_class_Swow_Http_Parser_isCompleted

static PHP_METHOD(Swow_Http_Parser, shouldKeepAlive)
{
    SWOW_HTTP_PARSER_GETTER(s_parser, parser);

    ZEND_PARSE_PARAMETERS_NONE();

    RETURN_BOOL(parser->keep_alive);
}

#define arginfo_class_Swow_Http_Parser_getMethod arginfo_class_Swow_Http_Parser_getEventName

static PHP_METHOD(Swow_Http_Parser, getMethod)
{
    SWOW_HTTP_PARSER_GETTER(s_parser, parser);

    ZEND_PARSE_PARAMETERS_NONE();

    RETURN_STRING(cat_http_parser_get_method_name(parser));
}

#define arginfo_class_Swow_Http_Parser_getMajorVersion arginfo_class_Swow_Http_Parser_getType

static PHP_METHOD(Swow_Http_Parser, getMajorVersion)
{
    SWOW_HTTP_PARSER_GETTER(s_parser, parser);

    ZEND_PARSE_PARAMETERS_NONE();

    RETURN_LONG(cat_http_parser_get_major_version(parser));
}

#define arginfo_class_Swow_Http_Parser_getMinorVersion arginfo_class_Swow_Http_Parser_getType

static PHP_METHOD(Swow_Http_Parser, getMinorVersion)
{
    SWOW_HTTP_PARSER_GETTER(s_parser, parser);

    ZEND_PARSE_PARAMETERS_NONE();

    RETURN_LONG(cat_http_parser_get_minor_version(parser));
}

#define arginfo_class_Swow_Http_Parser_getProtocolVersion arginfo_class_Swow_Http_Parser_getEventName

static PHP_METHOD(Swow_Http_Parser, getProtocolVersion)
{
    SWOW_HTTP_PARSER_GETTER(s_parser, parser);

    ZEND_PARSE_PARAMETERS_NONE();

    RETURN_STRING(cat_http_parser_get_protocol_version(parser));
}

#define arginfo_class_Swow_Http_Parser_getStatusCode arginfo_class_Swow_Http_Parser_getType

static PHP_METHOD(Swow_Http_Parser, getStatusCode)
{
    SWOW_HTTP_PARSER_GETTER(s_parser, parser);

    ZEND_PARSE_PARAMETERS_NONE();

    RETURN_LONG(cat_http_parser_get_status_code(parser));
}

#define arginfo_class_Swow_Http_Parser_getReasonPhrase arginfo_class_Swow_Http_Parser_getEventName

static PHP_METHOD(Swow_Http_Parser, getReasonPhrase)
{
    SWOW_HTTP_PARSER_GETTER(s_parser, parser);

    ZEND_PARSE_PARAMETERS_NONE();

    RETURN_STRING(cat_http_parser_get_reason_phrase(parser));
}

#define arginfo_class_Swow_Http_Parser_getContentLength arginfo_class_Swow_Http_Parser_getType

static PHP_METHOD(Swow_Http_Parser, getContentLength)
{
    SWOW_HTTP_PARSER_GETTER(s_parser, parser);

    ZEND_PARSE_PARAMETERS_NONE();

    RETURN_LONG(cat_http_parser_get_content_length(parser));
}

#define arginfo_class_Swow_Http_Parser_getCurrentChunkLength arginfo_class_Swow_Http_Parser_getType

static PHP_METHOD(Swow_Http_Parser, getCurrentChunkLength)
{
    SWOW_HTTP_PARSER_GETTER(s_parser, parser);

    ZEND_PARSE_PARAMETERS_NONE();

    RETURN_LONG(cat_http_parser_get_current_chunk_length(parser));
}

#define arginfo_class_Swow_Http_Parser_isChunked arginfo_class_Swow_Http_Parser_isCompleted

static PHP_METHOD(Swow_Http_Parser, isChunked)
{
    SWOW_HTTP_PARSER_GETTER(s_parser, parser);

    ZEND_PARSE_PARAMETERS_NONE();

    RETURN_BOOL(cat_http_parser_is_chunked(parser));
}

#define arginfo_class_Swow_Http_Parser_isMultipart arginfo_class_Swow_Http_Parser_isCompleted

static PHP_METHOD(Swow_Http_Parser, isMultipart)
{
    SWOW_HTTP_PARSER_GETTER(s_parser, parser);

    ZEND_PARSE_PARAMETERS_NONE();

    RETURN_BOOL(cat_http_parser_is_multipart(parser));
}

#define arginfo_class_Swow_Http_Parser_isUpgrade arginfo_class_Swow_Http_Parser_isCompleted

static PHP_METHOD(Swow_Http_Parser, isUpgrade)
{
    SWOW_HTTP_PARSER_GETTER(s_parser, parser);

    ZEND_PARSE_PARAMETERS_NONE();

    RETURN_BOOL(cat_http_parser_is_upgrade(parser));
}

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Swow_Http_Parser_finish, 0, 0, IS_STATIC, 0)
ZEND_END_ARG_INFO()

static PHP_METHOD(Swow_Http_Parser, finish)
{
    SWOW_HTTP_PARSER_GETTER(s_parser, parser);
    cat_bool_t ret;

    ZEND_PARSE_PARAMETERS_NONE();

    ret = cat_http_parser_finish(parser);
    s_parser->data_offset = 0;

    if (UNEXPECTED(!ret)) {
        swow_throw_exception_with_last(swow_http_parser_exception_ce);
        RETURN_THROWS();
    }

    RETURN_THIS();
}

#define arginfo_class_Swow_Http_Parser_reset arginfo_class_Swow_Http_Parser_finish

static PHP_METHOD(Swow_Http_Parser, reset)
{
    SWOW_HTTP_PARSER_GETTER(s_parser, parser);

    ZEND_PARSE_PARAMETERS_NONE();

    cat_http_parser_reset(parser);
    s_parser->data_offset = 0;

    RETURN_THIS();
}

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Swow_Http_Parser_getEventNameFor, 0, 1, IS_STRING, 0)
    ZEND_ARG_TYPE_INFO(0, event, IS_LONG, 0)
ZEND_END_ARG_INFO()

static cat_bool_t swow_http_parser_event_is_valid(zend_long event)
{
    switch (event) {
#define SWOW_HTTP_PARSER_EVENT_CASE(name, unused) case CAT_HTTP_PARSER_EVENT_##name:
        CAT_HTTP_PARSER_EVENT_MAP(SWOW_HTTP_PARSER_EVENT_CASE)
        CAT_HTTP_PARSER_INTERNAL_EVENT_MAP(SWOW_HTTP_PARSER_EVENT_CASE)
#undef SWOW_HTTP_PARSER_EVENT_CASE
            return cat_true;
        default:
            return cat_false;
    }
}

static PHP_METHOD(Swow_Http_Parser, getEventNameFor)
{
    zend_long event;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_LONG(event)
    ZEND_PARSE_PARAMETERS_END();

    if (unlikely(!swow_http_parser_event_is_valid(event))) {
        zend_value_error("Invalid HTTP parser event " ZEND_LONG_FMT, event);
        RETURN_THROWS();
    }

    // TODO: interned strings?
    RETURN_STRING(cat_http_parser_event_get_name(event));
}

static const zend_function_entry swow_http_parser_methods[] = {
    PHP_ME(Swow_Http_Parser, getType,               arginfo_class_Swow_Http_Parser_getType,               ZEND_ACC_PUBLIC)
    PHP_ME(Swow_Http_Parser, setType,               arginfo_class_Swow_Http_Parser_setType,               ZEND_ACC_PUBLIC)
    PHP_ME(Swow_Http_Parser, getEvents,             arginfo_class_Swow_Http_Parser_getEvents,             ZEND_ACC_PUBLIC)
    PHP_ME(Swow_Http_Parser, setEvents,             arginfo_class_Swow_Http_Parser_setEvents,             ZEND_ACC_PUBLIC)
    PHP_ME(Swow_Http_Parser, execute,               arginfo_class_Swow_Http_Parser_execute,               ZEND_ACC_PUBLIC)
    PHP_ME(Swow_Http_Parser, getEvent,              arginfo_class_Swow_Http_Parser_getEvent,              ZEND_ACC_PUBLIC)
    PHP_ME(Swow_Http_Parser, getEventName,          arginfo_class_Swow_Http_Parser_getEventName,          ZEND_ACC_PUBLIC)
    PHP_ME(Swow_Http_Parser, getPreviousEvent,      arginfo_class_Swow_Http_Parser_getPreviousEvent,      ZEND_ACC_PUBLIC)
    PHP_ME(Swow_Http_Parser, getPreviousEventName,  arginfo_class_Swow_Http_Parser_getPreviousEventName,  ZEND_ACC_PUBLIC)
    PHP_ME(Swow_Http_Parser, getDataOffset,         arginfo_class_Swow_Http_Parser_getDataOffset,         ZEND_ACC_PUBLIC)
    PHP_ME(Swow_Http_Parser, getDataLength,         arginfo_class_Swow_Http_Parser_getDataLength,         ZEND_ACC_PUBLIC)
    PHP_ME(Swow_Http_Parser, getParsedLength,       arginfo_class_Swow_Http_Parser_getParsedLength,       ZEND_ACC_PUBLIC)
    PHP_ME(Swow_Http_Parser, isCompleted,           arginfo_class_Swow_Http_Parser_isCompleted,           ZEND_ACC_PUBLIC)
    PHP_ME(Swow_Http_Parser, shouldKeepAlive,       arginfo_class_Swow_Http_Parser_shouldKeepAlive,       ZEND_ACC_PUBLIC)
    PHP_ME(Swow_Http_Parser, getMethod,             arginfo_class_Swow_Http_Parser_getMethod,             ZEND_ACC_PUBLIC)
    PHP_ME(Swow_Http_Parser, getMajorVersion,       arginfo_class_Swow_Http_Parser_getMajorVersion,       ZEND_ACC_PUBLIC)
    PHP_ME(Swow_Http_Parser, getMinorVersion,       arginfo_class_Swow_Http_Parser_getMinorVersion,       ZEND_ACC_PUBLIC)
    PHP_ME(Swow_Http_Parser, getProtocolVersion,    arginfo_class_Swow_Http_Parser_getProtocolVersion,    ZEND_ACC_PUBLIC)
    PHP_ME(Swow_Http_Parser, getStatusCode,         arginfo_class_Swow_Http_Parser_getStatusCode,         ZEND_ACC_PUBLIC)
    PHP_ME(Swow_Http_Parser, getReasonPhrase,       arginfo_class_Swow_Http_Parser_getReasonPhrase,       ZEND_ACC_PUBLIC)
    PHP_ME(Swow_Http_Parser, getContentLength,      arginfo_class_Swow_Http_Parser_getContentLength,      ZEND_ACC_PUBLIC)
    PHP_ME(Swow_Http_Parser, getCurrentChunkLength, arginfo_class_Swow_Http_Parser_getCurrentChunkLength, ZEND_ACC_PUBLIC)
    PHP_ME(Swow_Http_Parser, isChunked,             arginfo_class_Swow_Http_Parser_isChunked,             ZEND_ACC_PUBLIC)
    PHP_ME(Swow_Http_Parser, isMultipart,           arginfo_class_Swow_Http_Parser_isMultipart,           ZEND_ACC_PUBLIC)
    PHP_ME(Swow_Http_Parser, isUpgrade,             arginfo_class_Swow_Http_Parser_isUpgrade,             ZEND_ACC_PUBLIC)
    PHP_ME(Swow_Http_Parser, finish,                arginfo_class_Swow_Http_Parser_finish,                ZEND_ACC_PUBLIC)
    PHP_ME(Swow_Http_Parser, reset,                 arginfo_class_Swow_Http_Parser_reset,                 ZEND_ACC_PUBLIC)
    /* static */
    PHP_ME(Swow_Http_Parser, getEventNameFor,       arginfo_class_Swow_Http_Parser_getEventNameFor,       ZEND_ACC_PUBLIC | ZEND_ACC_STATIC)
    PHP_FE_END
};

/* A header line, a request line or a status line must never smuggle CR or LF:
 * the packed message would split into a second one. */
static zend_always_inline bool swow_http_has_crlf(const char *data, size_t length)
{
    return memchr(data, '\r', length) != NULL || memchr(data, '\n', length) != NULL;
}

#define SWOW_HTTP_CHECK_LINE_ARG(arg_num, name, data, length) do { \
    if (UNEXPECTED(swow_http_has_crlf((data), (length)))) { \
        zend_argument_value_error((arg_num), "%s must not contain a CR or LF character", (name)); \
        RETURN_THROWS(); \
    } \
} while (0)

/* Append one header line. The value is materialized once here, so the size of
 * the message never depends on how often a Stringable is converted. */
static zend_always_inline bool swow_http_append_header(smart_str *buf, zend_string *header_name, zval *z_header_value, uint32_t arg_num)
{
    zend_string *header_value, *tmp_header_value;

    if (Z_ISNULL_P(z_header_value)) {
        return true;
    }

    header_value = zval_get_tmp_string(z_header_value, &tmp_header_value);
    if (UNEXPECTED(swow_http_has_crlf(ZSTR_VAL(header_name), ZSTR_LEN(header_name)) ||
                   swow_http_has_crlf(ZSTR_VAL(header_value), ZSTR_LEN(header_value)))) {
        zend_tmp_string_release(tmp_header_value);
        zend_argument_value_error(arg_num, "Header names and values must not contain a CR or LF character");
        return false;
    }
    smart_str_append(buf, header_name);
    smart_str_appendl(buf, ": ", 2);
    smart_str_append(buf, header_value);
    smart_str_appendl(buf, "\r\n", 2);
    zend_tmp_string_release(tmp_header_value);

    return true;
}

static zend_always_inline bool swow_http_append_headers(smart_str *buf, HashTable *headers, uint32_t arg_num)
{
    zend_string *header_name;
    zval *z_header_value;

    ZEND_HASH_FOREACH_STR_KEY_VAL(headers, header_name, z_header_value) {
        if (UNEXPECTED(header_name == NULL)) {
            continue;
        }
        if (Z_TYPE_P(z_header_value) != IS_ARRAY) {
            if (UNEXPECTED(!swow_http_append_header(buf, header_name, z_header_value, arg_num))) {
                return false;
            }
        } else {
            ZEND_HASH_FOREACH_VAL(Z_ARR_P(z_header_value), z_header_value) {
                if (UNEXPECTED(!swow_http_append_header(buf, header_name, z_header_value, arg_num))) {
                    return false;
                }
            } ZEND_HASH_FOREACH_END();
        }
    } ZEND_HASH_FOREACH_END();

    return true;
}

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Swow_Http_Http_packRequest, 0, 2, IS_STRING, 0)
    ZEND_ARG_TYPE_INFO(0, method, IS_STRING, 0)
    ZEND_ARG_OBJ_TYPE_MASK(0, uri, Stringable, MAY_BE_STRING, NULL)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, headers, IS_ARRAY, 0, "[]")
    ZEND_ARG_OBJ_TYPE_MASK(0, body, Stringable, MAY_BE_STRING, "\'\'")
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, protocolVersion, IS_STRING, 0, "Swow\\Http\\Http::DEFAULT_PROTOCOL_VERSION")
ZEND_END_ARG_INFO()

static PHP_METHOD(Swow_Http_Http, packRequest)
{
    /* arguments */
    zend_string *method;
    zend_string *uri;
    HashTable *headers = (HashTable *) &zend_empty_array;
    zend_string *body = zend_empty_string;
    // TODO: use zend_string
    char *protocol_version = (char *) "1.1";
    size_t protocol_version_length = CAT_STRLEN("1.1");
    /* pack */
    smart_str buf = { 0 };

    ZEND_PARSE_PARAMETERS_START(2, 5)
        Z_PARAM_STR(method)
        SWOW_PARAM_STRINGABLE_EXPECT_BUFFER_FOR_READING(uri)
        Z_PARAM_OPTIONAL
        Z_PARAM_ARRAY_HT(headers)
        SWOW_PARAM_STRINGABLE_EXPECT_BUFFER_FOR_READING(body)
        Z_PARAM_STRING(protocol_version, protocol_version_length)
    ZEND_PARSE_PARAMETERS_END();

    SWOW_HTTP_CHECK_LINE_ARG(1, "method", ZSTR_VAL(method), ZSTR_LEN(method));
    SWOW_HTTP_CHECK_LINE_ARG(2, "uri", ZSTR_VAL(uri), ZSTR_LEN(uri));
    SWOW_HTTP_CHECK_LINE_ARG(5, "protocolVersion", protocol_version, protocol_version_length);

    smart_str_appendl(&buf, ZSTR_VAL(method), ZSTR_LEN(method));
    smart_str_appendl(&buf, " ", 1);
    smart_str_appendl(&buf, ZSTR_VAL(uri), ZSTR_LEN(uri));
    smart_str_appendl(&buf, " HTTP/", sizeof(" HTTP/") - 1);
    smart_str_appendl(&buf, protocol_version, protocol_version_length);
    smart_str_appendl(&buf, "\r\n", 2);

    if (UNEXPECTED(!swow_http_append_headers(&buf, headers, 3))) {
        smart_str_free(&buf);
        RETURN_THROWS();
    }
    smart_str_appendl(&buf, "\r\n", 2);
    if (ZSTR_LEN(body) > 0) {
        smart_str_appendl(&buf, ZSTR_VAL(body), ZSTR_LEN(body));
    }
    smart_str_0(&buf);

    RETURN_STR(smart_str_extract(&buf));
}

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_class_Swow_Http_Http_packResponse, 0, 1, IS_STRING, 0)
    ZEND_ARG_TYPE_INFO(0, statusCode, IS_LONG, 0)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, reasonPhrase, IS_STRING, 0, "\'\'")
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, headers, IS_ARRAY, 0, "[]")
    ZEND_ARG_OBJ_TYPE_MASK(0, body, Stringable, MAY_BE_STRING, "\'\'")
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, protocolVersion, IS_STRING, 0, "Swow\\Http\\Http::DEFAULT_PROTOCOL_VERSION")
ZEND_END_ARG_INFO()

static PHP_METHOD(Swow_Http_Http, packResponse)
{
    /* arguments */
    zend_long status_code;
    char status_code_buffer[MAX_LENGTH_OF_LONG + 1];
    char *status_code_string, *status_code_string_eof;
    size_t status_code_length;
    char *reason_phrase = NULL;
    size_t reason_phrase_length = 0;
    HashTable *headers = (HashTable *) &zend_empty_array;
    zend_string *body = zend_empty_string;
    // TODO: use zend_string
    char *protocol_version = (char *) "1.1";
    size_t protocol_version_length = CAT_STRLEN("1.1");
    /* pack */
    smart_str buf = { 0 };

    ZEND_PARSE_PARAMETERS_START(1, 5)
        Z_PARAM_LONG(status_code)
        Z_PARAM_OPTIONAL
        Z_PARAM_STRING(reason_phrase, reason_phrase_length)
        Z_PARAM_ARRAY_HT(headers)
        SWOW_PARAM_STRINGABLE_EXPECT_BUFFER_FOR_READING(body)
        Z_PARAM_STRING(protocol_version, protocol_version_length)
    ZEND_PARSE_PARAMETERS_END();

    status_code_string_eof = status_code_buffer + sizeof(status_code_buffer) - 1;
    status_code_string = zend_print_long_to_buf(status_code_string_eof, status_code);
    status_code_length = status_code_string_eof - status_code_string;
    if (reason_phrase_length == 0) {
        reason_phrase = (char *) cat_http_status_get_reason(status_code);
        reason_phrase_length = strlen(reason_phrase);
    }

    if (reason_phrase != NULL) {
        SWOW_HTTP_CHECK_LINE_ARG(2, "reasonPhrase", reason_phrase, reason_phrase_length);
    }
    SWOW_HTTP_CHECK_LINE_ARG(5, "protocolVersion", protocol_version, protocol_version_length);

    smart_str_appendl(&buf, "HTTP/", sizeof("HTTP/") - 1);
    smart_str_appendl(&buf, protocol_version, protocol_version_length);
    smart_str_appendl(&buf, " ", 1);
    smart_str_appendl(&buf, status_code_string, status_code_length);
    smart_str_appendl(&buf, " ", 1);
    smart_str_appendl(&buf, reason_phrase, reason_phrase_length);
    smart_str_appendl(&buf, "\r\n", 2);

    if (UNEXPECTED(!swow_http_append_headers(&buf, headers, 3))) {
        smart_str_free(&buf);
        RETURN_THROWS();
    }
    smart_str_appendl(&buf, "\r\n", 2);
    if (ZSTR_LEN(body) > 0) {
        smart_str_appendl(&buf, ZSTR_VAL(body), ZSTR_LEN(body));
    }
    smart_str_0(&buf);

    RETURN_STR(smart_str_extract(&buf));
}

static const zend_function_entry swow_http_http_methods[] = {
    PHP_ME(Swow_Http_Http, packRequest,  arginfo_class_Swow_Http_Http_packRequest,  ZEND_ACC_PUBLIC | ZEND_ACC_STATIC)
    PHP_ME(Swow_Http_Http, packResponse, arginfo_class_Swow_Http_Http_packResponse, ZEND_ACC_PUBLIC | ZEND_ACC_STATIC)
    PHP_FE_END
};

zend_result swow_http_module_init(INIT_FUNC_ARGS)
{
    if (!cat_http_module_init()) {
        return FAILURE;
    }

    /* Http */
    swow_http_http_ce = swow_register_internal_class(
        "Swow\\Http\\Http", NULL, swow_http_http_methods,
        NULL, NULL, cat_false, cat_false,
        swow_create_object_deny, NULL, 0
    );
    zend_declare_class_constant_stringl(swow_http_http_ce, ZEND_STRL("DEFAULT_PROTOCOL_VERSION"), ZEND_STRL("1.1"));

    /* Status */
    swow_http_status_ce = swow_register_internal_class(
        "Swow\\Http\\Status", NULL, swow_http_status_methods,
        NULL, NULL, cat_false, cat_false,
        swow_create_object_deny, NULL, 0
    );
#define SWOW_HTTP_STATUS_GEN(name, value, unused)  zend_declare_class_constant_long(swow_http_status_ce, ZEND_STRL(#name), value);
    CAT_HTTP_STATUS_MAP(SWOW_HTTP_STATUS_GEN)
#undef SWOW_HTTP_STATUS_GEN

    /* Parser */
    swow_http_parser_ce = swow_register_internal_class(
        "Swow\\Http\\Parser", NULL, swow_http_parser_methods,
        &swow_http_parser_handlers, NULL,
        cat_false, cat_false,
        swow_http_parser_create_object, NULL,
        offsetof(swow_http_parser_t, std)
    );
    zend_declare_class_constant_long(swow_http_parser_ce, ZEND_STRL("TYPE_BOTH"), CAT_HTTP_PARSER_TYPE_BOTH);
    zend_declare_class_constant_long(swow_http_parser_ce, ZEND_STRL("TYPE_REQUEST"), CAT_HTTP_PARSER_TYPE_REQUEST);
    zend_declare_class_constant_long(swow_http_parser_ce, ZEND_STRL("TYPE_RESPONSE"), CAT_HTTP_PARSER_TYPE_RESPONSE);
    zend_declare_class_constant_long(swow_http_parser_ce, ZEND_STRL("EVENT_FLAG_NONE"), CAT_HTTP_PARSER_EVENT_FLAG_NONE);
    zend_declare_class_constant_long(swow_http_parser_ce, ZEND_STRL("EVENT_FLAG_LINE"), CAT_HTTP_PARSER_EVENT_FLAG_LINE);
    zend_declare_class_constant_long(swow_http_parser_ce, ZEND_STRL("EVENT_FLAG_DATA"), CAT_HTTP_PARSER_EVENT_FLAG_DATA);
#define SWOW_HTTP_PARSER_EVENT_GEN(name, value) zend_declare_class_constant_long(swow_http_parser_ce, ZEND_STRL("EVENT_" #name), value);
    CAT_HTTP_PARSER_EVENT_MAP(SWOW_HTTP_PARSER_EVENT_GEN)
#undef SWOW_HTTP_PARSER_EVENT_GEN
    zend_declare_class_constant_long(swow_http_parser_ce, ZEND_STRL("EVENTS_NONE"), CAT_HTTP_PARSER_EVENTS_NONE);
    zend_declare_class_constant_long(swow_http_parser_ce, ZEND_STRL("EVENTS_ALL"), CAT_HTTP_PARSER_EVENTS_ALL);
    /* Parser\\Exception */
    swow_http_parser_exception_ce = swow_register_internal_class(
        "Swow\\Http\\ParserException", swow_exception_ce, NULL, NULL, NULL, cat_true, cat_true, NULL, NULL, 0
    );

#define SWOW_HTTP_PARSER_ERRNO_GEN(code, name, string) do { \
    zend_declare_class_constant_long(swow_errno_ce, ZEND_STRL("EHP_" #name), CAT_EHP_##name); \
} while (0);
    CAT_HTTP_PARSER_ERRNO_MAP(SWOW_HTTP_PARSER_ERRNO_GEN)
#undef SWOW_HTTP_PARSER_ERRNO_GEN

    return SUCCESS;
}
