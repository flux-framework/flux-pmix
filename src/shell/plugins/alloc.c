/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* alloc.c - handle allocate callback from openpmix server
 *
 * A client calls PMIx_Allocation_request() to ask for more resources,
 * to give some back, or to extend its time limit.  The openpmix server
 * hands the request to this callback.
 *
 * This is just the interthread plumbing at this point.  The request
 * is moved to the shell thread and answered with PMIX_ERR_NOT_SUPPORTED.
 * Run with -overbose=2 to see the alloc_upcall message.  A later
 * change will forward the request to the Flux instance.
 */

#if HAVE_CONFIG_H
#include "config.h"
#endif
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <jansson.h>
#include <flux/core.h>
#include <flux/shell.h>
#include <pmix.h>
#include <pmix_server.h>

#include "codec.h"
#include "interthread.h"

#include "alloc.h"

struct alloc {
    flux_shell_t *shell;
    struct interthread *it;
};

struct alloc_call {
    pmix_proc_t client;
    int directive;
    pmix_info_t *data;
    size_t ndata;
    pmix_info_cbfunc_t cbfunc;
    void *cbdata;
};

/* This is for the benefit of server callbacks that don't have
 * a way to be passed a user-supplied opaque pointer.
 */
static struct alloc *global_alloc_ctx;

static void alloc_call_destroy (struct alloc_call *acall)
{
    if (acall) {
        int saved_errno = errno;
        codec_info_array_destroy (acall->data, acall->ndata);
        free (acall);
        errno = saved_errno;
    }
}

static void alloc_shell_cb (const flux_msg_t *msg, void *arg)
{
    struct alloc_call *acall;
    json_t *xclient;
    json_t *xdata;
    json_t *xcbfunc;
    json_t *xcbdata;
    int rc;

    if (!(acall = calloc (1, sizeof (*acall)))
        || flux_msg_unpack (msg,
                            "{s:o s:i s:o s:o s:o}",
                            "client", &xclient,
                            "directive", &acall->directive,
                            "data", &xdata,
                            "cbfunc", &xcbfunc,
                            "cbdata", &xcbdata) < 0
        || codec_proc_decode (xclient, &acall->client) < 0
        || codec_info_array_decode (xdata, &acall->data, &acall->ndata) < 0
        || codec_pointer_decode (xcbfunc, (void **)&acall->cbfunc) < 0
        || codec_pointer_decode (xcbdata, &acall->cbdata) < 0) {
        shell_warn ("error unpacking alloc_upcall interthread message");
        /* Answer the client if possible, so that it does not wait
         * forever.
         */
        if (acall && acall->cbfunc)
            acall->cbfunc (PMIX_ERROR, NULL, 0, acall->cbdata, NULL, NULL);
        alloc_call_destroy (acall);
        return;
    }
    rc = PMIX_ERR_NOT_SUPPORTED;
    shell_warn ("alloc_upcall for %s.%d directive %d: %s",
                acall->client.nspace,
                acall->client.rank,
                acall->directive,
                PMIx_Error_string (rc));
    if (acall->cbfunc)
        acall->cbfunc (rc, NULL, 0, acall->cbdata, NULL, NULL);
    alloc_call_destroy (acall);
}

/* N.B. This runs in the openpmix server thread.  Use fprintf(),
 * not the shell's logging functions, which are not thread safe.
 */
pmix_status_t alloc_server_cb (const pmix_proc_t *client,
                               pmix_alloc_directive_t directive,
                               const pmix_info_t data[],
                               size_t ndata,
                               pmix_info_cbfunc_t cbfunc,
                               void *cbdata)
{
    struct alloc *alloc = global_alloc_ctx;
    json_t *xclient = NULL;
    json_t *xdata = NULL;
    json_t *xcbfunc = NULL;
    json_t *xcbdata = NULL;
    pmix_status_t rc = PMIX_SUCCESS;

    if (!(xclient = codec_proc_encode (client))
        || !(xdata = codec_info_array_encode (data, ndata))
        || !(xcbfunc = codec_pointer_encode (cbfunc))
        || !(xcbdata = codec_pointer_encode (cbdata))
        || interthread_send_pack (alloc->it,
                                  "alloc_upcall",
                                  "{s:O s:i s:O s:O s:O}",
                                  "client", xclient,
                                  "directive", (int)directive,
                                  "data", xdata,
                                  "cbfunc", xcbfunc,
                                  "cbdata", xcbdata) < 0) {
        fprintf (stderr, "error sending alloc_upcall interthread message\n");
        rc = PMIX_ERROR;
    }
    json_decref (xclient);
    json_decref (xdata);
    json_decref (xcbfunc);
    json_decref (xcbdata);
    return rc;
}

void alloc_destroy (struct alloc *alloc)
{
    if (alloc) {
        int saved_errno = errno;
        free (alloc);
        errno = saved_errno;
    }
    global_alloc_ctx = NULL;
}

struct alloc *alloc_create (flux_shell_t *shell, struct interthread *it)
{
    struct alloc *alloc;

    if (!(alloc = calloc (1, sizeof (*alloc))))
        return NULL;
    alloc->shell = shell;
    alloc->it = it;
    if (interthread_register (it, "alloc_upcall", alloc_shell_cb, alloc) < 0)
        goto error;
    global_alloc_ctx = alloc;
    return alloc;
error:
    alloc_destroy (alloc);
    return NULL;
}

// vi:ts=4 sw=4 expandtab
