/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
 \************************************************************/

/* hnameput.c - put pmix.hname and an ordinary key, as Open MPI does
 *
 * During MPI_Init, the Open MPI 4.1 ess/pmi component puts the node
 * name under a reserved key.  It does this before the modex fence:
 *
 *   OPAL_MODEX_SEND_VALUE(ret, OPAL_PMIX_GLOBAL, OPAL_PMIX_HOSTNAME,
 *                         orte_process_info.nodename, OPAL_STRING);
 *
 * This is PMIx_Put (PMIX_GLOBAL, PMIX_HOSTNAME, ...).  If the put
 * fails, MPI_Init fails ("db store hostname").
 *
 * The Standard says that a client must not put a reserved key.  In
 * v5.0 of the Standard, PMIx_Put returns PMIX_ERR_BAD_PARAM for a
 * reserved key.  The result depends on the client openpmix:
 *
 *   3.x, 4.x  The put succeeds.  The client discards the key, so the
 *             key does not get to the server.  Open MPI 4.1 fails
 *             only if the put fails.
 *   5.x, 6.x  The client sends the key with the commit.  If the
 *             server refuses a commit that has a reserved key, it
 *             also loses the ordinary key.  The client does not get
 *             an error.
 *   7.x       The put fails.  The Standard permits this.
 *
 * The server registers pmix.hname for each process.  Thus, a read of
 * pmix.hname always succeeds and does not prove anything.  The
 * ordinary key shows if the commit was successful.
 *
 * Each rank puts the two keys, commits, and does a fence that collects
 * data.  Then it reads the two keys of the next rank.  When the ranks
 * are on more than one node, the next rank is on a different node.
 */

#if HAVE_CONFIG_H
#include "config.h"
#endif
#include <pmix.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>

#include "src/common/libutil/strlcpy.h"

#include "log.h"

static void get_string (const pmix_proc_t *proc,
                        const char *key,
                        char *buf,
                        size_t size)
{
    pmix_value_t *valp;
    int rc;

    if ((rc = PMIx_Get (proc, key, NULL, 0, &valp)) != PMIX_SUCCESS)
        log_msg_exit ("PMIx_Get %s.%d %s: %s",
                      proc->nspace,
                      proc->rank,
                      key,
                      PMIx_Error_string (rc));
    if (valp->type != PMIX_STRING)
        log_msg_exit ("PMIx_Get %s.%d %s: unexpected type",
                      proc->nspace,
                      proc->rank,
                      key);
    strlcpy (buf, valp->data.string, size);
    PMIX_VALUE_RELEASE (valp);
}

int main (int argc, char **argv)
{
    char name[512];
    char hostname[256];
    char card[1024];
    char got[1024];
    pmix_proc_t self;
    pmix_proc_t proc;
    pmix_value_t val;
    pmix_value_t *valp;
    pmix_info_t info;
    int rc;
    int size;

    if ((rc = PMIx_Init (&self, NULL, 0)) != PMIX_SUCCESS)
        log_msg_exit ("PMIx_Init: %s", PMIx_Error_string (rc));
    snprintf (name, sizeof (name), "%s.%d", self.nspace, self.rank);
    log_init (name);

    strlcpy (proc.nspace, self.nspace, sizeof (proc.nspace));
    proc.rank = PMIX_RANK_WILDCARD;
    if ((rc = PMIx_Get (&proc, PMIX_JOB_SIZE, NULL, 0, &valp)) != PMIX_SUCCESS)
        log_msg_exit ("PMIx_Get %s: %s",
                      PMIX_JOB_SIZE,
                      PMIx_Error_string (rc));
    size = valp->data.uint32;
    PMIX_VALUE_RELEASE (valp);

    /* Open MPI gets the host name from the OS.  The server supplies the
     * same name, but use gethostname() to do the same as Open MPI.
     */
    if (gethostname (hostname, sizeof (hostname)) < 0)
        log_err_exit ("gethostname");
    hostname[sizeof (hostname) - 1] = '\0';

    val.type = PMIX_STRING;
    val.data.string = hostname;
    if ((rc = PMIx_Put (PMIX_GLOBAL, PMIX_HOSTNAME, &val)) != PMIX_SUCCESS)
        log_msg_exit ("PMIx_Put %s refused (Open MPI 4.1 would fail"
                      " MPI_Init): %s",
                      PMIX_HOSTNAME,
                      PMIx_Error_string (rc));

    snprintf (card, sizeof (card), "%s on %s", name, hostname);
    val.data.string = card;
    if ((rc = PMIx_Put (PMIX_GLOBAL, "card", &val)) != PMIX_SUCCESS)
        log_msg_exit ("PMIx_Put card: %s", PMIx_Error_string (rc));

    if ((rc = PMIx_Commit ()) != PMIX_SUCCESS)
        log_msg_exit ("PMIx_Commit: %s", PMIx_Error_string (rc));

    PMIX_INFO_LOAD (&info, PMIX_COLLECT_DATA, NULL, PMIX_BOOL);
    info.value.data.flag = true;
    if ((rc = PMIx_Fence (NULL, 0, &info, 1)) != PMIX_SUCCESS)
        log_msg_exit ("PMIx_Fence: %s", PMIx_Error_string (rc));

    /* Read the keys of the next rank.
     */
    strlcpy (proc.nspace, self.nspace, sizeof (proc.nspace));
    proc.rank = (self.rank + 1) % size;
    get_string (&proc, "card", got, sizeof (got));
    printf ("%d: card from %d: %s\n", self.rank, proc.rank, got);
    get_string (&proc, PMIX_HOSTNAME, got, sizeof (got));
    printf ("%d: hname of %d: %s\n", self.rank, proc.rank, got);

    if ((rc = PMIx_Finalize (NULL, 0)) != PMIX_SUCCESS)
        log_msg_exit ("PMIx_Finalize: %s", PMIx_Error_string (rc));

    return 0;
}

// vi:ts=4 sw=4 expandtab
