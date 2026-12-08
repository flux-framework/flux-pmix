/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
 \************************************************************/

/* alloc.c - call PMIx_Allocation_request()
 *
 * Usage: alloc [--expect-status=STATUS]
 *
 * Ask for one more node with PMIX_ALLOC_EXTEND.  With --expect-status,
 * the request must fail with STATUS, and the program prints
 * "alloc: STATUS".  Otherwise it must succeed.
 */

#if HAVE_CONFIG_H
#include "config.h"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pmix.h>
#include <flux/optparse.h>

#include "log.h"

static struct optparse_option opts[] = {
    {
        .name = "expect-status",
        .has_arg = 1,
        .arginfo = "STATUS",
        .usage = "The request must fail with this status",
    },
    OPTPARSE_TABLE_END,
};

/* Compare by code, since PMIx_Error_string() of older openpmix
 * versions gives other names.
 */
static pmix_status_t status_decode (const char *s)
{
    if (!strcmp (s, "PMIX_ERR_NOT_SUPPORTED"))
        return PMIX_ERR_NOT_SUPPORTED;
    if (!strcmp (s, "PMIX_ERROR"))
        return PMIX_ERROR;
    log_msg_exit ("unknown status %s", s);
}

int main (int argc, char **argv)
{
    optparse_t *p;
    const char *expect;
    pmix_proc_t self;
    pmix_info_t *info;
    pmix_info_t *results = NULL;
    size_t nresults = 0;
    uint64_t nnodes = 1;
    int rc;

    log_init ("alloc");
    if (!(p = optparse_create ("alloc"))
        || optparse_add_option_table (p, opts) != OPTPARSE_SUCCESS)
        log_msg_exit ("error setting up option parsing");
    if (optparse_parse_args (p, argc, argv) < 0)
        exit (1);
    expect = optparse_get_str (p, "expect-status", NULL);

    if ((rc = PMIx_Init (&self, NULL, 0)) != PMIX_SUCCESS)
        log_msg_exit ("PMIx_Init: %s", PMIx_Error_string (rc));

    PMIX_INFO_CREATE (info, 1);
    PMIX_INFO_LOAD (&info[0], PMIX_ALLOC_NUM_NODES, &nnodes, PMIX_UINT64);
    rc = PMIx_Allocation_request (PMIX_ALLOC_EXTEND, info, 1, &results, &nresults);
    PMIX_INFO_FREE (info, 1);
    if (results)
        PMIX_INFO_FREE (results, nresults);
    if (expect) {
        if (rc != status_decode (expect))
            log_msg_exit ("%d: PMIx_Allocation_request: %s, expected %s",
                          self.rank,
                          PMIx_Error_string (rc),
                          expect);
        printf ("alloc: %s\n", expect);
    }
    else if (rc != PMIX_SUCCESS)
        log_msg_exit ("%d: PMIx_Allocation_request: %s",
                      self.rank,
                      PMIx_Error_string (rc));

    if ((rc = PMIx_Finalize (NULL, 0)) != PMIX_SUCCESS)
        log_msg_exit ("PMIx_Finalize: %s", PMIx_Error_string (rc));
    optparse_destroy (p);
    return 0;
}

// vi:ts=4 sw=4 expandtab
