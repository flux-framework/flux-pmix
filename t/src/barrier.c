/************************************************************\
 * Copyright 2021 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
 \************************************************************/

/* barrier.c - time a PMIx_Fence() with no data
 */

#if HAVE_CONFIG_H
#include "config.h"
#endif
#include <pmix.h>
#include <stdio.h>
#include <stdbool.h>
#include <flux/optparse.h>
#include <flux/idset.h>

#include "src/common/libutil/strlcpy.h"

#include "log.h"
#include "monotime.h"

const char *opt_usage = "[OPTIONS]";

static struct optparse_option opts[] = {
    { .name = "unknown", .has_arg = 1, .arginfo = "[+]INT",
      .usage = "set pmix.unknown attribute to the specified value",
    },
    { .name = "collect-data", .has_arg = 1, .arginfo = "[+]true|false",
      .usage = "set pmix.collect attribute to the specified value,"
               " optional unless prefixed with a '+'",
    },
    { .name = "collect-job-info", .has_arg = 1, .arginfo = "[+]true|false",
      .usage = "set pmix.collect.gen attribute to the specified value",
    },
    { .name = "timeout", .has_arg = 1, .arginfo = "[+]SECONDS",
      .usage = "set pmix.timeout attribute to the specified value",
    },
    { .name = "procs", .has_arg = 1, .arginfo = "IDSET",
      .usage = "Fence over set of proc ranks (default=all).  Ranks that"
               " are not in the set do not enter the fence.",
    },
    { .name = "check-data", .has_arg = 1, .arginfo = "NAME",
      .usage = "Before the fence, put key NAME.  After the fence, get NAME"
               " from each member of the fence and check its value."
               " Use with --collect-data=true.",
    },
    OPTPARSE_TABLE_END,
};

void set_info_bool (pmix_info_t *info,
                    const char *name,
                    int flags,
                    const char *optarg)
{
    bool value = true;
    if (!strcmp (optarg, "false"))
        value = false;
    strlcpy (info->key, name, sizeof (info->key));
    info->flags = flags;
    info->value.type = PMIX_BOOL;
    info->value.data.flag = value;
    log_msg ("Setting %s=%s flags=%d", name, value ? "true" : "false", flags);
}

void set_info_int (pmix_info_t *info,
                   const char *name,
                   int flags,
                   int optarg)
{
    strlcpy (info->key, name, sizeof (info->key));
    info->flags = flags;
    info->value.type = PMIX_INT;
    info->value.data.flag = optarg;
    log_msg ("Setting %s=%d flags=%d", name, optarg, flags);
}

size_t parse_info_opts (optparse_t *p, pmix_info_t *infos, size_t ninfo)
{
    size_t count = 0;

    if (optparse_hasopt (p, "collect-data")) {
        const char *arg = optparse_get_str (p, "collect-data", "true");
        int flags = 0;
        if (*arg == '+') {
            flags |= PMIX_INFO_REQD;
            arg++;
        }
        if (count == ninfo)
            log_err_exit ("too many attribute options");
        set_info_bool (&infos[count++], PMIX_COLLECT_DATA, flags, arg);
    }
    if (optparse_hasopt (p, "collect-job-info")) {
#ifndef PMIX_COLLECT_GENERATED_JOB_INFO
        log_msg ("this version of pmix does not support collect-job-info");
#else
        const char *arg = optparse_get_str (p, "collect-job-info", "true");
        int flags = 0;
        if (*arg == '+') {
            flags |= PMIX_INFO_REQD;
            arg++;
        }
        if (count == ninfo)
            log_err_exit ("too many attribute options");
        set_info_bool (&infos[count++],
                       PMIX_COLLECT_GENERATED_JOB_INFO,
                       flags,
                       arg);
#endif
    }
    if (optparse_hasopt (p, "timeout")) {
        const char *arg = optparse_get_str (p, "timeout", "0");
        int flags = 0;
        if (*arg == '+') {
            flags |= PMIX_INFO_REQD;
            arg++;
        }
        if (count == ninfo)
            log_err_exit ("too many attribute options");
        set_info_int (&infos[count++],
                      PMIX_TIMEOUT,
                      flags,
                      strtol (arg, NULL, 10));
    }
    if (optparse_hasopt (p, "unknown")) {
        const char *arg = optparse_get_str (p, "unknown", "0");
        int flags = 0;
        if (*arg == '+') {
            flags |= PMIX_INFO_REQD;
            arg++;
        }
        set_info_int (&infos[count++],
                      "pmix.unknown",
                      flags,
                      strtol (arg, NULL, 10));
    }
    return count;
}

/* Parse --procs.  Set *memberp to false if this rank is not in the
 * set.  A proc cannot do a fence over a set that does not include it.
 */
size_t parse_procs_opt (optparse_t *p,
                        pmix_proc_t *self,
                        pmix_proc_t **procsp,
                        bool *memberp)
{
    size_t nprocs;
    const char *s;
    struct idset *ids;
    pmix_proc_t *procs;
    unsigned int id;

    *memberp = true;
    if (!(s = optparse_get_str (p, "procs", NULL)))
        return 0;
    if (!(ids = idset_decode (s)))
        log_err_exit ("could not make an idset from '%s'", s);
    *memberp = idset_test (ids, self->rank);
    nprocs = idset_count (ids);
    if (!(procs = calloc (nprocs, sizeof (procs[0]))))
        log_err_exit ("allocating procs");
    int index = 0;
    id = idset_first (ids);
    while (id != IDSET_INVALID_ID) {
        snprintf (procs[index].nspace,
                  sizeof (procs[index].nspace),
                  "%s",
                  self->nspace);
        procs[index].rank = id;
        index++;
        id = idset_next (ids, id);
    }
    idset_destroy (ids);
    *procsp = procs;
    return nprocs;

}

/* The value of key name for proc is "name.rank".  Thus, a value from
 * the wrong proc or the wrong fence does not match.
 */
static void put_check_key (const pmix_proc_t *self, const char *name)
{
    char val[128];
    pmix_value_t v;
    int rc;

    snprintf (val, sizeof (val), "%s.%u", name, self->rank);
    v.type = PMIX_STRING;
    v.data.string = val;
    if ((rc = PMIx_Put (PMIX_GLOBAL, name, &v)) != PMIX_SUCCESS)
        log_msg_exit ("PMIx_Put %s: %s", name, PMIx_Error_string (rc));
    if ((rc = PMIx_Commit ()) != PMIX_SUCCESS)
        log_msg_exit ("PMIx_Commit: %s", PMIx_Error_string (rc));
}

static void get_check_key (const pmix_proc_t *proc, const char *name)
{
    char exp[128];
    pmix_value_t *vp;
    int rc;

    snprintf (exp, sizeof (exp), "%s.%u", name, proc->rank);
    if ((rc = PMIx_Get (proc, name, NULL, 0, &vp)) != PMIX_SUCCESS)
        log_msg_exit ("PMIx_Get %s from rank %u: %s",
                      name,
                      proc->rank,
                      PMIx_Error_string (rc));
    if (vp->type != PMIX_STRING || strcmp (vp->data.string, exp) != 0)
        log_msg_exit ("PMIx_Get %s from rank %u: got %s, expected %s",
                      name,
                      proc->rank,
                      vp->type == PMIX_STRING ? vp->data.string : "?",
                      exp);
    PMIX_VALUE_RELEASE (vp);
}

int main (int argc, char **argv)
{
    optparse_t *p;
    int optindex;
    pmix_proc_t self;
    int rc;

    /* Parse args
     */
    if (!(p = optparse_create ("barrier"))
        || optparse_add_option_table (p, opts) != OPTPARSE_SUCCESS
        || optparse_set (p, OPTPARSE_USAGE, opt_usage) != OPTPARSE_SUCCESS)
        log_msg_exit ("error setting up option parsing");
    if ((optindex = optparse_parse_args (p, argc, argv)) < 0)
        return 1;
    if (optindex != argc) {
        optparse_print_usage (p);
        return 1;
    }

    /* Initialize and set log prefix to nspace.rank
     */
    char name[512];
    if ((rc = PMIx_Init (&self, NULL, 0)) != PMIX_SUCCESS)
        log_msg_exit ("PMIx_Init: %s", PMIx_Error_string (rc));
    snprintf (name, sizeof (name), "%s.%d", self.nspace, self.rank);
    log_init (name);
    if (self.rank == 0)
        log_msg ("completed PMIx_Init.");

    /* Get the size and print it so we know the test wired up.
     */
    pmix_proc_t proc;
    pmix_value_t *valp;
    strlcpy (proc.nspace, self.nspace, sizeof (proc.nspace));
    proc.rank = PMIX_RANK_WILDCARD;
    if ((rc = PMIx_Get (&proc, PMIX_JOB_SIZE, NULL, 0, &valp)) != PMIX_SUCCESS)
        log_msg_exit ("PMIx_Get %s: %s", PMIX_JOB_SIZE, PMIx_Error_string (rc));
    if (self.rank == 0)
        log_msg ("there are %d tasks",
                 valp->type == PMIX_UINT32 ? valp->data.uint32 : -1);
    uint32_t size = valp->type == PMIX_UINT32 ? valp->data.uint32 : 0;
    PMIX_VALUE_RELEASE (valp);

    /* Time the fence
     */
    struct timespec t;
    monotime (&t);
    pmix_info_t info[8];
    pmix_proc_t *procs = NULL;

    memset (info, 0, sizeof (info));

    size_t ninfo = parse_info_opts (p, info, sizeof (info) / sizeof (info[0]));
    bool member;
    size_t nprocs = parse_procs_opt (p, &self, &procs, &member);
    const char *check = optparse_get_str (p, "check-data", NULL);

    if (member && check)
        put_check_key (&self, check);
    if (member) {
        if ((rc = PMIx_Fence (procs, nprocs, info, ninfo)))
            log_msg_exit ("PMIx_Fence: %s", PMIx_Error_string (rc));
        if (self.rank == 0 || nprocs > 0)
            log_msg ("completed barrier in %0.3fs.",
                     monotime_since (t) / 1000);
    }
    if (member && check) {
        /* Get one key at a time.  Concurrent gets for the same proc fail
         * with openpmix clients before 7.0 (openpmix#4356).
         */
        if (nprocs > 0) {
            for (size_t i = 0; i < nprocs; i++)
                get_check_key (&procs[i], check);
        }
        else {
            for (uint32_t r = 0; r < size; r++) {
                pmix_proc_t peer;
                strlcpy (peer.nspace, self.nspace, sizeof (peer.nspace));
                peer.rank = r;
                get_check_key (&peer, check);
            }
        }
        log_msg ("checked %s from %zu procs",
                 check,
                 nprocs > 0 ? nprocs : (size_t)size);
    }

    free (procs);

    /* Finalize
     */
    if ((rc = PMIx_Finalize (NULL, 0)))
        log_msg_exit ("PMIx_Finalize: %s", PMIx_Error_string (rc));
    if (self.rank == 0)
        log_msg ("completed PMIx_Finalize.");

    optparse_destroy (p);
    return 0;
}

// vi:ts=4 sw=4 expandtab
