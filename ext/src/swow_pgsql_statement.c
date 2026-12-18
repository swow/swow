/*
  +----------------------------------------------------------------------+
  | Copyright (c) The PHP Group                                          |
  +----------------------------------------------------------------------+
  | This source file is subject to version 3.01 of the PHP license,      |
  | that is bundled with this package in the file LICENSE, and is        |
  | available through the world-wide-web at the following url:           |
  | https://www.php.net/license/3_01.txt                                 |
  | If you did not receive a copy of the PHP license and are unable to   |
  | obtain it through the world-wide-web, please send a note to          |
  | license@php.net so we can mail you a copy immediately.               |
  +----------------------------------------------------------------------+
  | Authors: Edin Kadribasic <edink@emini.dk>                            |
  |          Ilia Alshanestsky <ilia@prohost.org>                        |
  |          Wez Furlong <wez@php.net>                                   |
  +----------------------------------------------------------------------+
*/

#include "cat_pq.h"

#ifdef CAT_PQ

#include "php_version.h"

// from ext/pdo_pgsql/pgsql_statement.c @ 9fd56c976a2eaa1a2efbbb47df1aad471d5bc795
#include "php.h"
#include "php_ini.h"
#include "ext/standard/info.h"
#include "ext/pdo/php_pdo.h"
#include "ext/pdo/php_pdo_driver.h"
#include "swow_pdo_pgsql_int.h"
#ifdef HAVE_NETINET_IN_H
#include <netinet/in.h>
#endif

#if PHP_VERSION_ID < 80100
// diff since php/php-src@efbb2198d4e5a01167d1a8c2937b848f75ac4d19
#undef ZEND_ATOL
// from Zend/zend_long.h
#ifdef ZEND_ENABLE_ZVAL_LONG64
# ifdef ZEND_WIN32
#  define ZEND_ATOL(s) _atoi64((s))
# else
#  define ZEND_ATOL(s) atoll((s))
# endif
#else
# ifdef ZEND_WIN32
#  define ZEND_ATOL(s) atol((s))
# else
#  define ZEND_ATOL(s) atol((s))
# endif
#endif
#endif // PHP_VERSION_ID < 80100

/* from postgresql/src/include/catalog/pg_type.h */
#define BOOLLABEL   "bool"
#define BOOLOID     16
#define BYTEALABEL  "bytea"
#define BYTEAOID    17
#define DATELABEL   "date"
#define DATEOID     1082
#define INT2LABEL   "int2"
#define INT2OID     21
#define INT4LABEL   "int4"
#define INT4OID     23
#define INT8LABEL   "int8"
#define INT8OID     20
#define OIDOID      26
#define TEXTLABEL   "text"
#define TEXTOID     25
#define TIMESTAMPLABEL "timestamp"
#define TIMESTAMPOID   1114
#define VARCHARLABEL "varchar"
#define VARCHAROID   1043
#define FLOAT4LABEL "float4"
#define FLOAT4OID 700
#define FLOAT8LABEL "float8"
#define FLOAT8OID 701

#define FIN_DISCARD 0x1
#define FIN_CLOSE   0x2
#define FIN_ABORT   0x4

static bool pgsql_result_status_ok(ExecStatusType status)
{
    switch (status) {
        case PGRES_COMMAND_OK:
        case PGRES_TUPLES_OK:
        case PGRES_SINGLE_TUPLE:
#ifdef LIBPQ_HAS_CHUNK_MODE
        case PGRES_TUPLES_CHUNK:
#endif
            return true;
        default:
            return false;
    }
}

static bool pdo_pgsql_try_cmd(const char *cmd, const char *ok_sqlstate, pdo_pgsql_db_handle *H)
{
    bool result = false;
    char *q = NULL;
    PGresult *res = NULL;

    PGTransactionStatusType status = PQtransactionStatus(H->server);

    switch (status) {
        case PQTRANS_ACTIVE:
        case PQTRANS_INERROR:
            break;
        case PQTRANS_INTRANS: /* failure must not abort the caller's transaction */
            /* cat_pq_exec does not run the statements following a failed one */
            spprintf(&q, 0, "SAVEPOINT pdo_pgsql_savepoint; %s; RELEASE SAVEPOINT pdo_pgsql_savepoint;", cmd);
            res = cat_pq_exec(H->server, q);

            if (PQresultStatus(res) != PGRES_COMMAND_OK) {
                PQclear(cat_pq_exec(H->server, "ROLLBACK TO SAVEPOINT pdo_pgsql_savepoint; RELEASE SAVEPOINT pdo_pgsql_savepoint"));
            }

            break;
        default:
            res = cat_pq_exec(H->server, cmd);
    }

    if (PQresultStatus(res) == PGRES_COMMAND_OK) {
        result = true;
    } else if (res) {
        const char *sqlstate = pdo_pgsql_sqlstate(res);

        result = sqlstate && !strcmp(sqlstate, ok_sqlstate);
    }

    if (q) efree(q);
    if (res) PQclear(res);

    return result;
}

static void pgsql_stmt_finish(pdo_pgsql_stmt *S, int fin_mode)
{
    pdo_pgsql_db_handle *H = S->H;

    /* a buffered query may have already drained this statement's stream */
    if (S->is_running_unbuffered && H->running_stmt == S && S->result && (fin_mode & FIN_ABORT)) {
        PGcancel *cancel = PQgetCancel(H->server);
        char errbuf[256];
        PQcancel(cancel, errbuf, 256);
        PQfreeCancel(cancel);
    }

    if (S->result) {
        /* free the resource */
        PQclear(S->result);
        S->result = NULL;
    }

    if (S->is_running_unbuffered && H->running_stmt == S) {
        /* https://postgresql.org/docs/current/libpq-async.html:
         * "PQsendQuery cannot be called again until PQgetResult has returned NULL"
         * And as all single-row functions are connection-wise instead of statement-wise,
         * any new single-row query has to make sure no preceding one is still running.
         */
        // @todo Implement !(fin_mode & FIN_DISCARD)
        //       instead of discarding results we could store them to their statement
        //       so that their fetch() will get them (albeit not in lazy mode anymore).
        while ((S->result = PQgetResult(H->server))) {
            ExecStatusType status = PQresultStatus(S->result);

            PQclear(S->result);
            S->result = NULL;

            /* PQgetResult() keeps handing out the same result while the
             * connection is copying: only these calls can end it */
            if (status == PGRES_COPY_IN || status == PGRES_COPY_BOTH) {
                /* fail a copy in, so that abandoning a statement cannot
                 * commit it; a replication stream only accepts a clean end */
                const char *error = status == PGRES_COPY_IN
                    ? "COPY terminated by PDO"
                    : NULL;

                /* the connection is nonblocking, 0 means the end was not queued */
                if (PQputCopyEnd(H->server, error) != 1) {
                    break;
                }
            }
            if (status == PGRES_COPY_OUT || status == PGRES_COPY_BOTH) {
                char *buf;
                int nbytes;

                while ((nbytes = PQgetCopyData(H->server, &buf, 0)) > 0) {
                    PQfreemem(buf);
                }
                if (nbytes < -1) {
                    break;
                }
            }
        }
        S->is_running_unbuffered = false;
    }

    if (S->stmt_name && S->is_prepared && (fin_mode & FIN_CLOSE)) {
        PGresult *res;
        res = swow_PQclosePrepared(H->server, S->stmt_name);
        if (res) {
#if PHP_VERSION_ID >= 80600
            if (H->prepared_stmts && PQresultStatus(res) == PGRES_COMMAND_OK) {
                zend_hash_str_del(H->prepared_stmts, S->stmt_name, strlen(S->stmt_name));
            }
#endif // PHP_VERSION_ID >= 80600
            PQclear(res);
        }

        S->is_prepared = false;
    }
}

static void pgsql_stmt_clear_param_strings(pdo_pgsql_stmt *S)
{
    if (S->param_strings != NULL) {
        for (uint32_t i = 0; i < S->param_count; i++) {
            if (S->param_strings[i] != NULL) {
                zend_string_release(S->param_strings[i]);
                S->param_strings[i] = NULL;
                if (S->param_values != NULL) {
                    S->param_values[i] = NULL;
                }
                if (S->param_lengths != NULL) {
                    S->param_lengths[i] = 0;
                }
            }
        }
    }
}

static int pgsql_stmt_dtor(pdo_stmt_t *stmt)
{
    pdo_pgsql_stmt *S = (pdo_pgsql_stmt*)stmt->driver_data;
    bool server_obj_usable = php_pdo_stmt_valid_db_obj_handle(stmt);

    if (server_obj_usable) {
        S->H->in_stmt_dtor = 1;
    }

    pgsql_stmt_finish(S, FIN_DISCARD|(server_obj_usable ? FIN_CLOSE|FIN_ABORT : 0));

// diff since php/php-src@48a344a1994e80d4e7249b9373837f4c7442a10f
    /* PDO::query() detaches database_object_handle before it destroys a failed
     * statement, so server_obj_usable is false while the handle is still alive:
     * the statement is owned by dbh->query_stmt_obj, which PDO releases before
     * the driver frees H. The next statement reads running_stmt, so clear it */
#if PHP_VERSION_ID >= 80500
    bool handle_detached = stmt->database_object_handle == NULL;
#else
    bool handle_detached = Z_ISUNDEF(stmt->database_object_handle);
#endif // PHP_VERSION_ID >= 80500
    if ((server_obj_usable || handle_detached) && S->H->running_stmt == S) {
        S->H->running_stmt = NULL;
    }

    if (S->stmt_name) {
        efree(S->stmt_name);
        S->stmt_name = NULL;
    }
    if (S->param_lengths) {
        efree(S->param_lengths);
        S->param_lengths = NULL;
    }
    if (S->param_values) {
        efree(S->param_values);
        S->param_values = NULL;
    }
    if (S->param_strings) {
        pgsql_stmt_clear_param_strings(S);
        efree(S->param_strings);
        S->param_strings = NULL;
        S->param_count = 0;
    }
    if (S->param_oids) {
        efree(S->param_oids);
        S->param_oids = NULL;
    }
    if (S->param_formats) {
        efree(S->param_formats);
        S->param_formats = NULL;
    }
    if (S->param_types) {
        efree(S->param_types);
        S->param_types = NULL;
    }
    if (S->query) {
// diff since php/php-src@2d51c203f09551323ed595514e03ab206fd93129
#if PHP_VERSION_ID < 80100
        efree(S->query);
#else
        zend_string_release(S->query);
#endif
        S->query = NULL;
    }

    if (S->cursor_name) {
        if (S->is_cursor_declared && server_obj_usable) {
            pdo_pgsql_db_handle *H = S->H;
            char *q = NULL;
            PGresult *res;

            if (swow_PQclosePortal) {
                res = swow_PQclosePortal(H->server, S->cursor_name);
                if (res) PQclear(res);
            } else {
                spprintf(&q, 0, "CLOSE %s", S->cursor_name);
                pdo_pgsql_try_cmd(q, "34000", H); /* 34000: invalid_cursor_name */
                efree(q);
            }
        }
        efree(S->cursor_name);
        S->cursor_name = NULL;
    }

    if (server_obj_usable) {
        S->H->in_stmt_dtor = 0;
    }

    if(S->cols) {
        efree(S->cols);
        S->cols = NULL;
    }
    efree(S);
    stmt->driver_data = NULL;
    return 1;
}

static int pgsql_stmt_execute(pdo_stmt_t *stmt)
{
    pdo_pgsql_stmt *S = (pdo_pgsql_stmt*)stmt->driver_data;
    pdo_pgsql_db_handle *H = S->H;
    ExecStatusType status;
    int dispatch_result = 1;
    int num_bound_params;
    int ret = 0;

    if (UNEXPECTED(S->in_execution || S->in_param_hook)) {
        zend_throw_error(NULL, "Cannot execute a PDOStatement while it is already executing");
        return 0;
    }

    S->in_execution = true;
#if PHP_VERSION_ID < 80100
    char *active_query_string = stmt->active_query_string != NULL
        ? estrndup(stmt->active_query_string, stmt->active_query_stringlen)
        : NULL;
#else
    zend_string *active_query_string = stmt->active_query_string != NULL
        ? zend_string_copy(stmt->active_query_string)
        : NULL;
#endif
    num_bound_params = stmt->bound_params ? (int) zend_hash_num_elements(stmt->bound_params) : 0;
    if (S->param_values != NULL && (uint32_t) num_bound_params > S->param_count) {
        num_bound_params = (int) S->param_count;
    }

    bool in_trans = stmt->dbh->methods->in_transaction(stmt->dbh);

    /* finish any statement still streaming on this connection: libpq rejects
     * a new command until PQgetResult has returned NULL */
    if (H->running_stmt && (S->is_unbuffered || H->running_stmt->is_running_unbuffered)) {
        pgsql_stmt_finish(H->running_stmt, FIN_CLOSE);
        H->running_stmt = NULL;
    }
    /* ensure that we free any previous unfetched results */
    pgsql_stmt_finish(S, 0);

    S->current_row = 0;

    if (S->cursor_name) {
        char *q = NULL;

        if (S->is_cursor_declared) {
            if (swow_PQclosePortal) {
                PGresult *res = swow_PQclosePortal(H->server, S->cursor_name);

                if (PQresultStatus(res) == PGRES_COMMAND_OK) {
                    S->is_cursor_declared = false;
                }

                PQclear(res);
            } else {
                spprintf(&q, 0, "CLOSE %s", S->cursor_name);

                /* 34000: invalid_cursor_name */
                if (pdo_pgsql_try_cmd(q, "34000", H)) {
                    S->is_cursor_declared = false;
                }

                efree(q);
            }
        }

// diff since php/php-src@6ae12093ce1067f2b4604a8bf00c975d7c2f8783
#if PHP_VERSION_ID < 80100
        spprintf(&q, 0, "DECLARE %s SCROLL CURSOR WITH HOLD FOR %s", S->cursor_name, active_query_string != NULL ? active_query_string : "");
#else
        spprintf(&q, 0, "DECLARE %s SCROLL CURSOR WITH HOLD FOR %s", S->cursor_name, active_query_string != NULL ? ZSTR_VAL(active_query_string) : "");
#endif // PHP_VERSION_ID < 80500
        S->result = cat_pq_exec(H->server, q);
        efree(q);

        /* check if declare failed */
        status = PQresultStatus(S->result);
        if (status != PGRES_COMMAND_OK && status != PGRES_TUPLES_OK) {
            pdo_pgsql_error_stmt(stmt, status, pdo_pgsql_sqlstate(S->result));
            goto cleanup;
        }
        PQclear(S->result);

        /* the cursor was declared correctly */
        S->is_cursor_declared = true;

        /* fetch to be able to get the number of tuples later, but don't advance the cursor pointer */
        spprintf(&q, 0, "FETCH FORWARD 0 FROM %s", S->cursor_name);
        S->result = cat_pq_exec(H->server, q);
        efree(q);
    } else if (S->stmt_name) {
        /* using a prepared statement */

        if (!S->is_prepared) {
stmt_retry:
            /* we deferred the prepare until now, because we didn't
             * know anything about the parameter types; now we do */
// diff since php/php-src@6ae12093ce1067f2b4604a8bf00c975d7c2f8783
#if PHP_VERSION_ID < 80100
            S->result = cat_pq_prepare(H->server, S->stmt_name, S->query,
                        num_bound_params,
                        S->param_types);
#else
            S->result = cat_pq_prepare(H->server, S->stmt_name, ZSTR_VAL(S->query),
                        num_bound_params,
                        S->param_types);
#endif // PHP_VERSION_ID < 80500
            status = PQresultStatus(S->result);
            switch (status) {
                case PGRES_COMMAND_OK:
                case PGRES_TUPLES_OK:
                    /* it worked */
                    S->is_prepared = true;
#if PHP_VERSION_ID >= 80600
                    if (H->prepared_stmts) {
                        zend_hash_str_add_empty_element(H->prepared_stmts, S->stmt_name, strlen(S->stmt_name));
                    }
#endif // PHP_VERSION_ID >= 80600
                    PQclear(S->result);
                    S->result = NULL;
                    break;
                default: {
                    char *sqlstate = pdo_pgsql_sqlstate(S->result);
                    /* 42P05 means that the prepared statement already existed. this can happen if you use
                     * a connection pooling software line pgpool which doesn't close the db-connection once
                     * php disconnects. if php dies (no chance to run RSHUTDOWN) during execution it has no
                     * chance to DEALLOCATE the prepared statements it has created. so, if we hit a 42P05 we
                     * deallocate it and retry ONCE (thies 2005.12.15)
                     */
                    if (sqlstate && !strcmp(sqlstate, "42P05")) {
                        PGresult *res;
                        res = swow_PQclosePrepared(H->server, S->stmt_name);
                        if (res) {
                            PQclear(res);
                        }
                        goto stmt_retry;
                    } else {
                        pdo_pgsql_error_stmt(stmt, status, sqlstate);
                        goto cleanup;
                    }
                }
            }
        }
        if (S->is_unbuffered) {
            dispatch_result = PQsendQueryPrepared(H->server, S->stmt_name,
                    num_bound_params,
                    (const char**)S->param_values,
                    S->param_lengths,
                    S->param_formats,
                    0);
        } else {
            S->result = cat_pq_exec_prepared(H->server, S->stmt_name,
                num_bound_params,
                (const char**)S->param_values,
                S->param_lengths,
                S->param_formats,
                0);
        }
// diff since php/php-src@6ae12093ce1067f2b4604a8bf00c975d7c2f8783
#if PHP_VERSION_ID < 80100
    } else if (stmt->supports_placeholders == PDO_PLACEHOLDER_NAMED) {
        /* execute query with parameters */
        if (S->is_unbuffered) {
            dispatch_result = PQsendQueryParams(H->server, S->query,
                    num_bound_params,
                    S->param_types,
                    (const char**)S->param_values,
                    S->param_lengths,
                    S->param_formats,
                    0);
        } else {
            S->result = cat_pq_exec_params(H->server, S->query,
                num_bound_params,
                S->param_types,
                (const char**)S->param_values,
                S->param_lengths,
                S->param_formats,
                0);
        }
    } else {
        /* execute plain query (with embedded parameters) */
        const char *plain_query = active_query_string != NULL ? active_query_string : "";
        if (S->is_unbuffered) {
            dispatch_result = PQsendQuery(H->server, plain_query);
        } else {
            S->result = cat_pq_exec(H->server, plain_query);
        }
    }
#else
    } else if (stmt->supports_placeholders == PDO_PLACEHOLDER_NAMED) {
        /* execute query with parameters */
        if (S->is_unbuffered) {
            dispatch_result = PQsendQueryParams(H->server, ZSTR_VAL(S->query),
                    num_bound_params,
                    S->param_types,
                    (const char**)S->param_values,
                    S->param_lengths,
                    S->param_formats,
                    0);
        } else {
            S->result = cat_pq_exec_params(H->server, ZSTR_VAL(S->query),
                num_bound_params,
                S->param_types,
                (const char**)S->param_values,
                S->param_lengths,
                S->param_formats,
                0);
        }
    } else {
        /* execute plain query (with embedded parameters) */
        const char *plain_query = active_query_string != NULL ? ZSTR_VAL(active_query_string) : "";
        if (S->is_unbuffered) {
            dispatch_result = PQsendQuery(H->server, plain_query);
        } else {
            S->result = cat_pq_exec(H->server, plain_query);
        }
    }
#endif // PHP_VERSION_ID < 80500

    H->running_stmt = S;

    if (S->is_unbuffered) {
        if (!dispatch_result) {
            pdo_pgsql_error_stmt(stmt, 0, NULL);
            H->running_stmt = NULL;
            goto cleanup;
        }
        S->is_running_unbuffered = true;
        /* no matter if they return 0: PQ then transparently fallbacks to full result fetching */
        if (S->chunk_size >= 1) {
            (void)swow_PQsetChunkedRowsMode(H->server, (int)S->chunk_size);
        } else {
            (void)PQsetSingleRowMode(H->server);
        }

        /* try a first fetch to at least have column names and so on */
        S->result = PQgetResult(S->H->server);
    }

    status = PQresultStatus(S->result);

    if (!pgsql_result_status_ok(status)) {
        pdo_pgsql_error_stmt(stmt, status, pdo_pgsql_sqlstate(S->result));
        goto cleanup;
    }

    /* A re-executed statement may return more columns than the first time, so
     * both descriptions are resized together: S->cols here, and stmt->columns
     * by letting PDO describe the columns again on the next fetch */
    int column_count = (int) PQnfields(S->result);
    if (S->cols == NULL || stmt->column_count != column_count) {
        if (S->cols != NULL) {
            efree(S->cols);
        }
        S->cols = column_count > 0
            ? ecalloc((size_t) column_count, sizeof(pdo_pgsql_column))
            : NULL;
        php_pdo_stmt_set_column_count(stmt, column_count);
        stmt->executed = 0;
    }

    if (status == PGRES_COMMAND_OK) {
        stmt->row_count = ZEND_ATOL(PQcmdTuples(S->result));
        H->pgoid = PQoidValue(S->result);
    } else {
        stmt->row_count = (zend_long)PQntuples(S->result);
    }

    if (in_trans && !stmt->dbh->methods->in_transaction(stmt->dbh)) {
        swow_pdo_pgsql_close_lob_streams(stmt->dbh);
    }

    ret = 1;

cleanup:
#if PHP_VERSION_ID < 80100
    if (active_query_string != NULL) {
        efree(active_query_string);
    }
#else
    if (active_query_string != NULL) {
        zend_string_release(active_query_string);
    }
#endif
    pgsql_stmt_clear_param_strings(S);
    S->in_execution = false;
    return ret;
}

static int pgsql_stmt_param_hook(pdo_stmt_t *stmt, struct pdo_bound_param_data *param,
        enum pdo_param_event event_type)
{
    pdo_pgsql_stmt *S = (pdo_pgsql_stmt*)stmt->driver_data;

    if (event_type != PDO_PARAM_EVT_FREE && UNEXPECTED(S->in_execution || S->in_param_hook)) {
        zend_throw_error(NULL, "Cannot modify or execute a PDOStatement while it is already executing");
        return 0;
    }

    if (stmt->supports_placeholders == PDO_PLACEHOLDER_NAMED && param->is_param) {
        switch (event_type) {
            case PDO_PARAM_EVT_FREE:
                if (!S->in_execution && !S->in_param_hook &&
                    param->paramno >= 0 && (uint32_t) param->paramno < S->param_count) {
                    if (S->param_strings && S->param_strings[param->paramno] != NULL) {
                        zend_string_release(S->param_strings[param->paramno]);
                        S->param_strings[param->paramno] = NULL;
                    }
                    if (S->param_values != NULL) {
                        S->param_values[param->paramno] = NULL;
                    }
                    if (S->param_lengths != NULL) {
                        S->param_lengths[param->paramno] = 0;
                    }
                }
                if (param->driver_data) {
                    efree(param->driver_data);
                }
                break;

            case PDO_PARAM_EVT_NORMALIZE:
                /* decode name from $1, $2 into 0, 1 etc. */
                if (param->name) {
                    if (ZSTR_VAL(param->name)[0] == '$') {
                        param->paramno = ZEND_ATOL(ZSTR_VAL(param->name) + 1);
                    } else {
                        /* resolve parameter name to rewritten name */
// diff since php/php-src@7aa00369b0d48d8e68dbab3c1ecd2f8f39c4a071
#if PHP_VERSION_ID < 80100
                        char *namevar;
#else
                        zend_string *namevar;
#endif // PHP_VERSION_ID

                        if (stmt->bound_param_map && (namevar = zend_hash_find_ptr(stmt->bound_param_map,
                                param->name)) != NULL) {
// diff since php/php-src@7aa00369b0d48d8e68dbab3c1ecd2f8f39c4a071
#if PHP_VERSION_ID < 80100
                            param->paramno = ZEND_ATOL(namevar + 1);
#else
                            param->paramno = ZEND_ATOL(ZSTR_VAL(namevar) + 1);
#endif // PHP_VERSION_ID
                            param->paramno--;
                        } else {
                            pdo_pgsql_error_stmt_msg(stmt, 0, "HY093", ZSTR_VAL(param->name));
                            return 0;
                        }
                    }
                }
                break;

            case PDO_PARAM_EVT_ALLOC:
                if (!stmt->bound_param_map) {
                    return 1;
                }
                if (!zend_hash_index_exists(stmt->bound_param_map, param->paramno)) {
                    pdo_pgsql_error_stmt_msg(stmt, 0, "HY093", "parameter was not defined");
                    return 0;
                }
                return 1;
            case PDO_PARAM_EVT_EXEC_POST:
                if (S->param_strings && param->paramno >= 0 &&
                    (uint32_t) param->paramno < S->param_count &&
                    S->param_strings[param->paramno] != NULL) {
                    zend_string_release(S->param_strings[param->paramno]);
                    S->param_strings[param->paramno] = NULL;
                    if (S->param_values != NULL) {
                        S->param_values[param->paramno] = NULL;
                    }
                    if (S->param_lengths != NULL) {
                        S->param_lengths[param->paramno] = 0;
                    }
                }
                return 1;
            case PDO_PARAM_EVT_FETCH_PRE:
            case PDO_PARAM_EVT_FETCH_POST:
                /* work is handled by EVT_NORMALIZE */
                return 1;

            case PDO_PARAM_EVT_EXEC_PRE:
                if (!stmt->bound_param_map) {
                    return 1;
                }
                if (!S->param_values) {
                    uint32_t param_count = zend_hash_num_elements(stmt->bound_param_map);
                    S->param_count = param_count;
                    S->param_values = ecalloc(param_count, sizeof(char*));
                    S->param_strings = ecalloc(param_count, sizeof(zend_string*));
                    S->param_oids = ecalloc(param_count, sizeof(Oid));
                    S->param_lengths = ecalloc(param_count, sizeof(int));
                    S->param_formats = ecalloc(param_count, sizeof(int));
                    S->param_types = ecalloc(param_count, sizeof(Oid));
                }
                if (param->paramno >= 0 && (uint32_t) param->paramno < S->param_count) {
                    zval *parameter;
                    S->in_param_hook = true;

                    if (Z_ISREF(param->parameter)) {
                        parameter = Z_REFVAL(param->parameter);
                    } else {
                        parameter = &param->parameter;
                    }

                    if (PDO_PARAM_TYPE(param->param_type) == PDO_PARAM_LOB &&
                            Z_TYPE_P(parameter) == IS_RESOURCE) {
                        php_stream *stm;
                        php_stream_from_zval_no_verify(stm, parameter);
                        if (stm) {
                            if (php_stream_is(stm, &swow_pdo_pgsql_lob_stream_ops)) {
                                struct pdo_pgsql_lob_self *self = (struct pdo_pgsql_lob_self*)stm->abstract;

                                S->param_oids[param->paramno] = htonl(self->oid);
                                if (S->param_strings[param->paramno] != NULL) {
                                    zend_string_release(S->param_strings[param->paramno]);
                                    S->param_strings[param->paramno] = NULL;
                                }
                                S->param_values[param->paramno] = (char*)&S->param_oids[param->paramno];
                                S->param_lengths[param->paramno] = sizeof(S->param_oids[param->paramno]);
                                S->param_formats[param->paramno] = 1;
                                S->param_types[param->paramno] = OIDOID;
                                S->in_param_hook = false;
                                return 1;
                            } else {
                                zend_string *str = php_stream_copy_to_mem(stm, PHP_STREAM_COPY_ALL, 0);
                                zval_ptr_dtor(parameter);
                                if (str != NULL) {
                                    ZVAL_STR(parameter, str);
                                } else {
                                    ZVAL_EMPTY_STRING(parameter);
                                }
                                if (UNEXPECTED(EG(exception))) {
                                    S->in_param_hook = false;
                                    return 0;
                                }
                            }
                        } else {
                            /* expected a stream resource */
                            S->in_param_hook = false;
                            pdo_pgsql_error_stmt(stmt, PGRES_FATAL_ERROR, "HY105");
                            return 0;
                        }
                    }

                    if (S->param_strings[param->paramno] != NULL) {
                        zend_string_release(S->param_strings[param->paramno]);
                        S->param_strings[param->paramno] = NULL;
                        S->param_values[param->paramno] = NULL;
                        S->param_lengths[param->paramno] = 0;
                    }

                    if (PDO_PARAM_TYPE(param->param_type) == PDO_PARAM_NULL ||
                            Z_TYPE_P(parameter) == IS_NULL) {
                        S->param_values[param->paramno] = NULL;
                        S->param_lengths[param->paramno] = 0;
                        S->param_formats[param->paramno] = 0;
                        S->param_types[param->paramno] = 0;
                    } else if (Z_TYPE_P(parameter) == IS_FALSE || Z_TYPE_P(parameter) == IS_TRUE) {
                        S->param_values[param->paramno] = (char *) (Z_TYPE_P(parameter) == IS_TRUE ? "t" : "f");
                        S->param_lengths[param->paramno] = 1;
                        S->param_formats[param->paramno] = 0;
                    } else {
                        zend_string *param_str;
// diff since php/php-src@422d1665a2a744421b5911cbe8541370509bc4f5
#if PHP_VERSION_ID < 80100
                        convert_to_string_ex(parameter);
#else
                        convert_to_string(parameter);
#endif // PHP_VERSION_ID < 80100
                        if (UNEXPECTED(EG(exception))) {
                            S->in_param_hook = false;
                            return 0;
                        }
                        if (UNEXPECTED(Z_STRLEN_P(parameter) > INT_MAX)) {
                            S->in_param_hook = false;
                            pdo_pgsql_error_stmt_msg(stmt, 0, "22026", "parameter string length exceeds INT_MAX");
                            return 0;
                        }
                        /* Retain the string across asynchronous cat_pq_prepare / cat_pq_exec yields */
                        param_str = zend_string_copy(Z_STR_P(parameter));
                        S->param_strings[param->paramno] = param_str;
                        S->param_values[param->paramno] = ZSTR_VAL(param_str);
                        S->param_lengths[param->paramno] = (int) ZSTR_LEN(param_str);
                        S->param_formats[param->paramno] = 0;
                    }

                    if (PDO_PARAM_TYPE(param->param_type) == PDO_PARAM_LOB &&
                            Z_TYPE_P(parameter) != IS_NULL) {
                        S->param_types[param->paramno] = 0;
                        S->param_formats[param->paramno] = 1;
                    } else {
                        S->param_types[param->paramno] = 0;
                    }
                    S->in_param_hook = false;
                } else {
                    pdo_pgsql_error_stmt_msg(stmt, 0, "HY093", "parameter was not defined");
                    return 0;
                }
                break;
        }
    } else if (param->is_param && event_type == PDO_PARAM_EVT_NORMALIZE) {
        /* We need to manually convert to a pg native boolean value */
        if (PDO_PARAM_TYPE(param->param_type) == PDO_PARAM_BOOL &&
            ((param->param_type & PDO_PARAM_INPUT_OUTPUT) != PDO_PARAM_INPUT_OUTPUT)) {
            const char *s = zend_is_true(&param->parameter) ? "t" : "f";
            param->param_type = PDO_PARAM_STR;
            zval_ptr_dtor(&param->parameter);
            ZVAL_STRINGL(&param->parameter, s, 1);
        }
    }
    return 1;
}

static int pgsql_stmt_fetch(pdo_stmt_t *stmt,
    enum pdo_fetch_orientation ori, zend_long offset)
{
    pdo_pgsql_stmt *S = (pdo_pgsql_stmt*)stmt->driver_data;

    if (S->cursor_name) {
        const char *ori_str = NULL;
        char *q = NULL;
        ExecStatusType status;

        switch (ori) {
            case PDO_FETCH_ORI_NEXT:     ori_str = "NEXT"; break;
            case PDO_FETCH_ORI_PRIOR:    ori_str = "BACKWARD"; break;
            case PDO_FETCH_ORI_FIRST:    ori_str = "FIRST"; break;
            case PDO_FETCH_ORI_LAST:    ori_str = "LAST"; break;
            case PDO_FETCH_ORI_ABS:        spprintf((char**)&ori_str, 0, "ABSOLUTE " ZEND_LONG_FMT, offset); break;
            case PDO_FETCH_ORI_REL:        spprintf((char**)&ori_str, 0, "RELATIVE " ZEND_LONG_FMT, offset); break;
            default:
                return 0;
        }

        if(S->result) {
            PQclear(S->result);
            S->result = NULL;
        }

        spprintf(&q, 0, "FETCH %s FROM %s", ori_str, S->cursor_name);
        if (ori == PDO_FETCH_ORI_ABS || ori == PDO_FETCH_ORI_REL) {
            efree((void *)ori_str);
        }
        S->result = cat_pq_exec(S->H->server, q);
        efree(q);
        status = PQresultStatus(S->result);

        if (status != PGRES_COMMAND_OK && status != PGRES_TUPLES_OK) {
            pdo_pgsql_error_stmt(stmt, status, pdo_pgsql_sqlstate(S->result));
            return 0;
        }

        if (PQntuples(S->result)) {
            S->current_row = 1;
            return 1;
        } else {
            return 0;
        }
    } else {
        if (S->is_running_unbuffered && S->H->running_stmt == S && S->current_row >= stmt->row_count) {
            ExecStatusType status;

            /* @todo in unbuffered mode, PQ allows multiple queries to be passed:
             *       column_count should be recomputed on each iteration */

            if(S->result) {
                PQclear(S->result);
                S->result = NULL;
            }

            S->result = PQgetResult(S->H->server);
            if (!S->result) {
                S->is_running_unbuffered = false;
                stmt->row_count = 0;
                S->current_row = 0;
                return 0;
            }
            status = PQresultStatus(S->result);

            if (!pgsql_result_status_ok(status)) {
                pdo_pgsql_error_stmt(stmt, status, pdo_pgsql_sqlstate(S->result));
                return 0;
            }

            stmt->row_count = (zend_long)PQntuples(S->result);
            S->current_row = 0;

            if (!stmt->row_count) {
                /* libpq requires looping until getResult returns null */
                pgsql_stmt_finish(S, 0);
            }
        }
        /* another statement may have taken over and freed the result */
        if (S->result && S->current_row < stmt->row_count) {
            S->current_row++;
            return 1;
        } else {
            return 0;
        }
    }
}

static int pgsql_stmt_describe(pdo_stmt_t *stmt, int colno)
{
    pdo_pgsql_stmt *S = (pdo_pgsql_stmt*)stmt->driver_data;
    struct pdo_column_data *cols = stmt->columns;
    char *str;

    if (!S->result) {
        return 0;
    }

    str = PQfname(S->result, colno);
    cols[colno].name = zend_string_init(str, strlen(str), 0);
    cols[colno].maxlen = PQfsize(S->result, colno);
    cols[colno].precision = PQfmod(S->result, colno);
    S->cols[colno].pgsql_type = PQftype(S->result, colno);

// since php/php-src@caa710037e663fd78f67533b29611183090068b2
#if PHP_VERSION_ID < 80100
    struct pdo_bound_param_data *param;
    switch (S->cols[colno].pgsql_type) {

        case BOOLOID:
            cols[colno].param_type = PDO_PARAM_BOOL;
            break;

        case OIDOID:
            /* did the user bind the column as a LOB ? */
            if (stmt->bound_columns && (
                    (param = zend_hash_index_find_ptr(stmt->bound_columns, colno)) != NULL ||
                    (param = zend_hash_find_ptr(stmt->bound_columns, cols[colno].name)) != NULL)) {

                if (PDO_PARAM_TYPE(param->param_type) == PDO_PARAM_LOB) {
                    cols[colno].param_type = PDO_PARAM_LOB;
                    break;
                }
            }
            cols[colno].param_type = PDO_PARAM_INT;
            break;

        case INT2OID:
        case INT4OID:
            cols[colno].param_type = PDO_PARAM_INT;
            break;

        case INT8OID:
            if (sizeof(zend_long)>=8) {
                cols[colno].param_type = PDO_PARAM_INT;
            } else {
                cols[colno].param_type = PDO_PARAM_STR;
            }
            break;

        case BYTEAOID:
            cols[colno].param_type = PDO_PARAM_LOB;
            break;

        default:
            cols[colno].param_type = PDO_PARAM_STR;
    }
#endif // PHP_VERSION_ID
    return 1;
}

// since php/php-src@caa710037e663fd78f67533b29611183090068b2
#if PHP_VERSION_ID < 80100
static int pgsql_stmt_get_col(pdo_stmt_t *stmt, int colno, char **ptr, size_t *len, int *caller_frees )
{
    pdo_pgsql_stmt *S = (pdo_pgsql_stmt*)stmt->driver_data;
    struct pdo_column_data *cols = stmt->columns;
    size_t tmp_len;

    if (!S->result) {
        return 0;
    }

    /* We have already increased count by 1 in pgsql_stmt_fetch() */
    if (PQgetisnull(S->result, S->current_row - 1, colno)) { /* Check if we got NULL */
        *ptr = NULL;
        *len = 0;
    } else {
        *ptr = PQgetvalue(S->result, S->current_row - 1, colno);
        *len = PQgetlength(S->result, S->current_row - 1, colno);

        switch (cols[colno].param_type) {

            case PDO_PARAM_INT:
                S->cols[colno].intval = ZEND_ATOL(*ptr);
                *ptr = (char *) &(S->cols[colno].intval);
                *len = sizeof(zend_long);
                break;

            case PDO_PARAM_BOOL:
                S->cols[colno].boolval = **ptr == 't';
                *ptr = (char *) &(S->cols[colno].boolval);
                *len = sizeof(zend_bool);
                break;

            case PDO_PARAM_LOB:
                if (S->cols[colno].pgsql_type == OIDOID) {
                    /* ooo, a real large object */
                    char *end_ptr;
                    Oid oid = (Oid)strtoul(*ptr, &end_ptr, 10);
                    int loid = lo_open(S->H->server, oid, INV_READ);
                    if (loid >= 0) {
                        zend_object *database_object_handle = Z_OBJ_P(&stmt->database_object_handle);
                        *ptr = (char*)swow_pdo_pgsql_create_lob_stream(database_object_handle, loid, oid);
                        *len = 0;
                        return *ptr ? 1 : 0;
                    }
                    *ptr = NULL;
                    *len = 0;
                    return 0;
                } else {
                    char *tmp_ptr = (char *)PQunescapeBytea((unsigned char *)*ptr, &tmp_len);
                    if (!tmp_ptr) {
                        /* PQunescapeBytea returned an error */
                        *len = 0;
                        return 0;
                    }
                    if (!tmp_len) {
                        /* Empty string, return as empty stream */
                        *ptr = (char *)php_stream_memory_open(TEMP_STREAM_READONLY, "", 0);
                        PQfreemem(tmp_ptr);
                        *len = 0;
                    } else {
                        *ptr = estrndup(tmp_ptr, tmp_len);
                        PQfreemem(tmp_ptr);
                        *len = tmp_len;
                        *caller_frees = 1;
                    }
                }
                break;
            case PDO_PARAM_NULL:
            case PDO_PARAM_STR:
            case PDO_PARAM_STMT:
            case PDO_PARAM_INPUT_OUTPUT:
            case PDO_PARAM_ZVAL:
            default:
                break;
        }
    }

    return 1;
}
#else
static int pgsql_stmt_get_col(pdo_stmt_t *stmt, int colno, zval *result, enum pdo_param_type *type)
{
    pdo_pgsql_stmt *S = (pdo_pgsql_stmt*)stmt->driver_data;
    if (!S->result) {
        return 0;
    }

    /* We have already increased count by 1 in pgsql_stmt_fetch() */
    if (PQgetisnull(S->result, S->current_row - 1, colno)) { /* Check if we got NULL */
        ZVAL_NULL(result);
    } else {
        char *ptr = PQgetvalue(S->result, S->current_row - 1, colno);
        size_t len = PQgetlength(S->result, S->current_row - 1, colno);

        switch (S->cols[colno].pgsql_type) {
            case BOOLOID:
                ZVAL_BOOL(result, *ptr == 't');
                break;

            case INT2OID:
            case INT4OID:
#if SIZEOF_ZEND_LONG >= 8
            case INT8OID:
#endif
                ZVAL_LONG(result, ZEND_ATOL(ptr));
                break;
            case FLOAT4OID:
            case FLOAT8OID:
                if (strncmp(ptr, "Infinity", len) == 0) {
                    ZVAL_DOUBLE(result, ZEND_INFINITY);
                } else if (strncmp(ptr, "-Infinity", len) == 0) {
                    ZVAL_DOUBLE(result, -ZEND_INFINITY);
                } else if (strncmp(ptr, "NaN", len) == 0) {
                    ZVAL_DOUBLE(result, ZEND_NAN);
                } else {
                    ZVAL_DOUBLE(result, zend_strtod(ptr, NULL));
                }
                break;

            case OIDOID: {
                char *end_ptr;
                Oid oid = (Oid)strtoul(ptr, &end_ptr, 10);
                if (type && *type == PDO_PARAM_LOB) {
                    /* If column was bound as LOB, return a stream. */
                    int loid = lo_open(S->H->server, oid, INV_READ);
                    if (loid >= 0) {
// diff since php/php-src@09791ed1d1200c58c82584671054cd2e1894a3ac
#if PHP_VERSION_ID < 80500
                        zend_object *database_object_handle = Z_OBJ_P(&stmt->database_object_handle);
                        php_stream *stream = swow_pdo_pgsql_create_lob_stream(database_object_handle, loid, oid);
#else
                        php_stream *stream = swow_pdo_pgsql_create_lob_stream(stmt->database_object_handle, loid, oid);
#endif // PHP_VERSION_ID < 80500
                        if (stream) {
                            php_stream_to_zval(stream, result);
                            return 1;
                        }
                    }
                    return 0;
                } else {
                    /* Otherwise return OID as integer. */
                    ZVAL_LONG(result, oid);
                }
                break;
            }

            case BYTEAOID: {
                size_t tmp_len;
                char *tmp_ptr = (char *)PQunescapeBytea((unsigned char *) ptr, &tmp_len);
                if (!tmp_ptr) {
                    /* PQunescapeBytea returned an error */
                    return 0;
                }

                zend_string *str = zend_string_init(tmp_ptr, tmp_len, 0);
                php_stream *stream = php_stream_memory_open(TEMP_STREAM_READONLY, str);
                php_stream_to_zval(stream, result);
                zend_string_release(str);
                PQfreemem(tmp_ptr);
                break;
            }

            default:
                ZVAL_STRINGL_FAST(result, ptr, len);
                break;
        }
    }

    return 1;
}
#endif // PHP_VERSION_ID

static zend_always_inline char * pdo_pgsql_translate_oid_to_table(Oid oid, PGconn *conn)
{
    char *table_name = NULL;
    PGresult *tmp_res;
    char *querystr = NULL;

    spprintf(&querystr, 0, "SELECT RELNAME FROM PG_CLASS WHERE OID=%d", oid);

    if ((tmp_res = cat_pq_exec(conn, querystr)) == NULL || PQresultStatus(tmp_res) != PGRES_TUPLES_OK) {
        if (tmp_res) {
            PQclear(tmp_res);
        }
        efree(querystr);
        return 0;
    }
    efree(querystr);

    if (1 == PQgetisnull(tmp_res, 0, 0) || (table_name = PQgetvalue(tmp_res, 0, 0)) == NULL) {
        PQclear(tmp_res);
        return 0;
    }

    table_name = estrdup(table_name);

    PQclear(tmp_res);
    return table_name;
}

static int pgsql_stmt_get_column_meta(pdo_stmt_t *stmt, zend_long colno, zval *return_value)
{
    pdo_pgsql_stmt *S = (pdo_pgsql_stmt*)stmt->driver_data;
    PGresult *res;
    char *q=NULL;
    ExecStatusType status;
    Oid table_oid;
    char *table_name=NULL;

    if (!S->result) {
        return FAILURE;
    }

    if (colno >= stmt->column_count) {
        return FAILURE;
    }

    array_init(return_value);
    add_assoc_long(return_value, "pgsql:oid", S->cols[colno].pgsql_type);

    table_oid = PQftable(S->result, colno);
    add_assoc_long(return_value, "pgsql:table_oid", table_oid);
    table_name = pdo_pgsql_translate_oid_to_table(table_oid, S->H->server);
    if (table_name) {
        add_assoc_string(return_value, "table", table_name);
        efree(table_name);
    }

    switch (S->cols[colno].pgsql_type) {
        case BOOLOID:
            add_assoc_string(return_value, "native_type", BOOLLABEL);
            break;
        case BYTEAOID:
            add_assoc_string(return_value, "native_type", BYTEALABEL);
            break;
        case INT8OID:
            add_assoc_string(return_value, "native_type", INT8LABEL);
            break;
        case INT2OID:
            add_assoc_string(return_value, "native_type", INT2LABEL);
            break;
        case INT4OID:
            add_assoc_string(return_value, "native_type", INT4LABEL);
            break;
        case FLOAT4OID:
            add_assoc_string(return_value, "native_type", FLOAT4LABEL);
            break;
        case FLOAT8OID:
            add_assoc_string(return_value, "native_type", FLOAT8LABEL);
            break;
        case TEXTOID:
            add_assoc_string(return_value, "native_type", TEXTLABEL);
            break;
        case VARCHAROID:
            add_assoc_string(return_value, "native_type", VARCHARLABEL);
            break;
        case DATEOID:
            add_assoc_string(return_value, "native_type", DATELABEL);
            break;
        case TIMESTAMPOID:
            add_assoc_string(return_value, "native_type", TIMESTAMPLABEL);
            break;
        default:
            /* Fetch metadata from Postgres system catalogue */
            spprintf(&q, 0, "SELECT TYPNAME FROM PG_TYPE WHERE OID=%u", S->cols[colno].pgsql_type);
            res = cat_pq_exec(S->H->server, q);
            efree(q);
            status = PQresultStatus(res);
            if (status == PGRES_TUPLES_OK && 1 == PQntuples(res)) {
                add_assoc_string(return_value, "native_type", PQgetvalue(res, 0, 0));
            }
            PQclear(res);
    }

    enum pdo_param_type param_type;
    switch (S->cols[colno].pgsql_type) {
        case BOOLOID:
            param_type = PDO_PARAM_BOOL;
            break;
        case INT2OID:
        case INT4OID:
        case INT8OID:
            param_type = PDO_PARAM_INT;
            break;
        case OIDOID:
        case BYTEAOID:
            param_type = PDO_PARAM_LOB;
            break;
        default:
            param_type = PDO_PARAM_STR;
    }
    add_assoc_long(return_value, "pdo_type", param_type);

    return 1;
}


// diff since php/php-src@ace8fba759f54c9be128321dd2153778fb3d457e
#if PHP_VERSION_ID < 80100
static int pdo_pgsql_stmt_cursor_closer(pdo_stmt_t *stmt)
{
    pdo_pgsql_stmt *S = (pdo_pgsql_stmt*)stmt->driver_data;

    if (S->cols != NULL){
        efree(S->cols);
        S->cols = NULL;
    }
    return 1;
}
#else
static int pdo_pgsql_stmt_cursor_closer(pdo_stmt_t *stmt)
{
    return 1;
}
#endif // PHP_VERSION_ID

// diff since php/php-src@b7dd3d8347b22cfc42594653a219b9b3c983105d
#if PHP_VERSION_ID >= 80400
static int pgsql_stmt_get_attr(pdo_stmt_t *stmt, zend_long attr, zval *val)
{
    pdo_pgsql_stmt *S = (pdo_pgsql_stmt*)stmt->driver_data;

    switch (attr) {
        case PDO_PGSQL_ATTR_CHUNK_SIZE:
            // chunk size needs libpq 17, see swow_PQsetChunkedRowsMode
            if (!swow_PQsetChunkedRowsMode) {
                return 0;
            }
            ZVAL_LONG(val, S->chunk_size);
            return 1;
        case PDO_PGSQL_ATTR_RESULT_MEMORY_SIZE:
if (swow_PQresultMemorySize) {
            if(stmt->executed) {
                ZVAL_LONG(val, swow_PQresultMemorySize(S->result));
            } else {
                char *tmp;
                spprintf(&tmp, 0, "statement '%s' has not been executed yet", S->stmt_name);

                pdo_pgsql_error_stmt_msg(stmt, 0, "HY000", tmp);
                efree(tmp);

                ZVAL_NULL(val);
            }
            return 1;
}
        CAT_FALLTHROUGH;
        default:
            (void)S;
            return 0;
    }
}
#endif // PHP_VERSION_ID

const struct pdo_stmt_methods swow_pgsql_stmt_methods = {
    pgsql_stmt_dtor,
    pgsql_stmt_execute,
    pgsql_stmt_fetch,
    pgsql_stmt_describe,
    pgsql_stmt_get_col,
    pgsql_stmt_param_hook,
    NULL, /* set_attr */
// diff since php/php-src@b7dd3d8347b22cfc42594653a219b9b3c983105d
#if PHP_VERSION_ID >= 80400
    pgsql_stmt_get_attr,
#else
    NULL, /* get_attr */
#endif
    pgsql_stmt_get_column_meta,
    NULL,  /* next_rowset */
    pdo_pgsql_stmt_cursor_closer
};

#endif /* CAT_PQ */
