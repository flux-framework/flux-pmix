/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
 \************************************************************/

/* event.c - send an event to other tasks with PMIx_Notify_event()
 *
 * Usage: event [--sender=RANK] [--range=RANGE] [--targets=IDSET|all]
 *        [--single] [--foreign] [--bad-range] [--message=TEXT]
 *
 * All tasks register a handler for the event, and a fence makes sure
 * that they have.  Then the sender notifies the event with RANGE, one
 * of undef, local, namespace, session, global, custom, or proc-local.
 * With custom, PMIX_EVENT_CUSTOM_RANGE is an array of the procs in
 * IDSET, or the wildcard rank with all.  With --single, it is the first
 * proc alone, not in an array.  With --foreign, the array also has a
 * proc of another namespace.  With --bad-range, it is a string instead,
 * and the sender prints "RANK: refused" if its client refuses that.
 * --message adds PMIX_EVENT_TEXT_MESSAGE.
 *
 * After that, the sender notifies a second event with namespace range.
 * Events from one sender arrive in order, so when a task has the second
 * event, it would also have the first.  Each task except the sender
 * waits for the second event and prints:
 *
 *   RANK: got N from SENDER
 *
 * where N is the number of times it got the first event.
 */

#if HAVE_CONFIG_H
#include "config.h"
#endif
#include <pmix.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <flux/optparse.h>
#include <flux/idset.h>

#include "src/common/libutil/strlcpy.h"

#include "log.h"

#define EVENT_CODE (PMIX_EXTERNAL_ERR_BASE - 10)
#define DONE_CODE  (PMIX_EXTERNAL_ERR_BASE - 11)

const char *opt_usage = "[OPTIONS]";

static struct optparse_option opts[] = {
    {
        .name = "sender",
        .has_arg = 1,
        .arginfo = "RANK",
        .usage = "The rank that notifies the event (default=0)",
    },
    {
        .name = "range",
        .has_arg = 1,
        .arginfo = "RANGE",
        .usage = "undef, local, namespace, session, global, custom, or"
                 " proc-local (default=namespace)",
    },
    {
        .name = "targets",
        .has_arg = 1,
        .arginfo = "IDSET|all",
        .usage = "With --range=custom, the ranks in the range",
    },
    {
        .name = "single",
        .has_arg = 0,
        .usage = "Give the first target alone, not in an array",
    },
    {
        .name = "foreign",
        .has_arg = 0,
        .usage = "Add a proc of another namespace to the range",
    },
    {
        .name = "bad-range",
        .has_arg = 0,
        .usage = "Give the range as a string",
    },
    {
        .name = "message",
        .has_arg = 1,
        .arginfo = "TEXT",
        .usage = "Add a text message to the event",
    },
    OPTPARSE_TABLE_END,
};

static const struct {
    const char *name;
    pmix_data_range_t range;
} ranges[] = {
    { "undef", PMIX_RANGE_UNDEF },           { "local", PMIX_RANGE_LOCAL },
    { "namespace", PMIX_RANGE_NAMESPACE },   { "session", PMIX_RANGE_SESSION },
    { "global", PMIX_RANGE_GLOBAL },         { "custom", PMIX_RANGE_CUSTOM },
    { "proc-local", PMIX_RANGE_PROC_LOCAL },
};

static pmix_proc_t self;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static int got_event;
static int got_done;
static int event_source = -1;
static int registered;

static pmix_data_range_t range_decode (const char *s)
{
    for (size_t i = 0; i < sizeof (ranges) / sizeof (ranges[0]); i++) {
        if (!strcmp (ranges[i].name, s))
            return ranges[i].range;
    }
    log_msg_exit ("unknown range %s", s);
}

static void event_cb (size_t id,
                      pmix_status_t status,
                      const pmix_proc_t *source,
                      pmix_info_t info[],
                      size_t ninfo,
                      pmix_info_t results[],
                      size_t nresults,
                      pmix_event_notification_cbfunc_fn_t cbfunc,
                      void *cbdata)
{
    pthread_mutex_lock (&lock);
    if (status == EVENT_CODE) {
        got_event++;
        event_source = source ? (int)source->rank : -1;
    }
    else if (status == DONE_CODE)
        got_done++;
    pthread_cond_broadcast (&cond);
    pthread_mutex_unlock (&lock);
    if (cbfunc)
        cbfunc (PMIX_EVENT_ACTION_COMPLETE, NULL, 0, NULL, NULL, cbdata);
}

static void register_cb (pmix_status_t status, size_t id, void *cbdata)
{
    pthread_mutex_lock (&lock);
    registered = status == PMIX_SUCCESS ? 1 : -1;
    pthread_cond_broadcast (&cond);
    pthread_mutex_unlock (&lock);
}

/* Wait until *flag is nonzero.  Return -1 after 10 seconds.
 */
static int wait_for (int *flag)
{
    struct timespec ts;
    int rc = 0;

    clock_gettime (CLOCK_REALTIME, &ts);
    ts.tv_sec += 10;
    pthread_mutex_lock (&lock);
    while (*flag == 0 && rc == 0)
        rc = pthread_cond_timedwait (&cond, &lock, &ts);
    pthread_mutex_unlock (&lock);
    return *flag == 0 ? -1 : 0;
}

static void fence (void)
{
    pmix_proc_t all;
    int rc;

    strlcpy (all.nspace, self.nspace, sizeof (all.nspace));
    all.rank = PMIX_RANK_WILDCARD;
    if ((rc = PMIx_Fence (&all, 1, NULL, 0)) != PMIX_SUCCESS)
        log_msg_exit ("PMIx_Fence: %s", PMIx_Error_string (rc));
}

/* Load PMIX_EVENT_CUSTOM_RANGE with the ranks in targets, or with the
 * wildcard rank if targets is "all".  See the options in the header.
 * The info gets the array of procs, and its destructor frees them.
 * N.B. Before openpmix 5.0, PMIX_PROC_LOAD() and PMIX_INFO_LOAD() are
 * macros that use their first argument more than once, so it must not
 * have side effects.
 */
static void custom_range_load (optparse_t *p, pmix_info_t *info, const char *targets)
{
    struct idset *ids = NULL;
    pmix_data_array_t *darray;
    pmix_proc_t *procs;
    size_t nprocs;
    size_t n = 0;
    unsigned int r;

    if (optparse_hasopt (p, "bad-range")) {
        PMIX_INFO_LOAD (info, PMIX_EVENT_CUSTOM_RANGE, targets, PMIX_STRING);
        return;
    }
    if (!strcmp (targets, "all"))
        nprocs = 1;
    else {
        if (!(ids = idset_decode (targets)) || idset_count (ids) == 0)
            log_msg_exit ("could not decode --targets");
        nprocs = idset_count (ids);
    }
    if (optparse_hasopt (p, "foreign"))
        nprocs++;
    PMIX_PROC_CREATE (procs, nprocs);
    if (!ids) {
        PMIX_PROC_LOAD (&procs[n], self.nspace, PMIX_RANK_WILDCARD);
        n++;
    }
    else {
        r = idset_first (ids);
        while (r != IDSET_INVALID_ID) {
            PMIX_PROC_LOAD (&procs[n], self.nspace, r);
            n++;
            r = idset_next (ids, r);
        }
    }
    if (optparse_hasopt (p, "foreign")) {
        PMIX_PROC_LOAD (&procs[n], "foreign", 0);
        n++;
    }
    if (optparse_hasopt (p, "single")) {
        PMIX_INFO_LOAD (info, PMIX_EVENT_CUSTOM_RANGE, &procs[0], PMIX_PROC);
        PMIX_PROC_FREE (procs, nprocs);
    }
    else {
        if (!(darray = calloc (1, sizeof (*darray))))
            log_msg_exit ("out of memory");
        darray->type = PMIX_PROC;
        darray->size = n;
        darray->array = procs;
        PMIX_INFO_CONSTRUCT (info);
        strlcpy (info->key, PMIX_EVENT_CUSTOM_RANGE, sizeof (info->key));
        info->value.type = PMIX_DATA_ARRAY;
        info->value.data.darray = darray;
    }
    idset_destroy (ids);
}

int main (int argc, char **argv)
{
    optparse_t *p;
    int sender;
    pmix_data_range_t range;
    const char *targets;
    pmix_status_t codes[] = { EVENT_CODE, DONE_CODE };
    const char *message;
    pmix_info_t info[2];
    size_t ninfo = 0;
    int rc;

    if (!(p = optparse_create ("event"))
        || optparse_add_option_table (p, opts) != OPTPARSE_SUCCESS
        || optparse_set (p, OPTPARSE_USAGE, opt_usage) != OPTPARSE_SUCCESS)
        log_msg_exit ("error setting up option parsing");
    if (optparse_parse_args (p, argc, argv) < 0)
        exit (1);
    sender = optparse_get_int (p, "sender", 0);
    range = range_decode (optparse_get_str (p, "range", "namespace"));
    targets = optparse_get_str (p, "targets", NULL);
    message = optparse_get_str (p, "message", NULL);
    if (range == PMIX_RANGE_CUSTOM && !targets)
        log_msg_exit ("--range=custom needs --targets");

    if ((rc = PMIx_Init (&self, NULL, 0)) != PMIX_SUCCESS)
        log_msg_exit ("PMIx_Init: %s", PMIx_Error_string (rc));

    PMIx_Register_event_handler (codes, 2, NULL, 0, event_cb, register_cb, NULL);
    if (wait_for (&registered) < 0 || registered < 0)
        log_msg_exit ("%u: could not register the event handler", self.rank);
    fence ();

    if ((int)self.rank == sender) {
        if (range == PMIX_RANGE_CUSTOM)
            custom_range_load (p, &info[ninfo++], targets);
        if (message) {
            PMIX_INFO_LOAD (&info[ninfo],
                            PMIX_EVENT_TEXT_MESSAGE,
                            message,
                            PMIX_STRING);
            ninfo++;
        }
        rc = PMIx_Notify_event (EVENT_CODE, &self, range, info, ninfo, NULL, NULL);
        if (rc != PMIX_SUCCESS) {
            /* openpmix 7.0 refuses a range of the wrong type in the client.
             */
            if (!optparse_hasopt (p, "bad-range"))
                log_msg_exit ("PMIx_Notify_event: %s", PMIx_Error_string (rc));
            printf ("%u: refused\n", self.rank);
            fflush (stdout);
        }
        if ((rc = PMIx_Notify_event (DONE_CODE,
                                     &self,
                                     PMIX_RANGE_NAMESPACE,
                                     NULL,
                                     0,
                                     NULL,
                                     NULL)) != PMIX_SUCCESS)
            log_msg_exit ("PMIx_Notify_event: %s", PMIx_Error_string (rc));
        for (size_t i = 0; i < ninfo; i++)
            PMIX_INFO_DESTRUCT (&info[i]);
    }
    else {
        if (wait_for (&got_done) < 0)
            log_msg_exit ("%u: the second event did not arrive", self.rank);
        pthread_mutex_lock (&lock);
        if (got_event > 0)
            printf ("%u: got %d from %d\n", self.rank, got_event, event_source);
        else
            printf ("%u: got 0\n", self.rank);
        fflush (stdout);
        pthread_mutex_unlock (&lock);
    }
    fence ();

    if ((rc = PMIx_Finalize (NULL, 0)) != PMIX_SUCCESS)
        log_msg_exit ("PMIx_Finalize: %s", PMIx_Error_string (rc));
    optparse_destroy (p);
    return 0;
}

// vi:ts=4 sw=4 expandtab
