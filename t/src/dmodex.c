/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* dmodex.c - get keys that a fence did not exchange (direct modex)
 *
 * Each rank in --put waits --put-delay seconds.  Then it puts the key
 * NAME with the value "NAME.RANK" and commits.  Each rank in --get gets
 * NAME from each rank in --from, with no fence, and checks the value.
 * A get of a key that no rank puts tests the error path.
 *
 * At the end, all ranks do a fence with no data.  Thus, no rank
 * finalizes while another rank needs its data.  --no-fence skips this
 * fence.  Then a rank can exit before another rank gets its data.
 */

#if HAVE_CONFIG_H
#include "config.h"
#endif
#include <pmix.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <flux/optparse.h>
#include <flux/idset.h>

#include "src/common/libutil/strlcpy.h"

#include "log.h"
#include "monotime.h"

const char *opt_usage = "[OPTIONS] NAME";

/* Name a status the same way with each openpmix version.
 * PMIx_Error_string() spells it differently in 3.2.
 */
static const char *status_name (pmix_status_t status)
{
    switch (status) {
        case PMIX_ERR_NOT_FOUND:
            return "PMIX_ERR_NOT_FOUND";
        case PMIX_ERR_TIMEOUT:
            return "PMIX_ERR_TIMEOUT";
    }
    return PMIx_Error_string (status);
}

static struct optparse_option opts[] = {
    { .name = "put", .has_arg = 1, .arginfo = "IDSET",
      .usage = "Ranks that put and commit NAME (default=all)",
    },
    { .name = "put-delay", .has_arg = 1, .arginfo = "SECONDS",
      .usage = "Wait before the put (default=0)",
    },
    { .name = "get", .has_arg = 1, .arginfo = "IDSET",
      .usage = "Ranks that get NAME (default=all)",
    },
    { .name = "from", .has_arg = 1, .arginfo = "IDSET",
      .usage = "Ranks to get NAME from (default=all)",
    },
    { .name = "timeout", .has_arg = 1, .arginfo = "SECONDS",
      .usage = "Set PMIX_TIMEOUT on each get",
    },
    { .name = "no-fence", .has_arg = 0,
      .usage = "Do not do a fence before finalize",
    },
    OPTPARSE_TABLE_END,
};

static struct idset *get_idset (optparse_t *p,
                                const char *name,
                                uint32_t size)
{
    const char *s = optparse_get_str (p, name, NULL);
    struct idset *ids;

    if (s)
        ids = idset_decode (s);
    else if ((ids = idset_create (0, IDSET_FLAG_AUTOGROW)))
        (void)idset_range_set (ids, 0, size - 1);
    if (!ids)
        log_err_exit ("--%s: invalid idset", name);
    return ids;
}

int main (int argc, char **argv)
{
    optparse_t *p;
    int optindex;
    pmix_proc_t self;
    pmix_proc_t proc;
    pmix_value_t *vp;
    pmix_value_t v;
    pmix_info_t info;
    size_t ninfo = 0;
    const char *name;
    char val[512];
    char exp[512];
    uint32_t size;
    struct idset *put;
    struct idset *get;
    struct idset *from;
    unsigned int id;
    int rc;

    if (!(p = optparse_create ("dmodex"))
        || optparse_add_option_table (p, opts) != OPTPARSE_SUCCESS
        || optparse_set (p, OPTPARSE_USAGE, opt_usage) != OPTPARSE_SUCCESS)
        log_msg_exit ("error setting up option parsing");
    if ((optindex = optparse_parse_args (p, argc, argv)) < 0)
        return 1;
    if (optindex != argc - 1) {
        optparse_print_usage (p);
        return 1;
    }
    name = argv[optindex];

    if ((rc = PMIx_Init (&self, NULL, 0)) != PMIX_SUCCESS)
        log_msg_exit ("PMIx_Init: %s", PMIx_Error_string (rc));
    snprintf (val, sizeof (val), "%s.%u", self.nspace, self.rank);
    log_init (val);

    strlcpy (proc.nspace, self.nspace, sizeof (proc.nspace));
    proc.rank = PMIX_RANK_WILDCARD;
    if ((rc = PMIx_Get (&proc, PMIX_JOB_SIZE, NULL, 0, &vp)) != PMIX_SUCCESS)
        log_msg_exit ("PMIx_Get %s: %s", PMIX_JOB_SIZE, PMIx_Error_string (rc));
    size = vp->data.uint32;
    PMIX_VALUE_RELEASE (vp);

    put = get_idset (p, "put", size);
    get = get_idset (p, "get", size);
    from = get_idset (p, "from", size);

    if (idset_test (put, self.rank)) {
        sleep (optparse_get_int (p, "put-delay", 0));
        snprintf (val, sizeof (val), "%s.%u", name, self.rank);
        v.type = PMIX_STRING;
        v.data.string = val;
        if ((rc = PMIx_Put (PMIX_GLOBAL, name, &v)) != PMIX_SUCCESS)
            log_msg_exit ("PMIx_Put %s: %s", name, PMIx_Error_string (rc));
        if ((rc = PMIx_Commit ()) != PMIX_SUCCESS)
            log_msg_exit ("PMIx_Commit: %s", PMIx_Error_string (rc));
    }

    if (optparse_hasopt (p, "timeout")) {
        int t = optparse_get_int (p, "timeout", 0);
        PMIX_INFO_LOAD (&info, PMIX_TIMEOUT, &t, PMIX_INT);
        ninfo = 1;
    }
    if (idset_test (get, self.rank)) {
        /* Get one key at a time.  Concurrent gets for the same proc
         * fail with openpmix clients before 7.0 (openpmix#4356).
         */
        id = idset_first (from);
        while (id != IDSET_INVALID_ID) {
            struct timespec t;

            proc.rank = id;
            monotime (&t);
            rc = PMIx_Get (&proc, name, ninfo ? &info : NULL, ninfo, &vp);
            if (rc != PMIX_SUCCESS)
                log_msg_exit ("PMIx_Get %s from rank %u: %s after %.1fs",
                              name,
                              id,
                              status_name (rc),
                              monotime_since (t) / 1000);
            snprintf (exp, sizeof (exp), "%s.%u", name, id);
            if (vp->type != PMIX_STRING || strcmp (vp->data.string, exp) != 0)
                log_msg_exit ("PMIx_Get %s from rank %u: got %s, expected %s",
                              name,
                              id,
                              vp->type == PMIX_STRING ? vp->data.string : "?",
                              exp);
            PMIX_VALUE_RELEASE (vp);
            id = idset_next (from, id);
        }
        log_msg ("got %s from %zu ranks", name, idset_count (from));
    }

    if (!optparse_hasopt (p, "no-fence")) {
        if ((rc = PMIx_Fence (NULL, 0, NULL, 0)) != PMIX_SUCCESS)
            log_msg_exit ("PMIx_Fence: %s", PMIx_Error_string (rc));
    }
    if ((rc = PMIx_Finalize (NULL, 0)) != PMIX_SUCCESS)
        log_msg_exit ("PMIx_Finalize: %s", PMIx_Error_string (rc));

    idset_destroy (put);
    idset_destroy (get);
    idset_destroy (from);
    optparse_destroy (p);
    return 0;
}

// vi:ts=4 sw=4 expandtab
