/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* query.c - answer PMIx_Query_info() for what the server cannot
 *
 * The server answers what it can from its own data and hands the
 * rest here (standard 17.3.18).  The answer is an info array with
 * one entry per key found, and the status says whether every key
 * was found, some were, or none (standard 7.1.2).  Each key is
 * looked up on its own, so a query of several keys is answered
 * for the ones known.
 *
 * A client can send several queries in one call.  Then the entries for
 * each query are in a PMIX_QUERY_RESULTS array, which starts with the
 * qualifiers of the query.  If there is one query, the entries are not
 * in an array, because Open MPI expects that.
 *
 * The answers come from the data of this shell, with one exception.
 * PMIX_QUERY_PROC_TABLE has the pids and states of all tasks, so this
 * shell asks the others for them, and answers when it has them all.
 * A shell exits when its tasks are done.  It cannot answer then, so its
 * tasks are in the table as terminated, with pid 0 and exit code 0.
 * Their real exit codes are not known.
 *
 * A key is not found if a PMIX_NSPACE qualifier names another job.  A
 * shell knows only its own job.
 */
#if HAVE_CONFIG_H
#include "config.h"
#endif
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <argz.h>
#include <jansson.h>
#include <flux/core.h>
#include <flux/shell.h>
#include <flux/hostlist.h>
#include <flux/taskmap.h>
#include <flux/idset.h>
#include <pmix.h>
#include <pmix_server.h>

#include "src/common/libutil/strlcpy.h"

#include "codec.h"
#include "infovec.h"
#include "interthread.h"
#include "query.h"

#ifndef PMIX_QUERY_SUPPORTED_KEYS
#define PMIX_QUERY_SUPPORTED_KEYS "pmix.qry.keys"
#endif
#ifndef PMIX_QUERY_QUALIFIERS
#define PMIX_QUERY_QUALIFIERS "pmix.qry.quals"
#endif
#ifndef PMIX_QUERY_RESULTS
#define PMIX_QUERY_RESULTS "pmix.qry.res"
#endif

/* This is a shell service method.
 */
#define PROCS_METHOD "pmix-procs"

/* The standard's status for a query partly answered is 4.0 and later;
 * 3.2 has the older spelling of the same value.
 */
#ifndef PMIX_ERR_PARTIAL_SUCCESS
#define PMIX_ERR_PARTIAL_SUCCESS PMIX_QUERY_PARTIAL_SUCCESS
#endif

struct query {
    flux_shell_t *shell;
    struct interthread *it;
    int shell_rank;
    int shell_size;
    int total_nprocs;
    char nspace[PMIX_MAX_NSLEN + 1];
};

struct query_call {
    struct query *q;
    pmix_proc_t proc;
    pmix_query_t *queries;
    size_t nqueries;
    pmix_info_cbfunc_t cbfunc;
    void *cbdata;
    struct infovec *results;
    flux_future_t *f_procs;     // responses of all shells, or NULL
};

/* This is for the benefit of server callbacks that don't have
 * a way to be passed a user-supplied opaque pointer.
 */
static struct query *global_query_ctx;

/* The server borrows the results until it has packed the reply,
 * then calls this to let them go.
 */
static void query_call_release (void *arg)
{
    struct query_call *qc = arg;
    if (qc) {
        int saved_errno = errno;
        codec_query_array_destroy (qc->queries, qc->nqueries);
        infovec_destroy (qc->results);
        free (qc);
        errno = saved_errno;
    }
}

static struct query_call *query_call_create (struct query *q)
{
    struct query_call *qc;

    if (!(qc = calloc (1, sizeof (*qc)))
        || !(qc->results = infovec_create ())) {
        query_call_release (qc);
        return NULL;
    }
    qc->q = q;
    return qc;
}

/* Return the string value of a qualifier, or NULL if it is not there.
 */
static const char *get_qualifier (const pmix_query_t *query, const char *key)
{
    for (size_t i = 0; i < query->nqual; i++) {
        if (!strcmp (query->qualifiers[i].key, key)
            && query->qualifiers[i].value.type == PMIX_STRING)
            return query->qualifiers[i].value.data.string;
    }
    return NULL;
}

/* Return the command of the job as a string.  The caller must free it.
 */
static char *get_command_line (struct query *q)
{
    json_t *command;
    size_t index;
    json_t *arg;
    char *argz = NULL;
    size_t argz_len = 0;

    if (flux_shell_info_unpack (q->shell,
                                "{s:{s:[{s:o}]}}",
                                "jobspec",
                                "tasks",
                                "command", &command) < 0)
        return NULL;
    json_array_foreach (command, index, arg) {
        const char *s = json_string_value (arg);
        if (!s || argz_add (&argz, &argz_len, s) != 0) {
            free (argz);
            return NULL;
        }
    }
    if (argz)
        argz_stringify (argz, argz_len, ' ');
    return argz;
}

/* Get the seconds that remain until the time limit of the job.
 * Return -1 if the job has no time limit.  A time that does not fit
 * the uint32_t value of the key means no time limit too: a scheduler
 * may write a time far in the future for that (flux-sched#1597).
 */
static int get_time_remaining (struct query *q, uint32_t *valp)
{
    double expiration;
    double remaining;

    if (flux_shell_info_unpack (q->shell,
                                "{s:{s:{s:F}}}",
                                "R",
                                "execution",
                                "expiration", &expiration) < 0
        || expiration == 0.)
        return -1;
    remaining = expiration - flux_reactor_time ();
    if (remaining > (double)UINT32_MAX)
        return -1;
    *valp = remaining > 0. ? (uint32_t)remaining : 0;
    return 0;
}

/* Get an array of [rank, pid, state, exit code] for the tasks of this
 * shell.  Return NULL on failure.
 */
static json_t *get_local_procs (struct query *q)
{
    json_t *procs;
    flux_shell_task_t *task;

    if (!(procs = json_array ()))
        return NULL;
    task = flux_shell_task_first (q->shell);
    while (task) {
        flux_subprocess_t *p = flux_shell_task_subprocess (task);
        int state = PMIX_PROC_STATE_LAUNCH_UNDERWAY;
        int exit_code = 0;
        pid_t pid = 0;
        int rank;

        if (flux_shell_task_info_unpack (task, "{s:i}", "rank", &rank) < 0)
            goto error;
        if (p) {
            pid = flux_subprocess_pid (p);
            switch (flux_subprocess_state (p)) {
                case FLUX_SUBPROCESS_RUNNING:
                    state = PMIX_PROC_STATE_RUNNING;
                    break;
                case FLUX_SUBPROCESS_EXITED:
                    if ((exit_code = flux_subprocess_exit_code (p)) < 0) {
                        state = PMIX_PROC_STATE_ABORTED_BY_SIG;
                        exit_code = 128 + flux_subprocess_signaled (p);
                    }
                    else
                        state = PMIX_PROC_STATE_TERMINATED;
                    break;
                default:
                    break;
            }
        }
        if (json_array_append_new (procs,
                                   json_pack ("[i i i i]",
                                              rank,
                                              pid > 0 ? (int)pid : 0,
                                              state,
                                              exit_code)) < 0)
            goto error;
        task = flux_shell_task_next (q->shell);
    }
    return procs;
error:
    json_decref (procs);
    return NULL;
}

/* Add the procs of one shell to table.
 */
static int add_procs (struct query *q,
                      const char *executable,
                      json_t *procs,
                      pmix_proc_info_t *table,
                      size_t *countp)
{
    const struct hostlist *hl = flux_shell_get_hostlist (q->shell);
    size_t index;
    json_t *entry;

    json_array_foreach (procs, index, entry) {
        pmix_proc_info_t *pi;
        int rank, pid, state, exit_code, nodeid;
        const char *host;

        if (json_unpack (entry,
                         "[i i i i]",
                         &rank,
                         &pid,
                         &state,
                         &exit_code) < 0
            || *countp >= q->total_nprocs
            || (nodeid = taskmap_nodeid (flux_shell_get_taskmap (q->shell),
                                         rank)) < 0
            || !hl
            || !(host = hostlist_nth ((struct hostlist *)hl, nodeid)))
            return -1;
        pi = &table[(*countp)++];
        strlcpy (pi->proc.nspace, q->nspace, sizeof (pi->proc.nspace));
        pi->proc.rank = rank;
        pi->pid = pid;
        pi->state = state;
        pi->exit_code = exit_code;
        if (!(pi->hostname = strdup (host))
            || !(pi->executable_name = strdup (executable)))
            return -1;
    }
    return 0;
}

/* Get the entries for the tasks of a shell that has exited.
 */
static json_t *get_exited_procs (struct query *q, int shell_rank)
{
    const struct idset *ids;
    unsigned int rank;
    json_t *procs;

    if (!(ids = taskmap_taskids (flux_shell_get_taskmap (q->shell),
                                 shell_rank))
        || !(procs = json_array ()))
        return NULL;
    rank = idset_first (ids);
    while (rank != IDSET_INVALID_ID) {
        if (json_array_append_new (procs,
                                   json_pack ("[i i i i]",
                                              rank,
                                              0,
                                              PMIX_PROC_STATE_TERMINATED,
                                              0)) < 0) {
            json_decref (procs);
            return NULL;
        }
        rank = idset_next (ids, rank);
    }
    return procs;
}

/* Set a table of the tasks on this shell, or of all tasks if f is set.
 * f has the responses of all shells.
 */
static int set_proc_table (struct query *q,
                           struct infovec *iv,
                           const char *key,
                           flux_future_t *f)
{
    pmix_proc_info_t *table;
    size_t count = 0;
    const char *executable;

    if (!(table = calloc (q->total_nprocs, sizeof (*table))))
        return -1;
    if (flux_shell_info_unpack (q->shell,
                                "{s:{s:[{s:[s]}]}}",
                                "jobspec",
                                "tasks",
                                "command", &executable) < 0)
        goto error;
    if (f) {
        for (int i = 0; i < q->shell_size; i++) {
            flux_future_t *child;
            char name[16];
            json_t *procs = NULL;
            int rc;

            snprintf (name, sizeof (name), "%d", i);
            child = flux_future_get_child (f, name);
            if (flux_rpc_get_unpack (child, "{s:O}", "procs", &procs) < 0) {
                if (errno != ENOSYS && errno != EHOSTUNREACH) {
                    shell_warn ("error getting the tasks of shell %d: %s",
                                i,
                                future_strerror (child, errno));
                    goto error;
                }
                if (!(procs = get_exited_procs (q, i)))
                    goto error;
            }
            rc = add_procs (q, executable, procs, table, &count);
            json_decref (procs);
            if (rc < 0)
                goto error;
        }
    }
    else {
        json_t *procs = get_local_procs (q);
        int rc = -1;

        if (procs)
            rc = add_procs (q, executable, procs, table, &count);
        json_decref (procs);
        if (rc < 0)
            goto error;
    }
    if (infovec_set_proc_table_new (iv, key, table, count) == 0)
        return 0;
error:
    for (size_t i = 0; i < count; i++) {
        free (table[i].hostname);
        free (table[i].executable_name);
    }
    free (table);
    return -1;
}

/* Set an array with one PMIX_JOB_INFO_ARRAY, for this job.
 */
static int set_nspace_info (struct query *q,
                            struct infovec *iv,
                            const char *key)
{
    struct infovec *job = NULL;
    struct infovec *array = NULL;
    char *cmd = NULL;

    if (!(cmd = get_command_line (q))
        || !(array = infovec_create ())
        || !(job = infovec_create ())
        || infovec_set_str (job, PMIX_NSPACE, q->nspace) < 0
        || infovec_set_str (job, PMIX_CMD_LINE, cmd) < 0
        || infovec_set_u32 (job, PMIX_JOB_SIZE, q->total_nprocs) < 0
        || infovec_set_infovec_new (array, PMIX_JOB_INFO_ARRAY, job) < 0)
        goto error;
    job = NULL; // now in array
    if (infovec_set_infovec_new (iv, key, array) < 0)
        goto error;
    free (cmd);
    return 0;
error:
    infovec_destroy (job);
    infovec_destroy (array);
    free (cmd);
    return -1;
}

static int query_supported_keys (struct query *q,
                                 struct infovec *iv,
                                 const char *key);

/* Look up one key.  Return 0 if answered into iv, -1 if not.
 */
static int query_key (struct query_call *qc,
                      const pmix_query_t *query,
                      const char *key,
                      struct infovec *iv)
{
    struct query *q = qc->q;
    const char *s;

    if (!strcmp (key, PMIX_QUERY_SUPPORTED_KEYS))
        return query_supported_keys (q, iv, key);
    if ((s = get_qualifier (query, PMIX_NSPACE)) && strcmp (s, q->nspace) != 0)
        return -1;
    if (!strcmp (key, PMIX_QUERY_NAMESPACES))
        return infovec_set_str (iv, key, q->nspace);
    if (!strcmp (key, PMIX_QUERY_NAMESPACE_INFO))
        return set_nspace_info (q, iv, key);
    if (!strcmp (key, PMIX_QUERY_LOCAL_PROC_TABLE))
        return set_proc_table (q, iv, key, NULL);
    if (!strcmp (key, PMIX_QUERY_PROC_TABLE))
        return qc->f_procs ? set_proc_table (q, iv, key, qc->f_procs) : -1;
    if (!strcmp (key, PMIX_TIME_REMAINING)) {
        uint32_t val;

        if (get_time_remaining (q, &val) < 0)
            return -1;
        return infovec_set_u32 (iv, key, val);
    }
    return -1;
}

/* The keys that query_key() answers, if there is something to answer.
 */
static const char *supported_keys[] = {
    PMIX_QUERY_SUPPORTED_KEYS,
    PMIX_QUERY_NAMESPACES,
    PMIX_QUERY_NAMESPACE_INFO,
    PMIX_QUERY_LOCAL_PROC_TABLE,
    PMIX_QUERY_PROC_TABLE,
    PMIX_TIME_REMAINING,
};

static int query_supported_keys (struct query *q,
                                 struct infovec *iv,
                                 const char *key)
{
    char *argz = NULL;
    size_t argz_len = 0;

    for (size_t i = 0;
         i < sizeof (supported_keys) / sizeof (supported_keys[0]);
         i++) {
        if (argz_add (&argz, &argz_len, supported_keys[i]) != 0)
            goto error;
    }
    argz_stringify (argz, argz_len, ',');
    if (infovec_set_str_new (iv, key, argz) < 0) // steals argz
        goto error;
    return 0;
error:
    free (argz);
    return -1;
}

/* Create the start of a PMIX_QUERY_RESULTS array: the qualifiers of the
 * query, if there are any.  The qualifiers that flux-pmix uses are strings.
 */
static struct infovec *create_query_results (const pmix_query_t *query)
{
    struct infovec *iv;
    struct infovec *quals = NULL;

    if (!(iv = infovec_create ()))
        return NULL;
    for (size_t i = 0; i < query->nqual; i++) {
        const pmix_info_t *qual = &query->qualifiers[i];

        if (qual->value.type != PMIX_STRING)
            continue;
        if ((!quals && !(quals = infovec_create ()))
            || infovec_set_str (quals, qual->key, qual->value.data.string) < 0)
            goto error;
    }
    if (quals && infovec_set_infovec_new (iv, PMIX_QUERY_QUALIFIERS, quals) < 0)
        goto error;
    return iv;
error:
    infovec_destroy (quals);
    infovec_destroy (iv);
    return NULL;
}

/* Look up all keys and answer the query.
 */
static void query_answer (struct query_call *qc)
{
    size_t nkeys = 0;
    size_t nfound = 0;
    int rc;

    for (size_t i = 0; i < qc->nqueries; i++) {
        pmix_query_t *query = &qc->queries[i];
        struct infovec *iv = qc->results;
        size_t found = 0;

        if (qc->nqueries > 1 && !(iv = create_query_results (query))) {
            rc = PMIX_ERR_NOMEM;
            goto done;
        }
        for (size_t j = 0; query->keys && query->keys[j]; j++) {
            nkeys++;
            if (query_key (qc, query, query->keys[j], iv) == 0)
                found++;
            else
                shell_debug ("query_upcall from %s.%d: %s not found",
                             qc->proc.nspace,
                             qc->proc.rank,
                             query->keys[j]);
        }
        nfound += found;
        if (qc->nqueries > 1
            && (found == 0
                || infovec_set_infovec_new (qc->results,
                                            PMIX_QUERY_RESULTS,
                                            iv) < 0))
            infovec_destroy (iv);
    }
    /* Standard 7.1.2: SUCCESS when all keys were found, PARTIAL_SUCCESS
     * when some were, NOT_FOUND when none.  The server packs the
     * array as is; a 5.0.7 or later client takes the partial one.
     */
    if (nfound == nkeys)
        rc = PMIX_SUCCESS;
    else if (nfound > 0)
        rc = PMIX_ERR_PARTIAL_SUCCESS;
    else
        rc = PMIX_ERR_NOT_FOUND;
done:
    /* The server can release the call in its own thread.  Destroy the
     * future here, in the shell thread.
     */
    flux_future_destroy (qc->f_procs);
    qc->f_procs = NULL;
    if (qc->cbfunc) {
        qc->cbfunc (rc,
                    infovec_info (qc->results),
                    infovec_count (qc->results),
                    qc->cbdata,
                    query_call_release,
                    qc);
    }
    else
        query_call_release (qc);
}

/* Return true if a query asks for the tasks of all shells.
 */
static bool needs_all_procs (struct query_call *qc)
{
    for (size_t i = 0; i < qc->nqueries; i++) {
        char **keys = qc->queries[i].keys;
        for (size_t j = 0; keys && keys[j]; j++) {
            if (!strcmp (keys[j], PMIX_QUERY_PROC_TABLE))
                return true;
        }
    }
    return false;
}

/* All shells have answered, or failed to.  set_proc_table() looks at each
 * response.
 */
static void procs_continuation (flux_future_t *f, void *arg)
{
    query_answer (arg);
}

/* Ask all shells for their tasks, and then answer.
 */
static int request_all_procs (struct query_call *qc)
{
    struct query *q = qc->q;
    flux_future_t *cf;

    if (!(cf = flux_future_wait_all_create ()))
        return -1;
    flux_future_set_flux (cf, flux_shell_get_flux (q->shell));
    for (int i = 0; i < q->shell_size; i++) {
        flux_future_t *f;
        char name[16];

        snprintf (name, sizeof (name), "%d", i);
        if (!(f = flux_shell_rpc_pack (q->shell, PROCS_METHOD, i, 0, "{}"))
            || flux_future_push (cf, name, f) < 0) {
            flux_future_destroy (f);
            goto error;
        }
    }
    if (flux_future_then (cf, -1., procs_continuation, qc) < 0)
        goto error;
    qc->f_procs = cf;
    return 0;
error:
    flux_future_destroy (cf);
    return -1;
}

/* Another shell asks for the tasks of this shell.
 */
static void procs_request_cb (flux_t *h,
                              flux_msg_handler_t *mh,
                              const flux_msg_t *msg,
                              void *arg)
{
    struct query *q = arg;
    json_t *procs;

    if (!(procs = get_local_procs (q))
        || flux_respond_pack (h, msg, "{s:O}", "procs", procs) < 0) {
        if (flux_respond_error (h, msg, errno ? errno : ENOMEM, NULL) < 0)
            shell_warn ("error responding to %s", PROCS_METHOD);
    }
    json_decref (procs);
}

static void query_shell_cb (const flux_msg_t *msg, void *arg)
{
    struct query *q = arg;
    json_t *xproc;
    json_t *xqueries;
    json_t *xcbfunc;
    json_t *xcbdata;
    struct query_call *qc;

    /* The requesting process is waiting on this answer, and the only
     * thing that will give it one is cbfunc: the server callback has
     * already returned PMIX_SUCCESS, so openpmix will not release
     * the request itself.  Decode the callback before anything that
     * can fail, so a bad message cannot leave the request outstanding.
     * cbfunc is decoded after cbdata, so if cbfunc is set, it can be
     * called.
     */
    if (!(qc = query_call_create (q))
        || flux_msg_unpack (msg,
                            "{s:o s:o s:o s:o}",
                            "proc", &xproc,
                            "queries", &xqueries,
                            "cbfunc", &xcbfunc,
                            "cbdata", &xcbdata) < 0
        || codec_pointer_decode (xcbdata, &qc->cbdata) < 0
        || codec_pointer_decode (xcbfunc, (void **)&qc->cbfunc) < 0) {
        shell_warn ("error unpacking query_upcall interthread message");
        if (qc && qc->cbfunc)
            qc->cbfunc (PMIX_ERROR, NULL, 0, qc->cbdata, NULL, NULL);
        query_call_release (qc);
        return;
    }
    if (codec_proc_decode (xproc, &qc->proc) < 0
        || codec_query_array_decode (xqueries,
                                     &qc->queries,
                                     &qc->nqueries) < 0) {
        shell_warn ("error decoding query_upcall interthread message");
        if (qc->cbfunc)
            qc->cbfunc (PMIX_ERROR, NULL, 0, qc->cbdata, NULL, NULL);
        query_call_release (qc);
        return;
    }
    if (!needs_all_procs (qc) || request_all_procs (qc) < 0)
        query_answer (qc);
}

int query_server_cb (pmix_proc_t *proc,
                     pmix_query_t *queries,
                     size_t nqueries,
                     pmix_info_cbfunc_t cbfunc,
                     void *cbdata)
{
    struct query *q = global_query_ctx;
    json_t *xproc  = NULL;
    json_t *xqueries = NULL;
    json_t *xcbfunc = NULL;
    json_t *xcbdata = NULL;
    int rc = PMIX_SUCCESS;

    if (!(xproc = codec_proc_encode (proc))
        || !(xqueries = codec_query_array_encode (queries, nqueries))
        || !(xcbfunc = codec_pointer_encode (cbfunc))
        || !(xcbdata = codec_pointer_encode (cbdata))
        || interthread_send_pack (q->it,
                                  "query_upcall",
                                  "{s:O s:O s:O s:O}",
                                  "proc", xproc,
                                  "queries", xqueries,
                                  "cbfunc", xcbfunc,
                                  "cbdata", xcbdata) < 0) {
        fprintf (stderr, "error sending query_upcall interthread message\n");
        rc = PMIX_ERROR;
    }
    json_decref (xproc);
    json_decref (xqueries);
    json_decref (xcbfunc);
    json_decref (xcbdata);
    return rc;
}

void query_destroy (struct query *q)
{
    if (q) {
        int saved_errno = errno;
        free (q);
        errno = saved_errno;
        global_query_ctx = NULL;
    }
}

struct query *query_create (flux_shell_t *shell, struct interthread *it)
{
    struct query *q;
    flux_jobid_t id;

    if (!(q = calloc (1, sizeof (*q))))
        return NULL;
    q->shell = shell;
    q->it = it;
    if (flux_shell_info_unpack (shell,
                                "{s:I s:i s:i s:i}",
                                "jobid", &id,
                                "rank", &q->shell_rank,
                                "size", &q->shell_size,
                                "ntasks", &q->total_nprocs) < 0
        || flux_job_id_encode (id, "f58", q->nspace, sizeof (q->nspace)) < 0)
        goto error;
    if (interthread_register (it, "query_upcall", query_shell_cb, q) < 0)
        goto error;
    if (flux_shell_service_register (shell,
                                     PROCS_METHOD,
                                     procs_request_cb,
                                     q) < 0)
        goto error;
    global_query_ctx = q;
    return q;
error:
    query_destroy (q);
    return NULL;
}

// vi:ts=4 sw=4 expandtab
