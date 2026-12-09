/************************************************************\
 * Copyright 2021 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* notify.c - event notification
 *
 * Logging
 * -------
 * The shell registers a default event handler with its own server.  Any
 * event that reaches it (from openpmix internals or from users) is
 * logged to the shell's stderr via shell_warn().  An event that another
 * shell relayed here is not logged again; the shell of the source has
 * logged it.
 *
 * Relay
 * -----
 * When a client calls PMIx_Notify_event() with a range wider than
 * PMIX_RANGE_LOCAL, its server delivers the event to the local clients
 * and then passes it to the host with the notify_event callback
 * (standard 16.3.11), so that the host can deliver it to the other
 * servers in the range.  As in PRRTE, the callback moves the event to
 * the shell thread, which sends it to the pmix-notify service of each
 * other shell in the range.  That shell gives it to its own server with
 * PMIx_Notify_event(), which delivers it to the local clients in the
 * range.  The relayed event carries NOTIFY_RELAYED in its info, so that
 * it is never passed on again.
 *
 * A shell knows only its job, so PMIX_RANGE_SESSION and
 * PMIX_RANGE_GLOBAL reach the job's tasks, like PMIX_RANGE_NAMESPACE.
 * PMIX_RANGE_CUSTOM reaches the shells that host the procs listed in
 * PMIX_EVENT_CUSTOM_RANGE.  PMIX_RANGE_PROC_LOCAL and PMIX_RANGE_RM are
 * not relayed.
 *
 * The events are sent directly to each shell without a response.  A
 * shell whose tasks have exited may be gone, and then it misses the
 * event, but the others do not.
 */

#if HAVE_CONFIG_H
#include "config.h"
#endif
#include <jansson.h>
#include <flux/core.h>
#include <flux/shell.h>
#include <flux/taskmap.h>
#include <flux/idset.h>
#include <pmix.h>
#include <pmix_server.h>

#include "codec.h"
#include "interthread.h"

#include "notify.h"

/* Shell service method that receives events from other shells.
 */
#define NOTIFY_SERVICE "pmix-notify"

/* Info key that marks an event that a shell relayed.
 */
#define NOTIFY_RELAYED "flux.notify.relayed"

struct notify {
    flux_shell_t *shell;
    struct interthread *it;
    char nspace[PMIX_MAX_NSLEN + 1];
    int shell_rank;
    int shell_size;
    int id;
};

/* An event given to the local server.  It is freed when the server
 * calls back.  The server may use the source and info until then.
 */
struct notify_delivery {
    pmix_proc_t source;
    pmix_info_t *info;
    size_t ninfo;
};

/* This is for the benefit of server callbacks that don't have
 * a way to be passed a user-supplied opaque pointer.
 */
static struct notify *global_notify_ctx;

/* A short name of a relayed range for the trace.
 * PMIx_Data_range_string() gives a sentence.
 */
static const char *range_name (pmix_data_range_t range)
{
    switch (range) {
        case PMIX_RANGE_NAMESPACE:
            return "namespace";
        case PMIX_RANGE_SESSION:
            return "session";
        case PMIX_RANGE_GLOBAL:
            return "global";
        case PMIX_RANGE_CUSTOM:
            return "custom";
        default: // PMIX_RANGE_UNDEF, the only other relayed range
            return "undef";
    }
}

static bool is_relayed (const pmix_info_t *info, size_t ninfo)
{
    for (size_t i = 0; i < ninfo; i++) {
        if (!strcmp (info[i].key, NOTIFY_RELAYED))
            return true;
    }
    return false;
}

/* Log an event that the default handler got.
 */
static void notify_shell_cb (const flux_msg_t *msg, void *arg)
{
    int status;
    json_t *xsource;
    const char *message = NULL;
    pmix_proc_t source;

    if (flux_msg_unpack (msg,
                         "{s:i s:o s?s}",
                         "status", &status,
                         "source", &xsource,
                         "message", &message) < 0
        || codec_proc_decode (xsource, &source) < 0) {
        shell_warn ("error unpacking interthread notify_upcall message");
        return;
    }
    shell_warn ("notify source=%s.%d event-status=%d%s%s",
               source.nspace,
               source.rank,
               status,
               message ? " " : "",
               message ? message : "");
}

/* Default event handler of the shell's server.  It sees every event
 * that the server delivers.  Send what the log needs to the shell
 * thread, and complete the event at once.  The server calls the next
 * handler and releases the event only after cbfunc, so a failure here
 * must not keep it from being called.  The info can have types that the
 * codec does not know, so it is not sent.
 * N.B. This runs in the openpmix server thread.  Use fprintf(), not the
 * shell's logging functions, which are not thread safe.
 */
static void notify_server_cb (size_t evhdlr_registration_id,
                             pmix_status_t status,
                             const pmix_proc_t *source,
                             pmix_info_t info[],
                             size_t ninfo,
                             pmix_info_t results[],
                             size_t nresults,
                             pmix_event_notification_cbfunc_fn_t cbfunc,
                             void *cbdata)
{
    struct notify *notify = global_notify_ctx;
    const char *message = NULL;
    json_t *xsource = NULL;

    if (notify && !is_relayed (info, ninfo)) {
        for (size_t i = 0; i < ninfo; i++) {
            if (!strcmp (info[i].key, PMIX_EVENT_TEXT_MESSAGE)
                && info[i].value.type == PMIX_STRING)
                message = info[i].value.data.string;
        }
        if (!(xsource = codec_proc_encode (source))
            || interthread_send_pack (notify->it,
                                      "notify_upcall",
                                      "{s:i s:O s:s*}",
                                      "status", status,
                                      "source", xsource,
                                      "message", message) < 0)
            fprintf (stderr, "error sending notify_upcall interthread message\n");
        json_decref (xsource);
    }
    if (cbfunc)
        cbfunc (PMIX_EVENT_ACTION_COMPLETE, NULL, 0, NULL, NULL, cbdata);
}

/* Info that the server of the source adds for itself.  It describes
 * the request, not the event, and PMIX_SERVER_INTERNAL_NOTIFY makes
 * another server drop the event as one it has seen.
 */
static const char *server_keys[] = {
    "pmix.srvr.internal.notify", // PMIX_SERVER_INTERNAL_NOTIFY
    PMIX_USERID,
    PMIX_GRPID,
    "pmix.req.pid", // PMIX_REQUESTOR_PID, 7.0
};

static bool is_server_key (const char *key)
{
    for (size_t i = 0; i < sizeof (server_keys) / sizeof (server_keys[0]); i++) {
        if (!strcmp (key, server_keys[i]))
            return true;
    }
    return false;
}

/* Encode the info of an event for other shells.  Leave out the keys
 * that the server of the source added, and the entries that the codec
 * cannot encode.  Return NULL on failure.
 */
static json_t *info_encode (const pmix_info_t *info, size_t ninfo)
{
    json_t *a;

    if (!(a = json_array ()))
        return NULL;
    for (size_t i = 0; i < ninfo; i++) {
        json_t *o;

        if (is_server_key (info[i].key) || !(o = codec_info_array_encode (&info[i], 1)))
            continue;
        if (json_array_extend (a, o) < 0) {
            json_decref (o);
            json_decref (a);
            return NULL;
        }
        json_decref (o);
    }
    return a;
}

/* Add the shells that host the procs in PMIX_EVENT_CUSTOM_RANGE to
 * shells.  A proc in another namespace is not in this job.  Return 0 on
 * success, -1 on failure.
 */
static int add_custom_range (struct notify *notify,
                             const pmix_info_t *info,
                             size_t ninfo,
                             struct idset *shells)
{
    const struct taskmap *map = flux_shell_get_taskmap (notify->shell);

    for (size_t i = 0; i < ninfo; i++) {
        const pmix_proc_t *procs;
        size_t nprocs;

        if (strcmp (info[i].key, PMIX_EVENT_CUSTOM_RANGE) != 0)
            continue;
        if (info[i].value.type == PMIX_PROC) {
            procs = info[i].value.data.proc;
            nprocs = 1;
        }
        else if (info[i].value.type == PMIX_DATA_ARRAY
                 && info[i].value.data.darray
                 && info[i].value.data.darray->type == PMIX_PROC) {
            procs = info[i].value.data.darray->array;
            nprocs = info[i].value.data.darray->size;
        }
        else
            continue;
        for (size_t j = 0; j < nprocs; j++) {
            int nodeid;

            if (strcmp (procs[j].nspace, notify->nspace) != 0)
                continue;
            if (procs[j].rank == PMIX_RANK_WILDCARD) {
                if (idset_range_set (shells, 0, notify->shell_size - 1) < 0)
                    return -1;
                continue;
            }
            if (!map || (nodeid = taskmap_nodeid (map, procs[j].rank)) < 0)
                continue;
            if (idset_set (shells, nodeid) < 0)
                return -1;
        }
    }
    return 0;
}

/* Find the other shells in the range of an event.
 * Return an idset, which may be empty, or NULL on failure.
 */
static struct idset *range_shells (struct notify *notify,
                                   pmix_data_range_t range,
                                   const pmix_info_t *info,
                                   size_t ninfo)
{
    struct idset *shells;

    if (!(shells = idset_create (notify->shell_size, 0)))
        return NULL;
    switch (range) {
        case PMIX_RANGE_UNDEF: // no range given: treat it as global
        case PMIX_RANGE_NAMESPACE:
        case PMIX_RANGE_SESSION:
        case PMIX_RANGE_GLOBAL:
            if (idset_range_set (shells, 0, notify->shell_size - 1) < 0)
                goto error;
            break;
        case PMIX_RANGE_CUSTOM:
            if (add_custom_range (notify, info, ninfo, shells) < 0)
                goto error;
            break;
        default: // PMIX_RANGE_LOCAL, PMIX_RANGE_PROC_LOCAL, PMIX_RANGE_RM
            break;
    }
    (void)idset_clear (shells, notify->shell_rank);
    return shells;
error:
    idset_destroy (shells);
    return NULL;
}

/* An event from the local server, to be sent to the other shells in
 * its range.
 */
static void notify_relay_cb (const flux_msg_t *msg, void *arg)
{
    struct notify *notify = arg;
    int status;
    int range;
    json_t *xsource;
    json_t *xinfo;
    pmix_info_t *info = NULL;
    size_t ninfo = 0;
    struct idset *shells = NULL;
    unsigned int rank;

    if (flux_msg_unpack (msg,
                         "{s:i s:o s:i s:o}",
                         "status", &status,
                         "source", &xsource,
                         "range", &range,
                         "info", &xinfo) < 0
        || codec_info_array_decode (xinfo, &info, &ninfo) < 0) {
        shell_warn ("error unpacking interthread notify_relay message");
        goto done;
    }
    if (!(shells = range_shells (notify, range, info, ninfo))) {
        shell_warn ("error finding the shells for an event");
        goto done;
    }
    rank = idset_first (shells);
    while (rank != IDSET_INVALID_ID) {
        flux_future_t *f;

        if (!(f = flux_shell_rpc_pack (notify->shell,
                                       NOTIFY_SERVICE,
                                       rank,
                                       FLUX_RPC_NORESPONSE,
                                       "{s:i s:O s:i s:O}",
                                       "status", status,
                                       "source", xsource,
                                       "range", range,
                                       "info", xinfo)))
            shell_warn ("error sending event %d to shell %u", status, rank);
        flux_future_destroy (f);
        rank = idset_next (shells, rank);
    }
    shell_trace ("relayed event %d range %s to %d other shells",
                 status,
                 range_name (range),
                 (int)idset_count (shells));
done:
    idset_destroy (shells);
    codec_info_array_destroy (info, ninfo);
}

/* Server notify_event callback.  The server calls it for an event that
 * a local client or the server raised, after delivering it locally.
 * openpmix 3.2 holds an event that the server raised until cbfunc,
 * whatever this returns, so call cbfunc and return PMIX_SUCCESS there.
 * openpmix 4.0 to 5.0.1 must not get cbfunc: they call this for a
 * client's event while holding a lock that cbfunc takes, and wait for
 * cbfunc only after PMIX_OPERATION_IN_PROGRESS.  So from openpmix 4,
 * return PMIX_OPERATION_SUCCEEDED, which 4.1 and later take as done
 * without cbfunc.  4.0 still holds an event that the server raised
 * with itself as the source, and leaks it.  The shell raises none.
 * N.B. This runs in the openpmix server thread.  Use fprintf(), not the
 * shell's logging functions, which are not thread safe.
 */
pmix_status_t notify_event_server_cb (pmix_status_t code,
                                      const pmix_proc_t *source,
                                      pmix_data_range_t range,
                                      pmix_info_t info[],
                                      size_t ninfo,
                                      pmix_op_cbfunc_t cbfunc,
                                      void *cbdata)
{
    struct notify *notify = global_notify_ctx;
    json_t *xsource = NULL;
    json_t *xinfo = NULL;

    if (!notify
        || range == PMIX_RANGE_LOCAL
        || range == PMIX_RANGE_PROC_LOCAL
        || range == PMIX_RANGE_RM
        || is_relayed (info, ninfo))
        goto done;
    if (!(xsource = codec_proc_encode (source))
        || !(xinfo = info_encode (info, ninfo))
        || interthread_send_pack (notify->it,
                                  "notify_relay",
                                  "{s:i s:O s:i s:O}",
                                  "status", code,
                                  "source", xsource,
                                  "range", (int)range,
                                  "info", xinfo) < 0)
        fprintf (stderr, "error sending notify_relay interthread message\n");
    json_decref (xsource);
    json_decref (xinfo);
done:
    /* The event has been handed off.  Like PRRTE, do not make the server
     * wait for the other shells.
     */
#if PMIX_VERSION_MAJOR < 4
    if (cbfunc)
        cbfunc (PMIX_SUCCESS, cbdata);
    return PMIX_SUCCESS;
#else
    return PMIX_OPERATION_SUCCEEDED;
#endif
}

static void delivery_destroy (struct notify_delivery *nd)
{
    if (nd) {
        int saved_errno = errno;
        PMIX_INFO_FREE (nd->info, nd->ninfo);
        free (nd);
        errno = saved_errno;
    }
}

static void delivery_cb (pmix_status_t status, void *cbdata)
{
    delivery_destroy (cbdata);
}

/* pmix-notify request from another shell: an event for the local
 * clients in its range.  There is no response.
 */
static void notify_request_handler (flux_t *h,
                                    flux_msg_handler_t *mh,
                                    const flux_msg_t *msg,
                                    void *arg)
{
    int status = 0;
    int range;
    json_t *xsource;
    json_t *xinfo;
    pmix_info_t *info = NULL;
    size_t ninfo = 0;
    struct notify_delivery *nd = NULL;
    int rc;

    if (!(nd = calloc (1, sizeof (*nd))))
        goto nomem;
    if (flux_request_unpack (msg,
                             NULL,
                             "{s:i s:o s:i s:o}",
                             "status", &status,
                             "source", &xsource,
                             "range", &range,
                             "info", &xinfo) < 0
        || codec_proc_decode (xsource, &nd->source) < 0
        || codec_info_array_decode (xinfo, &info, &ninfo) < 0) {
        shell_warn ("error decoding %s request", NOTIFY_SERVICE);
        delivery_destroy (nd);
        goto done;
    }
    /* Copy the info, and mark the event as relayed.
     */
    nd->ninfo = ninfo + 1;
    PMIX_INFO_CREATE (nd->info, nd->ninfo);
    if (!nd->info)
        goto nomem;
    for (size_t i = 0; i < ninfo; i++)
        PMIX_INFO_XFER (&nd->info[i], &info[i]);
    PMIX_INFO_LOAD (&nd->info[ninfo], NOTIFY_RELAYED, NULL, PMIX_BOOL);

    shell_trace ("delivering event %d from %s.%d range %s",
                 status,
                 nd->source.nspace,
                 nd->source.rank,
                 range_name (range));
    rc = PMIx_Notify_event (status,
                            &nd->source,
                            range,
                            nd->info,
                            nd->ninfo,
                            delivery_cb,
                            nd);
    if (rc != PMIX_SUCCESS) {
        if (rc != PMIX_OPERATION_SUCCEEDED)
            shell_warn ("PMIx_Notify_event %d: %s", status, PMIx_Error_string (rc));
        delivery_destroy (nd);
    }
    goto done;
nomem:
    shell_warn ("error delivering event %d: out of memory", status);
    delivery_destroy (nd);
done:
    codec_info_array_destroy (info, ninfo);
}

void notify_destroy (struct notify *notify)
{
    if (notify) {
        int saved_errno = errno;
        if (notify->id >= 0)
            PMIx_Deregister_event_handler (notify->id, NULL, NULL);
        free (notify);
        errno = saved_errno;
    }
    global_notify_ctx = NULL;
}

struct notify *notify_create (flux_shell_t *shell,
                              struct interthread *it,
                              const char *nspace)
{
    struct notify *notify;

    if (!(notify = calloc (1, sizeof (*notify))))
        return NULL;
    notify->shell = shell;
    notify->it = it;
    snprintf (notify->nspace, sizeof (notify->nspace), "%s", nspace);
    /* No handler is registered yet.  Before pmix v4 one never gets a
     * reference, so this is the value notify_destroy() sees there.
     */
    notify->id = -1;
    if (flux_shell_info_unpack (shell,
                                "{s:i s:i}",
                                "rank", &notify->shell_rank,
                                "size", &notify->shell_size) < 0) {
        shell_warn ("error fetching shell rank and size");
        goto error;
    }
#if PMIX_VERSION_MAJOR < 4
    PMIx_Register_event_handler (NULL,
                                 0,
                                 NULL,
                                 0,
                                 notify_server_cb,
                                 NULL,
                                 NULL);
#else
    if ((notify->id = PMIx_Register_event_handler (NULL,
                                                   0,
                                                   NULL,
                                                   0,
                                                   notify_server_cb,
                                                   NULL,
                                                   NULL)) < 0) {
        shell_warn ("PMIx_Register_event_handler: %s",
                    PMIx_Error_string (-1 * notify->id));
        goto error;
    }
#endif
    if (interthread_register (it, "notify_upcall", notify_shell_cb, notify) < 0
        || interthread_register (it, "notify_relay", notify_relay_cb, notify) < 0
        || flux_shell_service_register (shell,
                                        NOTIFY_SERVICE,
                                        notify_request_handler,
                                        notify) < 0)
        goto error;
    global_notify_ctx = notify;
    return notify;
error:
    notify_destroy (notify);
    return NULL;
}

// vi:ts=4 sw=4 expandtab
