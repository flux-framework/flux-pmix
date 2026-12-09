/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
 \************************************************************/

/* pmix_group.c - construct and destruct PMIx groups
 *
 * Usage: pmix_group [--procs=IDSET ...] [--count=N] [--name=NAME]
 *        [--same-id] [--info] [--check-info] [--expect-status=STATUS]
 *        [--local-only=N] [--no-ctxid]
 *
 * The procs in IDSET construct N groups, one after the other.  Each
 * asks for a context ID, unless --no-ctxid is given.  Then the line
 * shows ctxid=none.  Each member prints a line for each group:
 *
 *   NAME.I: ctxid=0x... members=IDSET
 *
 * The test compares the lines of the members.
 *
 * --procs can be given more than once.  The sets take turns: group I is
 * over set I modulo the number of sets.  With --same-id, every group
 * has the ID NAME, and the line starts with NAME.I all the same.  Then
 * one ID is used again with other members, as Open MPI can do.
 *
 * With --info, each member puts its rank under PMIX_GROUP_LOCAL_CID in
 * PMIX_GROUP_INFO.  The servers store it, qualified by the context ID.
 * With --check-info, each member also gets the value of each member and
 * checks it.  Open MPI uses this to learn the local context IDs of its
 * peers.  openpmix 4.2 and 5.0 clients store the value without its
 * qualifier when they receive it, so the get fails with these clients,
 * under PRRTE too.
 *
 * With --local-only=N, groups over the Nth set of --procs (from 0) set
 * PMIX_GROUP_LOCAL_ONLY.  openpmix completes these groups itself and
 * tells the host.  All members of the set must be on one shell.  The
 * program does not check this.
 *
 * With --expect-status, the construct must fail with STATUS.  The
 * program prints "NAME: STATUS" and exits 0.  The status is compared
 * by code, since PMIx_Error_string() of openpmix 4.2.3 and earlier
 * gives other names, such as "NOT-SUPPORTED".
 *
 * Procs that are not in IDSET do not take part.
 */

#if HAVE_CONFIG_H
#include "config.h"
#endif
#include <pmix.h>
#include <pmix_version.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>
#include <flux/optparse.h>
#include <flux/idset.h>

#include "src/common/libutil/strlcpy.h"

#include "log.h"

#if PMIX_NUMERIC_VERSION < 0x00040000

int main (int argc, char **argv)
{
    fprintf (stderr, "PMIx groups need a 4.0 or later client\n");
    return 77;
}

#else

const char *opt_usage = "[OPTIONS]";

static struct optparse_option opts[] = {
    { .name = "procs", .has_arg = 1, .arginfo = "IDSET",
      .usage = "Construct over these ranks (default=all).  Repeat to"
               " take turns over several sets.",
    },
    { .name = "same-id", .has_arg = 0,
      .usage = "Give every group the ID NAME",
    },
    { .name = "count", .has_arg = 1, .arginfo = "N",
      .usage = "Construct N groups, one after the other (default=1)",
    },
    { .name = "name", .has_arg = 1, .arginfo = "NAME",
      .usage = "Group ID prefix (default=grp)",
    },
    { .name = "info", .has_arg = 0,
      .usage = "Exchange PMIX_GROUP_LOCAL_CID in PMIX_GROUP_INFO",
    },
    { .name = "check-info", .has_arg = 0,
      .usage = "With --info, get PMIX_GROUP_LOCAL_CID of each member",
    },
    { .name = "local-only", .has_arg = 1, .arginfo = "N",
      .usage = "Set PMIX_GROUP_LOCAL_ONLY for groups over the Nth --procs set",
    },
    { .name = "no-ctxid", .has_arg = 0,
      .usage = "Do not ask for a context ID",
    },
    { .name = "expect-status", .has_arg = 1, .arginfo = "STATUS",
      .usage = "The construct must fail with this status",
    },
    OPTPARSE_TABLE_END,
};

#define MAX_SETS 8

static pmix_proc_t self;

static const struct {
    const char *name;
    pmix_status_t status;
} statustab[] = {
    { "PMIX_ERR_NOT_SUPPORTED", PMIX_ERR_NOT_SUPPORTED },
    { "PMIX_ERR_BAD_PARAM", PMIX_ERR_BAD_PARAM },
};

static pmix_status_t status_decode (const char *name)
{
    for (size_t i = 0; i < sizeof (statustab) / sizeof (statustab[0]); i++) {
        if (!strcmp (statustab[i].name, name))
            return statustab[i].status;
    }
    log_msg_exit ("unknown status %s", name);
}

/* Load info with PMIX_GROUP_INFO, an array with PMIX_GROUP_LOCAL_CID
 * set to value.
 */
static void group_info_load (pmix_info_t *info, size_t value)
{
    pmix_data_array_t darray;
    pmix_info_t *array;

    PMIX_INFO_CREATE (array, 1);
    PMIX_INFO_LOAD (&array[0], PMIX_GROUP_LOCAL_CID, &value, PMIX_SIZE);
    darray.type = PMIX_INFO;
    darray.size = 1;
    darray.array = array;
    PMIX_INFO_LOAD (info, PMIX_GROUP_INFO, &darray, PMIX_DATA_ARRAY);
    PMIX_INFO_FREE (array, 1);
}

/* Get PMIX_GROUP_LOCAL_CID of proc, qualified by ctxid.
 */
static void check_local_cid (const pmix_proc_t *proc, size_t ctxid)
{
    pmix_info_t info[1];
    pmix_value_t *val = NULL;
    size_t got;
    int rc;

    PMIX_INFO_LOAD (&info[0], PMIX_GROUP_CONTEXT_ID, &ctxid, PMIX_SIZE);
    PMIX_INFO_SET_QUALIFIER (&info[0]);
    rc = PMIx_Get (proc, PMIX_GROUP_LOCAL_CID, info, 1, &val);
    if (rc != PMIX_SUCCESS)
        log_msg_exit ("%d: PMIx_Get %d %s ctxid=%#zx: %s",
                      self.rank,
                      proc->rank,
                      PMIX_GROUP_LOCAL_CID,
                      ctxid,
                      PMIx_Error_string (rc));
    if (val->type != PMIX_SIZE)
        log_msg_exit ("%d: %s of %d has type %d",
                      self.rank,
                      PMIX_GROUP_LOCAL_CID,
                      proc->rank,
                      val->type);
    got = val->data.size;
    if (got != proc->rank)
        log_msg_exit ("%d: %s of %d is %zu",
                      self.rank,
                      PMIX_GROUP_LOCAL_CID,
                      proc->rank,
                      got);
    PMIX_VALUE_RELEASE (val);
    PMIX_INFO_DESTRUCT (&info[0]);
}

static char *members_encode (const pmix_info_t *results, size_t nresults)
{
    struct idset *ids;
    char *s = NULL;

    if (!(ids = idset_create (0, IDSET_FLAG_AUTOGROW)))
        log_err_exit ("idset_create");
    for (size_t i = 0; i < nresults; i++) {
        if (PMIX_CHECK_KEY (&results[i], PMIX_GROUP_MEMBERSHIP)
            && results[i].value.type == PMIX_DATA_ARRAY) {
            pmix_data_array_t *darray = results[i].value.data.darray;
            pmix_proc_t *procs = darray->array;
            for (size_t j = 0; j < darray->size; j++) {
                if (idset_set (ids, procs[j].rank) < 0)
                    log_err_exit ("idset_set");
            }
        }
    }
    if (idset_count (ids) > 0)
        s = idset_encode (ids, IDSET_FLAG_RANGE);
    else
        s = strdup ("none");
    idset_destroy (ids);
    return s;
}

int main (int argc, char **argv)
{
    optparse_t *p;
    struct idset *sets[MAX_SETS];
    int nsets;
    bool same_id;
    const char *name;
    const char *expect;
    pmix_status_t expect_status = PMIX_SUCCESS;
    bool info_opt;
    bool check_info;
    bool no_ctxid;
    int local_set;
    int count;
    int rc;
    pmix_value_t *val;
    pmix_proc_t proc;

    log_init ("pmix_group");
    if (!(p = optparse_create ("pmix_group"))
        || optparse_add_option_table (p, opts) != OPTPARSE_SUCCESS
        || optparse_set (p, OPTPARSE_USAGE, opt_usage) != OPTPARSE_SUCCESS)
        log_msg_exit ("error setting up option parsing");
    if (optparse_parse_args (p, argc, argv) < 0)
        exit (1);
    name = optparse_get_str (p, "name", "grp");
    count = optparse_get_int (p, "count", 1);
    same_id = optparse_hasopt (p, "same-id");
    info_opt = optparse_hasopt (p, "info");
    check_info = optparse_hasopt (p, "check-info");
    no_ctxid = optparse_hasopt (p, "no-ctxid");
    local_set = optparse_get_int (p, "local-only", -1);
    expect = optparse_get_str (p, "expect-status", NULL);
    if (expect)
        expect_status = status_decode (expect);

    if ((rc = PMIx_Init (&self, NULL, 0)) != PMIX_SUCCESS)
        log_msg_exit ("PMIx_Init: %s", PMIx_Error_string (rc));

    PMIX_PROC_LOAD (&proc, self.nspace, PMIX_RANK_WILDCARD);
    if ((rc = PMIx_Get (&proc, PMIX_JOB_SIZE, NULL, 0, &val)) != PMIX_SUCCESS)
        log_msg_exit ("PMIx_Get %s: %s", PMIX_JOB_SIZE, PMIx_Error_string (rc));
    unsigned int size = val->data.uint32;
    PMIX_VALUE_RELEASE (val);

    nsets = 0;
    if (optparse_hasopt (p, "procs")) {
        const char *arg;
        optparse_getopt_iterator_reset (p, "procs");
        while ((arg = optparse_getopt_next (p, "procs"))) {
            if (nsets == MAX_SETS)
                log_msg_exit ("too many --procs");
            if (!(sets[nsets++] = idset_decode (arg)))
                log_msg_exit ("could not decode --procs %s", arg);
        }
    }
    else {
        if (!(sets[0] = idset_create (size, 0))
            || idset_range_set (sets[0], 0, size - 1) < 0)
            log_msg_exit ("could not create idset");
        nsets = 1;
    }
    if (local_set >= nsets)
        log_msg_exit ("--local-only=%d: there are %d sets (0-%d)",
                      local_set,
                      nsets,
                      nsets - 1);

    for (int i = 0; i < count; i++) {
        struct idset *ids = sets[i % nsets];
        pmix_proc_t *procs;
        size_t nprocs;
        char grp[64];
        char label[64];
        pmix_info_t info[3];
        size_t ninfo = 0;
        pmix_info_t *results = NULL;
        size_t nresults = 0;
        size_t ctxid = 0;
        bool have_ctxid = false;
        char *members;

        if (!idset_test (ids, self.rank))
            continue;
        nprocs = idset_count (ids);
        PMIX_PROC_CREATE (procs, nprocs);
        unsigned int r = idset_first (ids);
        for (size_t j = 0; j < nprocs; j++) {
            PMIX_PROC_LOAD (&procs[j], self.nspace, r);
            r = idset_next (ids, r);
        }
        snprintf (label, sizeof (label), "%s.%d", name, i);
        if (same_id)
            snprintf (grp, sizeof (grp), "%s", name);
        else
            snprintf (grp, sizeof (grp), "%s", label);
        if (!no_ctxid)
            PMIX_INFO_LOAD (&info[ninfo++],
                            PMIX_GROUP_ASSIGN_CONTEXT_ID,
                            NULL,
                            PMIX_BOOL);
        if (i % nsets == local_set)
            PMIX_INFO_LOAD (&info[ninfo++],
                            PMIX_GROUP_LOCAL_ONLY,
                            NULL,
                            PMIX_BOOL);
        if (info_opt)
            group_info_load (&info[ninfo++], self.rank);
        rc = PMIx_Group_construct (grp,
                                   procs,
                                   nprocs,
                                   info,
                                   ninfo,
                                   &results,
                                   &nresults);
        for (size_t j = 0; j < ninfo; j++)
            PMIX_INFO_DESTRUCT (&info[j]);
        if (expect) {
            if (rc != expect_status)
                log_msg_exit ("%d: %s: %s, expected %s",
                              self.rank,
                              label,
                              PMIx_Error_string (rc),
                              expect);
            if (self.rank == idset_first (ids))
                printf ("%s: %s\n", label, expect);
            PMIX_PROC_FREE (procs, nprocs);
            continue;
        }
        if (rc != PMIX_SUCCESS)
            log_msg_exit ("%d: PMIx_Group_construct %s: %s",
                          self.rank,
                          label,
                          PMIx_Error_string (rc));
        for (size_t j = 0; j < nresults; j++) {
            /* An openpmix 5.0 server gives SIZE_MAX if no ID was assigned.
             */
            if (PMIX_CHECK_KEY (&results[j], PMIX_GROUP_CONTEXT_ID)
                && results[j].value.data.size != SIZE_MAX) {
                ctxid = results[j].value.data.size;
                have_ctxid = true;
            }
        }
        if (!have_ctxid && !no_ctxid)
            log_msg_exit ("%d: %s: no context ID", self.rank, label);
        members = members_encode (results, nresults);
        if (have_ctxid)
            printf ("%s: ctxid=%#zx members=%s\n", label, ctxid, members);
        else
            printf ("%s: ctxid=none members=%s\n", label, members);
        fflush (stdout);
        free (members);
        if (info_opt && check_info) {
            for (size_t j = 0; j < nprocs; j++)
                check_local_cid (&procs[j], ctxid);
        }
        PMIX_INFO_FREE (results, nresults);
        if ((rc = PMIx_Group_destruct (grp, NULL, 0)) != PMIX_SUCCESS)
            log_msg_exit ("%d: PMIx_Group_destruct %s: %s",
                          self.rank,
                          label,
                          PMIx_Error_string (rc));
        PMIX_PROC_FREE (procs, nprocs);
    }
    for (int i = 0; i < nsets; i++)
        idset_destroy (sets[i]);
    if ((rc = PMIx_Finalize (NULL, 0)) != PMIX_SUCCESS)
        log_msg_exit ("PMIx_Finalize: %s", PMIx_Error_string (rc));
    optparse_destroy (p);
    log_fini ();
    return 0;
}

#endif

// vi:ts=4 sw=4 expandtab
