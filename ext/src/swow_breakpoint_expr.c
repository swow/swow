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
 * Breakpoint conditions and log templates.
 *
 * They are evaluated on the hitting coroutine, inside a VM handler, possibly
 * on a hot path of a production service. The language is therefore read-only
 * and never runs user code: no function calls, no magic methods (__get,
 * __toString, __debugInfo), no ArrayAccess, no object comparison other than
 * identity. Anything outside of that is an evaluation error, which the engine
 * reports instead of hitting.
 *
 *   expr    := or
 *   or      := and ("||" and)*
 *   and     := not ("&&" not)*
 *   not     := "!" not | compare
 *   compare := primary (("==" | "!=" | "===" | "!==" | "<" | "<=" | ">" | ">=") primary)?
 *   primary := literal | path | "(" expr ")"
 *   path    := "$" name ("->" name | "[" (int | string) "]")*
 *   literal := int | float | 'string' | "string" | true | false | null
 *
 * Example: $order->total >= 100 && $order->items[0]['sku'] === 'A1'
 */

#include "swow_breakpoint.h"

typedef enum swow_bp_node_kind_e {
    SWOW_BP_NODE_LITERAL,
    SWOW_BP_NODE_VARIABLE,
    SWOW_BP_NODE_PROPERTY,
    SWOW_BP_NODE_DIMENSION,
    SWOW_BP_NODE_NOT,
    SWOW_BP_NODE_AND,
    SWOW_BP_NODE_OR,
    SWOW_BP_NODE_COMPARE,
} swow_bp_node_kind_t;

typedef enum swow_bp_compare_e {
    SWOW_BP_CMP_EQUAL,
    SWOW_BP_CMP_NOT_EQUAL,
    SWOW_BP_CMP_IDENTICAL,
    SWOW_BP_CMP_NOT_IDENTICAL,
    SWOW_BP_CMP_LESS,
    SWOW_BP_CMP_LESS_OR_EQUAL,
    SWOW_BP_CMP_GREATER,
    SWOW_BP_CMP_GREATER_OR_EQUAL,
} swow_bp_compare_t;

typedef struct swow_bp_node_s swow_bp_node_t;

struct swow_bp_node_s {
    swow_bp_node_kind_t kind;
    swow_bp_compare_t compare;
    zval value;            /* literal, variable/property name, dimension key */
    swow_bp_node_t *left;  /* operand, or base of a property/dimension */
    swow_bp_node_t *right;
};

struct swow_bp_expr_s {
    swow_bp_node_t *root;
};

typedef struct swow_bp_template_part_s {
    zend_string *text;      /* literal text, or NULL */
    swow_bp_node_t *node;   /* placeholder, or NULL */
} swow_bp_template_part_t;

struct swow_bp_template_s {
    uint32_t count;
    swow_bp_template_part_t parts[1];
};

#define SWOW_BP_LOG_MESSAGE_MAX  4096
#define SWOW_BP_FORMAT_STRING_MAX 512
#define SWOW_BP_FORMAT_ITEMS_MAX 16
#define SWOW_BP_FORMAT_DEPTH_MAX 2

/* {{{ parser */

typedef struct swow_bp_parser_s {
    const char *p;
    const char *end;
    zend_string *error;
} swow_bp_parser_t;

static void swow_bp_node_free(swow_bp_node_t *node)
{
    if (node == NULL) {
        return;
    }
    swow_bp_node_free(node->left);
    swow_bp_node_free(node->right);
    zval_ptr_dtor(&node->value);
    efree(node);
}

static swow_bp_node_t *swow_bp_node_new(swow_bp_node_kind_t kind)
{
    swow_bp_node_t *node = ecalloc(1, sizeof(*node));
    node->kind = kind;
    ZVAL_UNDEF(&node->value);
    return node;
}

static void swow_bp_parser_skip_spaces(swow_bp_parser_t *parser)
{
    while (parser->p < parser->end && (*parser->p == ' ' || *parser->p == '\t' || *parser->p == '\n' || *parser->p == '\r')) {
        parser->p++;
    }
}

static bool swow_bp_parser_accept(swow_bp_parser_t *parser, const char *token)
{
    size_t length = strlen(token);
    swow_bp_parser_skip_spaces(parser);
    if ((size_t) (parser->end - parser->p) >= length && memcmp(parser->p, token, length) == 0) {
        parser->p += length;
        return true;
    }
    return false;
}

static swow_bp_node_t *swow_bp_parser_fail(swow_bp_parser_t *parser, const char *message)
{
    if (parser->error == NULL) {
        parser->error = zend_strpprintf(0, "%s at offset %d", message, (int) (parser->end - parser->p));
    }
    return NULL;
}

static bool swow_bp_is_name_char(char c, bool first)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || (unsigned char) c >= 0x80 ||
           (!first && c >= '0' && c <= '9');
}

static zend_string *swow_bp_parser_name(swow_bp_parser_t *parser)
{
    const char *start = parser->p;
    if (parser->p >= parser->end || !swow_bp_is_name_char(*parser->p, true)) {
        return NULL;
    }
    while (parser->p < parser->end && swow_bp_is_name_char(*parser->p, false)) {
        parser->p++;
    }
    return zend_string_init(start, parser->p - start, 0);
}

static bool swow_bp_parser_string(swow_bp_parser_t *parser, zval *value)
{
    char quote = *parser->p++;
    smart_str str = {0};
    while (parser->p < parser->end && *parser->p != quote) {
        char c = *parser->p++;
        if (c == '\\' && parser->p < parser->end) {
            char next = *parser->p++;
            switch (next) {
                case 'n': c = quote == '"' ? '\n' : 0; break;
                case 't': c = quote == '"' ? '\t' : 0; break;
                case '\\': c = '\\'; break;
                default:
                    if (next == quote) {
                        c = next;
                    } else {
                        c = 0;
                    }
            }
            if (c == 0) {
                smart_str_appendc(&str, '\\');
                c = next;
            }
        }
        smart_str_appendc(&str, c);
    }
    if (parser->p >= parser->end) {
        smart_str_free(&str);
        return false;
    }
    parser->p++;
    smart_str_0(&str);
    if (str.s == NULL) {
        ZVAL_EMPTY_STRING(value);
    } else {
        ZVAL_STR(value, str.s);
    }
    return true;
}

static bool swow_bp_parser_number(swow_bp_parser_t *parser, zval *value)
{
    const char *start = parser->p;
    if (*parser->p == '-') {
        parser->p++;
    }
    while (parser->p < parser->end && ((*parser->p >= '0' && *parser->p <= '9') || *parser->p == '.' || *parser->p == 'e' || *parser->p == 'E')) {
        parser->p++;
    }
    zend_long lval;
    double dval;
    uint8_t type = is_numeric_string(start, parser->p - start, &lval, &dval, false);
    if (type == IS_LONG) {
        ZVAL_LONG(value, lval);
    } else if (type == IS_DOUBLE) {
        ZVAL_DOUBLE(value, dval);
    } else {
        return false;
    }
    return true;
}

static swow_bp_node_t *swow_bp_parse_or(swow_bp_parser_t *parser);

static swow_bp_node_t *swow_bp_parse_path(swow_bp_parser_t *parser)
{
    parser->p++; /* '$' */
    zend_string *name = swow_bp_parser_name(parser);
    if (name == NULL) {
        return swow_bp_parser_fail(parser, "variable name expected");
    }
    swow_bp_node_t *node = swow_bp_node_new(SWOW_BP_NODE_VARIABLE);
    ZVAL_STR(&node->value, name);
    while (true) {
        if (swow_bp_parser_accept(parser, "->")) {
            swow_bp_parser_skip_spaces(parser);
            name = swow_bp_parser_name(parser);
            if (name == NULL) {
                swow_bp_node_free(node);
                return swow_bp_parser_fail(parser, "property name expected");
            }
            swow_bp_node_t *property = swow_bp_node_new(SWOW_BP_NODE_PROPERTY);
            ZVAL_STR(&property->value, name);
            property->left = node;
            node = property;
        } else if (swow_bp_parser_accept(parser, "[")) {
            swow_bp_node_t *dimension = swow_bp_node_new(SWOW_BP_NODE_DIMENSION);
            dimension->left = node;
            node = dimension;
            swow_bp_parser_skip_spaces(parser);
            bool ok = parser->p < parser->end && (
                ((*parser->p == '\'' || *parser->p == '"') && swow_bp_parser_string(parser, &dimension->value)) ||
                (((*parser->p >= '0' && *parser->p <= '9') || *parser->p == '-') && swow_bp_parser_number(parser, &dimension->value) && Z_TYPE(dimension->value) == IS_LONG));
            if (!ok || !swow_bp_parser_accept(parser, "]")) {
                swow_bp_node_free(node);
                return swow_bp_parser_fail(parser, "integer or string offset expected");
            }
        } else {
            return node;
        }
    }
}

static swow_bp_node_t *swow_bp_parse_primary(swow_bp_parser_t *parser)
{
    swow_bp_parser_skip_spaces(parser);
    if (parser->p >= parser->end) {
        return swow_bp_parser_fail(parser, "unexpected end of expression");
    }
    char c = *parser->p;
    if (c == '(') {
        parser->p++;
        swow_bp_node_t *node = swow_bp_parse_or(parser);
        if (node == NULL) {
            return NULL;
        }
        if (!swow_bp_parser_accept(parser, ")")) {
            swow_bp_node_free(node);
            return swow_bp_parser_fail(parser, "')' expected");
        }
        return node;
    }
    if (c == '$') {
        return swow_bp_parse_path(parser);
    }
    swow_bp_node_t *node = swow_bp_node_new(SWOW_BP_NODE_LITERAL);
    if (c == '\'' || c == '"') {
        if (!swow_bp_parser_string(parser, &node->value)) {
            swow_bp_node_free(node);
            return swow_bp_parser_fail(parser, "unterminated string");
        }
        return node;
    }
    if ((c >= '0' && c <= '9') || c == '-') {
        if (!swow_bp_parser_number(parser, &node->value)) {
            swow_bp_node_free(node);
            return swow_bp_parser_fail(parser, "invalid number");
        }
        return node;
    }
    zend_string *name = swow_bp_parser_name(parser);
    if (name != NULL) {
        if (zend_string_equals_literal_ci(name, "true")) {
            ZVAL_TRUE(&node->value);
        } else if (zend_string_equals_literal_ci(name, "false")) {
            ZVAL_FALSE(&node->value);
        } else if (zend_string_equals_literal_ci(name, "null")) {
            ZVAL_NULL(&node->value);
        } else {
            zend_string_release(name);
            swow_bp_node_free(node);
            return swow_bp_parser_fail(parser, "function calls and constants are not allowed");
        }
        zend_string_release(name);
        return node;
    }
    swow_bp_node_free(node);
    return swow_bp_parser_fail(parser, "unexpected character");
}

static swow_bp_node_t *swow_bp_parse_compare(swow_bp_parser_t *parser)
{
    static const struct { const char *token; swow_bp_compare_t compare; } operators[] = {
        { "===", SWOW_BP_CMP_IDENTICAL }, { "!==", SWOW_BP_CMP_NOT_IDENTICAL },
        { "==", SWOW_BP_CMP_EQUAL }, { "!=", SWOW_BP_CMP_NOT_EQUAL },
        { "<=", SWOW_BP_CMP_LESS_OR_EQUAL }, { ">=", SWOW_BP_CMP_GREATER_OR_EQUAL },
        { "<", SWOW_BP_CMP_LESS }, { ">", SWOW_BP_CMP_GREATER },
    };
    swow_bp_node_t *left = swow_bp_parse_primary(parser);
    if (left == NULL) {
        return NULL;
    }
    for (size_t i = 0; i < CAT_ARRAY_SIZE(operators); i++) {
        if (swow_bp_parser_accept(parser, operators[i].token)) {
            swow_bp_node_t *right = swow_bp_parse_primary(parser);
            if (right == NULL) {
                swow_bp_node_free(left);
                return NULL;
            }
            swow_bp_node_t *node = swow_bp_node_new(SWOW_BP_NODE_COMPARE);
            node->compare = operators[i].compare;
            node->left = left;
            node->right = right;
            return node;
        }
    }
    return left;
}

static swow_bp_node_t *swow_bp_parse_not(swow_bp_parser_t *parser)
{
    swow_bp_parser_skip_spaces(parser);
    if (parser->p + 1 <= parser->end && *parser->p == '!' && (parser->p + 1 == parser->end || parser->p[1] != '=')) {
        parser->p++;
        swow_bp_node_t *operand = swow_bp_parse_not(parser);
        if (operand == NULL) {
            return NULL;
        }
        swow_bp_node_t *node = swow_bp_node_new(SWOW_BP_NODE_NOT);
        node->left = operand;
        return node;
    }
    return swow_bp_parse_compare(parser);
}

static swow_bp_node_t *swow_bp_parse_binary(swow_bp_parser_t *parser, const char *token, swow_bp_node_kind_t kind, swow_bp_node_t *(*operand)(swow_bp_parser_t *))
{
    swow_bp_node_t *left = operand(parser);
    while (left != NULL && swow_bp_parser_accept(parser, token)) {
        swow_bp_node_t *right = operand(parser);
        if (right == NULL) {
            swow_bp_node_free(left);
            return NULL;
        }
        swow_bp_node_t *node = swow_bp_node_new(kind);
        node->left = left;
        node->right = right;
        left = node;
    }
    return left;
}

static swow_bp_node_t *swow_bp_parse_and(swow_bp_parser_t *parser)
{
    return swow_bp_parse_binary(parser, "&&", SWOW_BP_NODE_AND, swow_bp_parse_not);
}

static swow_bp_node_t *swow_bp_parse_or(swow_bp_parser_t *parser)
{
    return swow_bp_parse_binary(parser, "||", SWOW_BP_NODE_OR, swow_bp_parse_and);
}

static swow_bp_node_t *swow_bp_parse(const char *source, size_t length, zend_string **error)
{
    swow_bp_parser_t parser = { source, source + length, NULL };
    swow_bp_node_t *node = swow_bp_parse_or(&parser);
    if (node != NULL) {
        swow_bp_parser_skip_spaces(&parser);
        if (parser.p != parser.end) {
            swow_bp_node_free(node);
            node = swow_bp_parser_fail(&parser, "unexpected trailing input");
        }
    }
    if (node == NULL) {
        *error = parser.error != NULL ? parser.error : zend_string_init(ZEND_STRL("invalid expression"), 0);
    }
    return node;
}
/* }}} */

/* {{{ evaluator */

static zval *swow_bp_lookup_variable(zend_execute_data *execute_data, zend_string *name)
{
    if (zend_string_equals_literal(name, "this")) {
        return Z_TYPE(EX(This)) == IS_OBJECT ? &EX(This) : NULL;
    }
    const zend_op_array *op_array = &EX(func)->op_array;
    for (int i = 0; i < op_array->last_var; i++) {
        if (zend_string_equals(op_array->vars[i], name)) {
            zval *value = EX_VAR_NUM(i);
            return Z_TYPE_P(value) == IS_UNDEF ? NULL : value;
        }
    }
    if ((ZEND_CALL_INFO(execute_data) & ZEND_CALL_HAS_SYMBOL_TABLE) && EX(symbol_table) != NULL) {
        zval *value = zend_hash_find(EX(symbol_table), name);
        if (value != NULL && Z_TYPE_P(value) == IS_INDIRECT) {
            value = Z_INDIRECT_P(value);
        }
        if (value != NULL && Z_TYPE_P(value) != IS_UNDEF) {
            return value;
        }
    }
    return NULL;
}

/* Reads a property without calling __get or custom handlers. */
static zval *swow_bp_read_property(zend_object *object, zend_string *name)
{
    if (object->handlers->read_property != zend_std_read_property) {
        return NULL;
    }
    zend_property_info *info = zend_hash_find_ptr(&object->ce->properties_info, name);
    if (info != NULL && !(info->flags & ZEND_ACC_STATIC)
#ifdef ZEND_ACC_VIRTUAL
        && !(info->flags & ZEND_ACC_VIRTUAL)
#endif
    ) {
        zval *value = OBJ_PROP(object, info->offset);
        return Z_TYPE_P(value) == IS_UNDEF ? NULL : value;
    }
    if (object->properties != NULL) {
        zval *value = zend_hash_find(object->properties, name);
        if (value != NULL && Z_TYPE_P(value) == IS_INDIRECT) {
            value = Z_INDIRECT_P(value);
        }
        if (value != NULL && Z_TYPE_P(value) != IS_UNDEF) {
            return value;
        }
    }
    return NULL;
}

/* Returns a borrowed value or NULL with *error set. */
static zval *swow_bp_evaluate_value(const swow_bp_node_t *node, zend_execute_data *execute_data, zval *scratch, zend_string **error)
{
    zval *base, *value;
    switch (node->kind) {
        case SWOW_BP_NODE_LITERAL:
            return (zval *) &node->value;
        case SWOW_BP_NODE_VARIABLE:
            value = swow_bp_lookup_variable(execute_data, Z_STR(node->value));
            if (value == NULL) {
                *error = zend_strpprintf(0, "undefined variable $%s", Z_STRVAL(node->value));
                return NULL;
            }
            ZVAL_DEREF(value);
            return value;
        case SWOW_BP_NODE_PROPERTY:
            base = swow_bp_evaluate_value(node->left, execute_data, scratch, error);
            if (base == NULL) {
                return NULL;
            }
            if (Z_TYPE_P(base) != IS_OBJECT) {
                *error = zend_strpprintf(0, "property ->%s read on %s", Z_STRVAL(node->value), zend_zval_type_name(base));
                return NULL;
            }
            value = swow_bp_read_property(Z_OBJ_P(base), Z_STR(node->value));
            if (value == NULL) {
                *error = zend_strpprintf(0, "undefined or unreadable property %s->%s", ZSTR_VAL(Z_OBJCE_P(base)->name), Z_STRVAL(node->value));
                return NULL;
            }
            ZVAL_DEREF(value);
            return value;
        case SWOW_BP_NODE_DIMENSION:
            base = swow_bp_evaluate_value(node->left, execute_data, scratch, error);
            if (base == NULL) {
                return NULL;
            }
            if (Z_TYPE_P(base) != IS_ARRAY) {
                *error = zend_strpprintf(0, "offset read on %s", zend_zval_type_name(base));
                return NULL;
            }
            if (Z_TYPE(node->value) == IS_LONG) {
                value = zend_hash_index_find(Z_ARRVAL_P(base), Z_LVAL(node->value));
            } else {
                value = zend_symtable_find(Z_ARRVAL_P(base), Z_STR(node->value));
            }
            if (value == NULL) {
                *error = zend_string_init(ZEND_STRL("undefined array offset"), 0);
                return NULL;
            }
            ZVAL_DEREF(value);
            return value;
        default: {
            bool result;
            if (!swow_bp_expr_evaluate(&(swow_bp_expr_t) { (swow_bp_node_t *) node }, execute_data, &result, error)) {
                return NULL;
            }
            ZVAL_BOOL(scratch, result);
            return scratch;
        }
    }
}

static bool swow_bp_value_is_true(const zval *value)
{
    /* objects are true without consulting cast handlers */
    return Z_TYPE_P(value) == IS_OBJECT || zend_is_true((zval *) value);
}

static bool swow_bp_evaluate_node(const swow_bp_node_t *node, zend_execute_data *execute_data, bool *result, zend_string **error)
{
    bool left, right;
    zval scratch_left, scratch_right, *l, *r;

    switch (node->kind) {
        case SWOW_BP_NODE_NOT:
            if (!swow_bp_evaluate_node(node->left, execute_data, &left, error)) {
                return false;
            }
            *result = !left;
            return true;
        case SWOW_BP_NODE_AND:
        case SWOW_BP_NODE_OR:
            if (!swow_bp_evaluate_node(node->left, execute_data, &left, error)) {
                return false;
            }
            if (left == (node->kind == SWOW_BP_NODE_OR)) {
                *result = left;
                return true;
            }
            if (!swow_bp_evaluate_node(node->right, execute_data, &right, error)) {
                return false;
            }
            *result = right;
            return true;
        case SWOW_BP_NODE_COMPARE:
            l = swow_bp_evaluate_value(node->left, execute_data, &scratch_left, error);
            if (l == NULL) {
                return false;
            }
            r = swow_bp_evaluate_value(node->right, execute_data, &scratch_right, error);
            if (r == NULL) {
                return false;
            }
            if (node->compare == SWOW_BP_CMP_IDENTICAL || node->compare == SWOW_BP_CMP_NOT_IDENTICAL) {
                /* identity of arrays/objects never calls user code */
                *result = zend_is_identical(l, r) == (node->compare == SWOW_BP_CMP_IDENTICAL);
                return true;
            }
            if (Z_TYPE_P(l) == IS_OBJECT || Z_TYPE_P(r) == IS_OBJECT || Z_TYPE_P(l) == IS_ARRAY || Z_TYPE_P(r) == IS_ARRAY) {
                /* loose comparison may call __toString or compare handlers */
                *error = zend_string_init(ZEND_STRL("only === and !== can compare arrays and objects"), 0);
                return false;
            } else {
                int compare = zend_compare(l, r);
                switch (node->compare) {
                    case SWOW_BP_CMP_EQUAL: *result = compare == 0; break;
                    case SWOW_BP_CMP_NOT_EQUAL: *result = compare != 0; break;
                    case SWOW_BP_CMP_LESS: *result = compare < 0; break;
                    case SWOW_BP_CMP_LESS_OR_EQUAL: *result = compare <= 0; break;
                    case SWOW_BP_CMP_GREATER: *result = compare > 0; break;
                    default: *result = compare >= 0; break;
                }
            }
            return true;
        default:
            l = swow_bp_evaluate_value(node, execute_data, &scratch_left, error);
            if (l == NULL) {
                return false;
            }
            *result = swow_bp_value_is_true(l);
            return true;
    }
}
/* }}} */

/* {{{ formatting */

static void swow_bp_format_value(smart_str *str, const zval *value, int depth, bool quote)
{
    ZVAL_DEREF(value);
    switch (Z_TYPE_P(value)) {
        case IS_NULL:
            smart_str_appends(str, "null");
            break;
        case IS_FALSE:
            smart_str_appends(str, "false");
            break;
        case IS_TRUE:
            smart_str_appends(str, "true");
            break;
        case IS_LONG:
            smart_str_append_long(str, Z_LVAL_P(value));
            break;
        case IS_DOUBLE:
#if PHP_VERSION_ID >= 80100
            smart_str_append_double(str, Z_DVAL_P(value), (int) PG(serialize_precision), false);
#else
            smart_str_append_printf(str, "%.*G", 17, Z_DVAL_P(value));
#endif
            break;
        case IS_STRING: {
            size_t length = MIN(Z_STRLEN_P(value), SWOW_BP_FORMAT_STRING_MAX);
            if (quote) {
                smart_str_appendc(str, '"');
            }
            smart_str_appendl(str, Z_STRVAL_P(value), length);
            if (length < Z_STRLEN_P(value)) {
                smart_str_appends(str, "...");
            }
            if (quote) {
                smart_str_appendc(str, '"');
            }
            break;
        }
        case IS_ARRAY: {
            HashTable *ht = Z_ARRVAL_P(value);
            if (depth >= SWOW_BP_FORMAT_DEPTH_MAX) {
                smart_str_append_printf(str, "array(%u)", zend_hash_num_elements(ht));
                break;
            }
            zend_ulong index;
            zend_string *key;
            zval *element;
            uint32_t n = 0;
            smart_str_appendc(str, '[');
            ZEND_HASH_FOREACH_KEY_VAL(ht, index, key, element) {
                if (n > 0) {
                    smart_str_appends(str, ", ");
                }
                if (n++ == SWOW_BP_FORMAT_ITEMS_MAX) {
                    smart_str_appends(str, "...");
                    break;
                }
                if (key != NULL) {
                    smart_str_appendc(str, '"');
                    smart_str_append(str, key);
                    smart_str_appendc(str, '"');
                } else {
                    smart_str_append_long(str, (zend_long) index);
                }
                smart_str_appends(str, " => ");
                swow_bp_format_value(str, element, depth + 1, true);
            } ZEND_HASH_FOREACH_END();
            smart_str_appendc(str, ']');
            break;
        }
        case IS_OBJECT:
            smart_str_append(str, Z_OBJCE_P(value)->name);
            smart_str_append_printf(str, "#%u", Z_OBJ_HANDLE_P(value));
            break;
        case IS_RESOURCE:
            smart_str_append_printf(str, "resource(" ZEND_LONG_FMT ")", (zend_long) Z_RES_HANDLE_P(value));
            break;
        default:
            smart_str_appends(str, "?");
            break;
    }
}
/* }}} */

/* {{{ public */

swow_bp_expr_t *swow_bp_expr_compile(zend_string *source, zend_string **error)
{
    swow_bp_node_t *root = swow_bp_parse(ZSTR_VAL(source), ZSTR_LEN(source), error);
    if (root == NULL) {
        return NULL;
    }
    swow_bp_expr_t *expr = emalloc(sizeof(*expr));
    expr->root = root;
    return expr;
}

void swow_bp_expr_free(swow_bp_expr_t *expr)
{
    if (expr != NULL) {
        swow_bp_node_free(expr->root);
        efree(expr);
    }
}

bool swow_bp_expr_evaluate(const swow_bp_expr_t *expr, zend_execute_data *execute_data, bool *result, zend_string **error)
{
    return swow_bp_evaluate_node(expr->root, execute_data, result, error);
}

swow_bp_template_t *swow_bp_template_compile(zend_string *source, zend_string **error)
{
    const char *p = ZSTR_VAL(source), *end = p + ZSTR_LEN(source);
    uint32_t capacity = 4, count = 0;
    swow_bp_template_t *template_ = ecalloc(1, sizeof(*template_) + sizeof(swow_bp_template_part_t) * (capacity - 1));
    smart_str text = {0};

#define SWOW_BP_TEMPLATE_PUSH(_text, _node) do { \
    if (count == capacity) { \
        capacity *= 2; \
        template_ = erealloc(template_, sizeof(*template_) + sizeof(swow_bp_template_part_t) * (capacity - 1)); \
    } \
    template_->parts[count].text = (_text); \
    template_->parts[count].node = (_node); \
    template_->count = ++count; \
} while (0)

    while (p < end) {
        if (*p == '{' && p + 1 < end && p[1] == '{') {
            smart_str_appendc(&text, '{');
            p += 2;
        } else if (*p == '}' && p + 1 < end && p[1] == '}') {
            smart_str_appendc(&text, '}');
            p += 2;
        } else if (*p == '{') {
            const char *close = memchr(p + 1, '}', end - p - 1);
            if (close == NULL) {
                *error = zend_string_init(ZEND_STRL("unterminated placeholder"), 0);
                goto failed;
            }
            swow_bp_node_t *node = swow_bp_parse(p + 1, close - p - 1, error);
            if (node == NULL) {
                goto failed;
            }
            if (text.s != NULL) {
                smart_str_0(&text);
                SWOW_BP_TEMPLATE_PUSH(text.s, NULL);
                text.s = NULL;
            }
            SWOW_BP_TEMPLATE_PUSH(NULL, node);
            p = close + 1;
        } else {
            smart_str_appendc(&text, *p++);
        }
    }
    if (text.s != NULL) {
        smart_str_0(&text);
        SWOW_BP_TEMPLATE_PUSH(text.s, NULL);
    }
#undef SWOW_BP_TEMPLATE_PUSH
    return template_;

failed:
    smart_str_free(&text);
    swow_bp_template_free(template_);
    return NULL;
}

void swow_bp_template_free(swow_bp_template_t *template_)
{
    if (template_ == NULL) {
        return;
    }
    for (uint32_t i = 0; i < template_->count; i++) {
        if (template_->parts[i].text != NULL) {
            zend_string_release(template_->parts[i].text);
        }
        swow_bp_node_free(template_->parts[i].node);
    }
    efree(template_);
}

zend_string *swow_bp_template_render(const swow_bp_template_t *template_, zend_execute_data *execute_data)
{
    smart_str str = {0};
    for (uint32_t i = 0; i < template_->count && (str.s == NULL || ZSTR_LEN(str.s) < SWOW_BP_LOG_MESSAGE_MAX); i++) {
        const swow_bp_template_part_t *part = &template_->parts[i];
        if (part->text != NULL) {
            smart_str_append(&str, part->text);
            continue;
        }
        zend_string *error = NULL;
        zval scratch;
        zval *value = swow_bp_evaluate_value(part->node, execute_data, &scratch, &error);
        if (value == NULL) {
            smart_str_appends(&str, "<error: ");
            smart_str_append(&str, error);
            smart_str_appendc(&str, '>');
            zend_string_release(error);
        } else {
            swow_bp_format_value(&str, value, 0, false);
        }
    }
    if (str.s != NULL && ZSTR_LEN(str.s) > SWOW_BP_LOG_MESSAGE_MAX) {
        ZSTR_LEN(str.s) = SWOW_BP_LOG_MESSAGE_MAX;
    }
    smart_str_0(&str);
    return str.s != NULL ? str.s : ZSTR_EMPTY_ALLOC();
}
/* }}} */
