/************************************************************\
 * Copyright 2021 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* dmodex.c - handle direct_modex callback from openpmix server
 *
 * A direct modex is a get of a key that a proc on another node has
 * committed, but that no fence has exchanged.  The server calls the
 * direct_modex callback once for each such proc.
 *
 * The requesting shell sends a pmix-dmodex RPC to the shell that hosts
 * the proc.  That shell calls PMIx_server_dmodex_request().  Its server
 * returns all data that the proc has committed.  If the proc has not
 * committed yet, the server holds the request until the first commit.
 * The hosting shell responds with the data.  The requesting shell gives
 * the data to the server callback.
 *
 * Each callback from openpmix runs in the server thread.  The plugin
 * sends each one to the shell thread through interthread.  All flux
 * work occurs in the shell thread.
 *
 * A request must not wait forever for a proc that will never commit:
 * - If the get has PMIX_TIMEOUT, the RPC has the same timeout.
 * - If the task of the proc exits, the hosting shell responds to the
 *   pending requests for it with PMIX_ERR_NOT_FOUND.  openpmix 7.0 does
 *   this by itself.  Earlier versions keep the request until the job
 *   ends.
 * - When a shell exits, it responds to the pending requests of other
 *   shells.
 * - If the hosting shell has exited, the RPC fails with ENOSYS.  The
 *   requester gets PMIX_ERR_NOT_FOUND.
 *
 * A request can arrive while the hosting shell exits.  The shell
 * unregisters its service before it destroys the plugins, and runs its
 * reactor until the broker confirms.  Thus, the request reaches this
 * plugin.  flux-core before 0.92.0 drops such a request.
 */

#if HAVE_CONFIG_H
#include "config.h"
#endif
#include <stdint.h>
#include <jansson.h>
#include <flux/core.h>
#include <flux/shell.h>
#include <flux/taskmap.h>
#include <pmix.h>
#include <pmix_server.h>

#include "codec.h"
#include "interthread.h"

#include "dmodex.h"

#define DMODEX_SERVICE "pmix-dmodex"

/* A request from this shell's server, waiting for a pmix-dmodex
 * response from the hosting shell.
 */
struct dmodex_call {
    struct dmodex *dx;
    pmix_proc_t proc;
    int shell_rank;
    pmix_modex_cbfunc_t cbfunc;
    void *cbdata;
    flux_future_t *f;
    struct dmodex_call *next;
};

/* A pmix-dmodex request from another shell, waiting for this shell's
 * server to return the data of a local proc.
 */
struct dmodex_serve {
    struct dmodex *dx;
    uintptr_t id;
    pmix_proc_t proc;
    const flux_msg_t *msg;
    struct dmodex_serve *next;
};

struct dmodex {
    flux_shell_t *shell;
    struct interthread *it;
    char nspace[PMIX_MAX_NSLEN + 1];
    struct dmodex_call *calls;
    struct dmodex_serve *serves;
    uintptr_t next_id;
};

/* This is for the benefit of server callbacks that don't have
 * a way to be passed a user-supplied opaque pointer.  It is valid
 * while the server thread runs.
 */
static struct dmodex *global_dmodex_ctx;

static void dmodex_call_destroy (struct dmodex_call *dxcall)
{
    if (dxcall) {
        int saved_errno = errno;
        flux_future_destroy (dxcall->f);
        free (dxcall);
        errno = saved_errno;
    };
}

static void dmodex_serve_destroy (struct dmodex_serve *ds)
{
    if (ds) {
        int saved_errno = errno;
        flux_msg_decref (ds->msg);
        free (ds);
        errno = saved_errno;
    }
}

static void calls_unlink (struct dmodex *dx, struct dmodex_call *dxcall)
{
    struct dmodex_call **pp;

    for (pp = &dx->calls; *pp != NULL; pp = &(*pp)->next) {
        if (*pp == dxcall) {
            *pp = dxcall->next;
            return;
        }
    }
}

static void serves_unlink (struct dmodex *dx, struct dmodex_serve *ds)
{
    struct dmodex_serve **pp;

    for (pp = &dx->serves; *pp != NULL; pp = &(*pp)->next) {
        if (*pp == ds) {
            *pp = ds->next;
            return;
        }
    }
}

/* Find the shell rank that hosts proc 'rank', or return -1 if not found.
 * Use the taskmap.  The ranks of a shell are not always consecutive,
 * for example with --taskmap=cyclic.
 */
static int lookup_shell_rank (flux_shell_t *shell, int rank)
{
    const struct taskmap *map;
    int shell_rank;

    if (!(map = flux_shell_get_taskmap (shell))
        || (shell_rank = taskmap_nodeid (map, rank)) < 0) {
        errno = ENOENT;
        return -1;
    }
    return shell_rank;
}

/* Return the PMIX_TIMEOUT value in info in seconds, or -1 if there
 * is none.  The Standard says that 0 means no timeout.
 */
static double get_timeout (const pmix_info_t *info, size_t ninfo)
{
    for (size_t i = 0; i < ninfo; i++) {
        if (!strcmp (info[i].key, PMIX_TIMEOUT)) {
            int t = -1;
            if (info[i].value.type == PMIX_INT)
                t = info[i].value.data.integer;
            else if (info[i].value.type == PMIX_UINT32)
                t = info[i].value.data.uint32;
            return t > 0 ? t : -1;
        }
    }
    return -1;
}

/* Give the result of a request to the server, and destroy the request.
 * The server reads data later in its own thread.  Then it calls the
 * release function.  Thus, give it ownership of data.  data must come
 * from malloc().
 */
static void dmodex_call_finish (struct dmodex_call *dxcall,
                                int status,
                                void *data,
                                size_t ndata)
{
    if (status != PMIX_SUCCESS) {
        shell_warn ("direct modex for %s.%d on shell rank %d: %s",
                    dxcall->proc.nspace,
                    dxcall->proc.rank,
                    dxcall->shell_rank,
                    PMIx_Error_string (status));
    }
    dxcall->cbfunc (status, data, ndata, dxcall->cbdata, free, data);
    calls_unlink (dxcall->dx, dxcall);
    dmodex_call_destroy (dxcall);
}

/* The hosting shell responded.  The response has the server status.
 * On success, it also has the data.  Convert an RPC error to a status.
 */
static void dmodex_response_cb (flux_future_t *f, void *arg)
{
    struct dmodex_call *dxcall = arg;
    int status;
    json_t *xdata = NULL;
    void *data = NULL;
    size_t ndata = 0;

    if (flux_rpc_get_unpack (f,
                             "{s:i s?o}",
                             "status", &status,
                             "data", &xdata) < 0) {
        int saved_errno = errno;
        /* ENOSYS: the hosting shell has exited, so the data of its
         * procs is gone.  Report that like a task that exited.
         */
        if (saved_errno == ETIMEDOUT)
            status = PMIX_ERR_TIMEOUT;
        else if (saved_errno == ENOSYS || saved_errno == EHOSTUNREACH)
            status = PMIX_ERR_NOT_FOUND;
        else {
            shell_warn ("%s request failed: %s",
                        DMODEX_SERVICE,
                        future_strerror (f, saved_errno));
            status = PMIX_ERROR;
        }
    }
    else if (status == PMIX_SUCCESS && xdata
             && codec_data_decode (xdata, &data, &ndata) < 0) {
        status = PMIX_ERROR;
    }
    dmodex_call_finish (dxcall, status, data, ndata);
}

static void dmodex_shell_cb (const flux_msg_t *msg, void *arg)
{
    struct dmodex *dx = arg;
    json_t *xproc;
    json_t *xinfo;
    json_t *xcbfunc;
    json_t *xcbdata;
    pmix_info_t *info = NULL;
    size_t ninfo = 0;
    struct dmodex_call *dxcall;
    int rc;

    /* The requesting process is waiting on this blob, and the only thing
     * that will answer it is cbfunc: the server callback has already
     * returned PMIX_SUCCESS, so openpmix will not release the request
     * itself.  Decode the callback before anything that can fail, so a
     * bad message cannot leave the request outstanding.
     */
    if (!(dxcall = calloc (1, sizeof (*dxcall)))
        || flux_msg_unpack (msg,
                            "{s:o s:o s:o s:o}",
                            "proc", &xproc,
                            "info", &xinfo,
                            "cbfunc", &xcbfunc,
                            "cbdata", &xcbdata) < 0
        || codec_pointer_decode (xcbfunc, (void **)&dxcall->cbfunc) < 0
        || codec_pointer_decode (xcbdata, &dxcall->cbdata) < 0
        || dxcall->cbfunc == NULL) {
        shell_warn ("error unpacking dmodex_upcall interthread message");
        free (dxcall);
        return;
    }
    dxcall->dx = dx;
    dxcall->next = dx->calls;
    dx->calls = dxcall;

    if (codec_proc_decode (xproc, &dxcall->proc) < 0
        || codec_info_array_decode (xinfo, &info, &ninfo) < 0) {
        shell_warn ("error decoding dmodex_upcall interthread message");
        dxcall->cbfunc (PMIX_ERROR, NULL, 0, dxcall->cbdata, NULL, NULL);
        calls_unlink (dx, dxcall);
        dmodex_call_destroy (dxcall);
        return;
    }
    if ((dxcall->shell_rank = lookup_shell_rank (dx->shell,
                                                 dxcall->proc.rank)) < 0) {
        rc = PMIX_ERR_PROC_ENTRY_NOT_FOUND;
        goto error;
    }
    if (!(dxcall->f = flux_shell_rpc_pack (dx->shell,
                                           DMODEX_SERVICE,
                                           dxcall->shell_rank,
                                           0,
                                           "{s:i}",
                                           "rank", dxcall->proc.rank))
        || flux_future_then (dxcall->f,
                             get_timeout (info, ninfo),
                             dmodex_response_cb,
                             dxcall) < 0) {
        rc = PMIX_ERROR;
        goto error;
    }
    codec_info_array_destroy (info, ninfo);
    return;
error:
    codec_info_array_destroy (info, ninfo);
    dmodex_call_finish (dxcall, rc, NULL, 0);
}

int dmodex_server_cb (const pmix_proc_t *proc,
                      const pmix_info_t info[],
                      size_t ninfo,
                      pmix_modex_cbfunc_t cbfunc,
                      void *cbdata)
{
    struct dmodex *dx = global_dmodex_ctx;
    json_t *xproc  = NULL;
    json_t *xinfo = NULL;
    json_t *xcbfunc = NULL;
    json_t *xcbdata = NULL;
    int rc = PMIX_SUCCESS;

    if (!(xproc = codec_proc_encode (proc))
        || !(xinfo = codec_info_array_encode (info, ninfo))
        || !(xcbfunc = codec_pointer_encode (cbfunc))
        || !(xcbdata = codec_pointer_encode (cbdata))
        || interthread_send_pack (dx->it,
                                  "dmodex_upcall",
                                  "{s:O s:O s:O s:O}",
                                  "proc", xproc,
                                  "info", xinfo,
                                  "cbfunc", xcbfunc,
                                  "cbdata", xcbdata) < 0) {
        fprintf (stderr, "error sending dmodex_upcall interthread message\n");
        rc = PMIX_ERROR;
    }
    json_decref (xproc);
    json_decref (xinfo);
    json_decref (xcbfunc);
    json_decref (xcbdata);
    return rc;
}

/* Respond to a pmix-dmodex request with a server status and data,
 * and destroy it.
 */
static void dmodex_serve_finish (struct dmodex_serve *ds,
                                 int status,
                                 const void *data,
                                 size_t ndata)
{
    flux_t *h = flux_shell_get_flux (ds->dx->shell);
    json_t *xdata = NULL;
    int rc;

    if (status == PMIX_SUCCESS && !(xdata = codec_data_encode (data, ndata)))
        status = PMIX_ERR_NOMEM;
    if (xdata)
        rc = flux_respond_pack (h,
                                ds->msg,
                                "{s:i s:O}",
                                "status", status,
                                "data", xdata);
    else
        rc = flux_respond_pack (h, ds->msg, "{s:i}", "status", status);
    if (rc < 0)
        shell_warn ("error responding to %s request", DMODEX_SERVICE);
    json_decref (xdata);
    serves_unlink (ds->dx, ds);
    dmodex_serve_destroy (ds);
}

/* PMIx_server_dmodex_request() callback.  It runs in the server thread.
 * Thus, send the result to the shell thread.  openpmix frees data after
 * this returns.  Thus, the message must carry a copy.
 *
 * cbdata is the id of the request, not a pointer to it.  The shell
 * thread can answer and free the request first.  For example, openpmix
 * 7.0 calls this when the client disconnects, and the shell can handle
 * the task exit before that.
 */
static void dmodex_request_cb (pmix_status_t status,
                               char *data,
                               size_t ndata,
                               void *cbdata)
{
    struct dmodex *dx = global_dmodex_ctx;
    uintptr_t id = (uintptr_t)cbdata;
    json_t *xdata = NULL;

    if (!(xdata = codec_data_encode (data, ndata))
        || interthread_send_pack (dx->it,
                                  "dmodex_reply",
                                  "{s:i s:O s:I}",
                                  "status", status,
                                  "data", xdata,
                                  "id", (json_int_t)id) < 0)
        fprintf (stderr, "error sending dmodex_reply interthread message\n");
    json_decref (xdata);
}

/* Find the pending request with id.  If it is not there, the request
 * has an answer already, for example because the task exited.
 */
static struct dmodex_serve *serves_lookup (struct dmodex *dx, uintptr_t id)
{
    for (struct dmodex_serve *ds = dx->serves; ds != NULL; ds = ds->next) {
        if (ds->id == id)
            return ds;
    }
    return NULL;
}

static void dmodex_reply_cb (const flux_msg_t *msg, void *arg)
{
    struct dmodex *dx = arg;
    json_t *xdata;
    json_int_t id;
    int status;
    struct dmodex_serve *ds;
    void *data = NULL;
    size_t ndata = 0;

    if (flux_msg_unpack (msg,
                         "{s:i s:o s:I}",
                         "status", &status,
                         "data", &xdata,
                         "id", &id) < 0) {
        shell_warn ("error unpacking dmodex_reply interthread message");
        return;
    }
    if (!(ds = serves_lookup (dx, (uintptr_t)id)))
        return;
#ifdef PMIX_ERR_LOST_CONNECTION
    /* openpmix 7.0 reports a task that exits without a commit with this
     * status.  Report NOT_FOUND, like the shell does for other versions.
     */
    if (status == PMIX_ERR_LOST_CONNECTION)
        status = PMIX_ERR_NOT_FOUND;
#endif
    if (status == PMIX_SUCCESS
        && codec_data_decode (xdata, &data, &ndata) < 0)
        status = PMIX_ERR_NOMEM;
    dmodex_serve_finish (ds, status, data, ndata);
    free (data);
}

/* pmix-dmodex request from another shell for the data of a local proc.
 */
static void dmodex_request_handler (flux_t *h,
                                    flux_msg_handler_t *mh,
                                    const flux_msg_t *msg,
                                    void *arg)
{
    struct dmodex *dx = arg;
    struct dmodex_serve *ds;
    int rank;
    int rc;

    if (flux_request_unpack (msg, NULL, "{s:i}", "rank", &rank) < 0) {
        if (flux_respond_error (h, msg, errno, NULL) < 0)
            shell_warn ("error responding to %s request", DMODEX_SERVICE);
        return;
    }
    if (!(ds = calloc (1, sizeof (*ds)))) {
        if (flux_respond_error (h, msg, ENOMEM, NULL) < 0)
            shell_warn ("error responding to %s request", DMODEX_SERVICE);
        return;
    }
    ds->dx = dx;
    ds->id = dx->next_id++;
    ds->msg = flux_msg_incref (msg);
    ds->proc.rank = rank;
    snprintf (ds->proc.nspace, sizeof (ds->proc.nspace), "%s", dx->nspace);
    ds->next = dx->serves;
    dx->serves = ds;

    rc = PMIx_server_dmodex_request (&ds->proc,
                                     dmodex_request_cb,
                                     (void *)ds->id);
    if (rc != PMIX_SUCCESS)
        dmodex_serve_finish (ds, rc, NULL, 0);
}

/* A local task exited.  If it did not commit, openpmix before 7.0 keeps
 * the requests for its data until the job ends.  Thus, answer those
 * requests now.  The list does not have requests that the server
 * answered.
 */
void dmodex_task_exit (struct dmodex *dx, int rank)
{
    struct dmodex_serve *ds = dx->serves;

    while (ds) {
        struct dmodex_serve *next = ds->next;
        if ((int)ds->proc.rank == rank)
            dmodex_serve_finish (ds, PMIX_ERR_NOT_FOUND, NULL, 0);
        ds = next;
    }
}

void dmodex_destroy (struct dmodex *dx)
{
    if (dx) {
        int saved_errno = errno;
        /* The server is finalized.  Do not call its callbacks.  Its
         * clients have gone too.
         */
        while (dx->calls) {
            struct dmodex_call *dxcall = dx->calls;
            dx->calls = dxcall->next;
            dmodex_call_destroy (dxcall);
        }
        /* Other shells still wait for these responses.
         */
        while (dx->serves)
            dmodex_serve_finish (dx->serves, PMIX_ERR_NOT_FOUND, NULL, 0);
        free (dx);
        errno = saved_errno;
        global_dmodex_ctx = NULL;
    }
}

struct dmodex *dmodex_create (flux_shell_t *shell,
                              struct interthread *it,
                              const char *nspace)
{
    struct dmodex *dx;

    if (!(dx = calloc (1, sizeof (*dx))))
        return NULL;
    dx->shell = shell;
    dx->it = it;
    snprintf (dx->nspace, sizeof (dx->nspace), "%s", nspace);
    if (interthread_register (it, "dmodex_upcall", dmodex_shell_cb, dx) < 0
        || interthread_register (it, "dmodex_reply", dmodex_reply_cb, dx) < 0
        || flux_shell_service_register (shell,
                                        DMODEX_SERVICE,
                                        dmodex_request_handler,
                                        dx) < 0)
        goto error;
    global_dmodex_ctx = dx;
    return dx;
error:
    dmodex_destroy (dx);
    return NULL;
}

// vi:ts=4 sw=4 expandtab
