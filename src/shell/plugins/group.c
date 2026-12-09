/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* group.c - handle group callback from openpmix server
 *
 * PMIx_Group_construct() and PMIx_Group_destruct() are collective over
 * the members of a group.  openpmix gives the operation to the host
 * when all local members have entered it.  Open MPI 5.0 and later
 * build communicators from groups this way, for example in
 * MPI_Comm_create_from_group().
 *
 * This file implements the protocol of openpmix 4.2.4+ and 5.x servers.
 * The server packs the endpoint data of the local members into one
 * blob, PMIX_GROUP_ENDPT_DATA.  The host must return the blobs of all
 * participating servers, concatenated in any order, like a fence.
 *
 * A group operation is an exchange on a jobdict, as in fence.c.  The
 * shell puts its blob under a key named for its rank.  Then it enters
 * an exchange among the shells that host the members.  The tag is the
 * operation, the group ID, the ranks of the members, and a sequence
 * number for these.
 *
 * A shell counts only the operations that have members on it.  A
 * group ID can be used again with other members, for example by Open
 * MPI, which makes the ID from a string tag, the first member, and the
 * size.  If the sequence were per group ID, a shell that hosts members
 * of only the second group would not count the first.  The shells then
 * disagree on the tag and the exchange hangs.  All shells that host
 * members of a group count the operations on the same ID and ranks.
 * Thus, the tags agree on all shells.
 *
 * Context ID
 * ----------
 * A construct may ask for a context ID, a number that is unique to the
 * group.  The lowest participating shell is the leader.  It takes the
 * next value of its own counter and adds it to its blob.  All shells
 * read the value of the leader from the exchange.  The ID is:
 *
 *   (leader + 1) << 32 | counter
 *
 * Two groups with different leaders differ in the high bits.  Two
 * groups with the same leader got different counter values.  Thus,
 * the ID is unique within the job.  The ID is never 0.  Open MPI uses 0
 * for MPI_COMM_WORLD.
 *
 * Limitations
 * -----------
 * - All members must be in this job.  Groups that span jobs are not
 *   supported.
 * - Invite, join, and leave are not supported.  openpmix implements
 *   them without the group callback in these versions.
 * - PMIX_TIMEOUT is not supported.
 */

#if HAVE_CONFIG_H
#include "config.h"
#endif
#include <string.h>
#include <assert.h>
#include <stdint.h>
#include <jansson.h>
#include <flux/core.h>
#include <flux/shell.h>
#include <flux/idset.h>
#include <flux/taskmap.h>
#include <pmix.h>
#include <pmix_server.h>

#include "codec.h"
#include "infovec.h"
#include "interthread.h"
#include "jobdict.h"

#include "group.h"

#ifdef HAVE_PMIX_GROUP

#define GROUP_JOBDICT "pmix-group"
#define GROUP_EXIT_TOPIC "pmix.group-exit"

struct group_call {
    pmix_group_operation_t op;
    char *id;
    pmix_proc_t *procs;
    size_t nprocs;
    bool assign_ctxid;
    bool local_only;
    pmix_info_cbfunc_t cbfunc;
    void *cbdata;
    char *tag;
    int leader;
    struct infovec *results;
    struct group_call *next;    // next operation in progress
};

struct group {
    flux_shell_t *shell;
    struct interthread *it;
    const struct taskmap *taskmap;
    int shell_rank;
    int shell_size;
    char nspace[PMIX_MAX_NSLEN + 1]; // this job's namespace
    char key[32];               // this shell's jobdict key
    uint32_t ctxid_counter;     // next counter value if this shell leads
    struct jobdict_tags *tags;
    struct group_call *calls;   // operations in progress, found by tag
};

/* Server callbacks have no argument for an opaque pointer.
 * They find the context here.
 */
static struct group *global_group_ctx;

static const char *op_name (pmix_group_operation_t op)
{
    switch (op) {
        case PMIX_GROUP_CONSTRUCT:
            return "construct";
        case PMIX_GROUP_DESTRUCT:
            return "destruct";
        default:
            return "unknown";
    }
}

/* openpmix calls this when it has packed the reply.
 */
static void group_call_destroy (void *arg)
{
    struct group_call *gcall = arg;
    if (gcall) {
        int saved_errno = errno;
        free (gcall->id);
        free (gcall->procs);
        free (gcall->tag);
        infovec_destroy (gcall->results);
        free (gcall);
        errno = saved_errno;
    }
}

static struct group_call *group_call_create (void)
{
    struct group_call *gcall;

    if (!(gcall = calloc (1, sizeof (*gcall)))
        || !(gcall->results = infovec_create ())) {
        group_call_destroy (gcall);
        return NULL;
    }
    gcall->leader = -1;
    return gcall;
}

static void calls_push (struct group *grp, struct group_call *gcall)
{
    gcall->next = grp->calls;
    grp->calls = gcall;
}

static struct group_call *calls_pop (struct group *grp, const char *tag)
{
    struct group_call **pp;

    for (pp = &grp->calls; *pp != NULL; pp = &(*pp)->next) {
        if (!strcmp ((*pp)->tag, tag)) {
            struct group_call *gcall = *pp;
            *pp = gcall->next;
            gcall->next = NULL;
            return gcall;
        }
    }
    return NULL;
}

/* Give the result to openpmix.  openpmix owns gcall after this.
 */
static void group_call_finish (struct group_call *gcall, int status)
{
    if (status != PMIX_SUCCESS) {
        gcall->cbfunc (status, NULL, 0, gcall->cbdata, NULL, NULL);
        group_call_destroy (gcall);
        return;
    }
    gcall->cbfunc (status,
                   infovec_info (gcall->results),
                   infovec_count (gcall->results),
                   gcall->cbdata,
                   group_call_destroy,
                   gcall);
}

/* Set the results of a construct.  The server gives the membership to
 * each member.  Each member sends it back on destruct, and a 4.x or 5.x
 * server refuses a destruct without members.  Thus, the membership is
 * set even if the members did not ask for it.
 */
static int construct_results (struct group *grp,
                              struct group_call *gcall,
                              uint32_t counter,
                              void *data,
                              size_t ndata)
{
    if (infovec_set_proc_array (gcall->results,
                                PMIX_GROUP_MEMBERSHIP,
                                gcall->procs,
                                gcall->nprocs) < 0)
        goto error;
    if (gcall->assign_ctxid) {
        size_t ctxid = ((size_t)(gcall->leader + 1) << 32) | counter;
        if (infovec_set_size (gcall->results,
                              PMIX_GROUP_CONTEXT_ID,
                              ctxid) < 0)
            goto error;
        shell_trace ("group %s context ID %#zx", gcall->id, ctxid);
    }
    /* A 4.x or 5.x server logs an error if the data is empty.
     */
    if (ndata > 0) {
        if (infovec_set_byte_object_new (gcall->results,
                                         PMIX_GROUP_ENDPT_DATA,
                                         data,
                                         ndata) < 0)
            goto error;
    }
    else
        free (data);
    return 0;
error:
    free (data);
    return -1;
}

/* Concatenate the blobs in result into one buffer, and get the counter
 * of the leader.  The caller must free the buffer.
 */
static int result_parse (struct group_call *gcall,
                         json_t *result,
                         void **datap,
                         size_t *ndatap,
                         uint32_t *counterp)
{
    char leader_key[32];
    const char *key;
    json_t *value;
    json_t *xdata;
    json_int_t counter = -1;
    size_t bufsize = 0;
    size_t size = 0;
    uint8_t *data;

    snprintf (leader_key, sizeof (leader_key), "%d", gcall->leader);
    json_object_foreach (result, key, value) {
        ssize_t chunksize;
        if (json_unpack (value, "{s:o}", "data", &xdata) < 0
            || (chunksize = codec_data_decode_bufsize (xdata)) < 0)
            return -1;
        bufsize += chunksize;
        if (!strcmp (key, leader_key)
            && json_unpack (value, "{s:I}", "counter", &counter) < 0)
            return -1;
    }
    if (counter < 0 || counter > UINT32_MAX)
        return -1;
    if (!(data = malloc (bufsize > 0 ? bufsize : 1)))
        return -1;
    json_object_foreach (result, key, value) {
        ssize_t chunksize;
        xdata = json_object_get (value, "data");
        if ((chunksize = codec_data_decode_tobuf (xdata,
                                                  data + size,
                                                  bufsize - size)) < 0) {
            free (data);
            return -1;
        }
        size += chunksize;
    }
    *datap = data;
    *ndatap = size;
    *counterp = counter;
    return 0;
}

/* The jobdict exchange is complete on this shell.  It may have failed.
 */
static int exchange_exit_cb (flux_plugin_t *p,
                             const char *topic,
                             flux_plugin_arg_t *args,
                             void *arg)
{
    struct group *grp = arg;
    const char *tag;
    const char *errmsg = NULL;
    json_t *result = NULL;
    struct group_call *gcall;
    void *data = NULL;
    size_t ndata = 0;
    uint32_t counter = 0;
    int status = PMIX_ERROR;

    if (flux_plugin_arg_unpack (args,
                                FLUX_PLUGIN_ARG_IN,
                                "{s:s s?s s?o}",
                                "tag", &tag,
                                "errmsg", &errmsg,
                                "result", &result) < 0) {
        shell_warn ("error unpacking %s args", topic);
        return -1;
    }
    if (!(gcall = calls_pop (grp, tag))) {
        shell_warn ("%s: no group operation in progress for %s", topic, tag);
        return -1;
    }
    if (errmsg) {
        shell_warn ("pmix group exchange %s failed: %s", gcall->tag, errmsg);
        goto done;
    }
    if (gcall->op == PMIX_GROUP_CONSTRUCT) {
        if (!result
            || result_parse (gcall, result, &data, &ndata, &counter) < 0) {
            shell_warn ("error accessing pmix group exchanged data");
            goto done;
        }
        if (construct_results (grp, gcall, counter, data, ndata) < 0) {
            shell_warn ("error setting pmix group results");
            status = PMIX_ERR_NOMEM;
            goto done;
        }
    }
    status = PMIX_SUCCESS;
done:
    shell_trace ("completed pmix group exchange %s: size %zu %s",
                 gcall->tag,
                 ndata,
                 PMIx_Error_string (status));
    group_call_finish (gcall, status);
    return 0;
}

/* Find the shells that host the members.  Return them as a new idset.
 * Set *statusp to PMIX_SUCCESS or an error.
 */
static struct idset *participants_create (struct group *grp,
                                          struct group_call *gcall,
                                          int *statusp)
{
    struct idset *ids;
    int status = PMIX_ERR_NOT_SUPPORTED;

    if (gcall->nprocs == 0) {
        *statusp = PMIX_ERR_BAD_PARAM;
        return NULL;
    }
    if (!(ids = idset_create (0, IDSET_FLAG_AUTOGROW))) {
        *statusp = PMIX_ERR_NOMEM;
        return NULL;
    }
    for (size_t i = 0; i < gcall->nprocs; i++) {
        const pmix_proc_t *proc = &gcall->procs[i];
        int nodeid;

        if (strcmp (proc->nspace, grp->nspace) != 0) {
            shell_warn ("group %s: a member in another namespace"
                        " is not supported",
                        gcall->id);
            goto error;
        }
        if (proc->rank == PMIX_RANK_WILDCARD) {
            if (idset_range_set (ids, 0, grp->shell_size - 1) < 0) {
                status = PMIX_ERR_NOMEM;
                goto error;
            }
            continue;
        }
        if ((nodeid = taskmap_nodeid (grp->taskmap, proc->rank)) < 0) {
            shell_warn ("group %s names rank %u, which is not in the job",
                        gcall->id,
                        (unsigned int)proc->rank);
            status = PMIX_ERR_BAD_PARAM;
            goto error;
        }
        if (idset_set (ids, nodeid) < 0) {
            status = PMIX_ERR_NOMEM;
            goto error;
        }
    }
    if (!idset_test (ids, grp->shell_rank)) {
        shell_warn ("group %s has no members on this shell", gcall->id);
        status = PMIX_ERR_BAD_PARAM;
        goto error;
    }
    *statusp = PMIX_SUCCESS;
    return ids;
error:
    idset_destroy (ids);
    *statusp = status;
    return NULL;
}

/* Encode the ranks of the members.  Clients can list the members in
 * different orders, but the set is the same.  If a member is the
 * wildcard rank, the group is all ranks.  Return NULL on failure.
 */
static char *members_encode (struct group_call *gcall)
{
    struct idset *ids;
    char *s = NULL;

    for (size_t i = 0; i < gcall->nprocs; i++) {
        if (gcall->procs[i].rank == PMIX_RANK_WILDCARD)
            return strdup ("all");
    }
    if (!(ids = idset_create (0, IDSET_FLAG_AUTOGROW)))
        return NULL;
    for (size_t i = 0; i < gcall->nprocs; i++) {
        if (idset_set (ids, gcall->procs[i].rank) < 0)
            goto done;
    }
    s = idset_encode (ids, IDSET_FLAG_RANGE);
done:
    idset_destroy (ids);
    return s;
}

/* Create the exchange tag.  The members of a group enter its
 * operations in the same order.  See the comment at the top of the
 * file.  Return NULL on failure.
 */
static char *tag_create (struct group *grp, struct group_call *gcall)
{
    char *members;
    char *set;
    char *tag;
    int rc;

    if (!(members = members_encode (gcall)))
        return NULL;
    rc = asprintf (&set, "%s:%s:%s", op_name (gcall->op), gcall->id, members);
    free (members);
    if (rc < 0)
        return NULL;
    tag = jobdict_tags_next (grp->tags, set);
    free (set);
    return tag;
}

static void group_shell_cb (const flux_msg_t *msg, void *arg)
{
    struct group *grp = arg;
    int op;
    int assign_ctxid;
    int local_only;
    const char *id;
    json_t *xprocs;
    json_t *xdata;
    json_t *xcbfunc;
    json_t *xcbdata;
    json_t *value = NULL;
    struct group_call *gcall;
    struct idset *participants = NULL;
    char *participants_str = NULL;
    int rc;

    /* The members are waiting on this answer.  Decode the callback
     * before anything that can fail, so that a bad message does not
     * leave the operation outstanding.
     */
    if (!(gcall = group_call_create ())
        || flux_msg_unpack (msg,
                            "{s:i s:s s:o s:b s:b s:o s:o s:o}",
                            "op", &op,
                            "id", &id,
                            "procs", &xprocs,
                            "assign_ctxid", &assign_ctxid,
                            "local_only", &local_only,
                            "data", &xdata,
                            "cbfunc", &xcbfunc,
                            "cbdata", &xcbdata) < 0
        || codec_pointer_decode (xcbfunc, (void **)&gcall->cbfunc) < 0
        || codec_pointer_decode (xcbdata, &gcall->cbdata) < 0
        || gcall->cbfunc == NULL) {
        shell_warn ("error unpacking interthread group_upcall message");
        group_call_destroy (gcall);
        return;
    }
    gcall->op = op;
    gcall->assign_ctxid = assign_ctxid ? true : false;
    gcall->local_only = local_only ? true : false;
    if (!(gcall->id = strdup (id))
        || codec_proc_array_decode (xprocs,
                                    &gcall->procs,
                                    &gcall->nprocs) < 0) {
        shell_warn ("error decoding interthread group_upcall message");
        rc = PMIX_ERR_NOMEM;
        goto error;
    }
    if (op != PMIX_GROUP_CONSTRUCT && op != PMIX_GROUP_DESTRUCT) {
        shell_warn ("group %s: unknown operation %d", gcall->id, op);
        rc = PMIX_ERR_NOT_SUPPORTED;
        goto error;
    }
    /* openpmix has constructed a group of local members by itself.
     * It tells the host so that the host can track the group.  This
     * shell leads.  It assigns a context ID if one was asked for.
     * group_server_cb() answers a local destruct.
     */
    if (gcall->local_only) {
        uint32_t counter = 0;

        assert (gcall->op == PMIX_GROUP_CONSTRUCT);
        shell_trace ("pmix group %s %s is local",
                     op_name (gcall->op),
                     gcall->id);
        gcall->leader = grp->shell_rank;
        if (gcall->assign_ctxid)
            counter = grp->ctxid_counter++;
        if (construct_results (grp, gcall, counter, NULL, 0) < 0) {
            rc = PMIX_ERR_NOMEM;
            goto error;
        }
        group_call_finish (gcall, PMIX_SUCCESS);
        return;
    }
    if (!(participants = participants_create (grp, gcall, &rc)))
        goto error;
    if (!(participants_str = idset_encode (participants, IDSET_FLAG_RANGE))) {
        shell_warn ("error encoding group participants");
        rc = PMIX_ERR_NOMEM;
        goto error;
    }
    if (!(gcall->tag = tag_create (grp, gcall))) {
        shell_warn ("error creating group exchange tag");
        rc = PMIX_ERR_NOMEM;
        goto error;
    }
    gcall->leader = idset_first (participants);
    if (gcall->op == PMIX_GROUP_DESTRUCT)
        value = json_pack ("{s:s}", "data", "");
    else if (gcall->leader == grp->shell_rank)
        value = json_pack ("{s:O s:I}",
                           "data", xdata,
                           "counter", (json_int_t)grp->ctxid_counter++);
    else
        value = json_pack ("{s:O}", "data", xdata);
    if (!value) {
        rc = PMIX_ERR_NOMEM;
        goto error;
    }
    shell_trace ("starting pmix group exchange %s: size %zi",
                 gcall->tag,
                 codec_data_length (xdata));
    if (jobdict_call (grp->shell,
                      "jobdict.put",
                      NULL,
                      "{s:s s:s s:O}",
                      "name", GROUP_JOBDICT,
                      "key", grp->key,
                      "value", value) < 0) {
        rc = PMIX_ERROR;
        goto error;
    }
    /* The exchange can complete before jobdict.exchange returns.
     * The operation must be in the list before the exit callback runs.
     */
    calls_push (grp, gcall);
    if (jobdict_call (grp->shell,
                      "jobdict.exchange",
                      NULL,
                      "{s:s s:s s:s s:s}",
                      "name", GROUP_JOBDICT,
                      "tag", gcall->tag,
                      "participants", participants_str,
                      "exit_topic", GROUP_EXIT_TOPIC) < 0) {
        (void)calls_pop (grp, gcall->tag);
        rc = PMIX_ERROR;
        goto error;
    }
    json_decref (value);
    free (participants_str);
    idset_destroy (participants);
    return;
error:
    json_decref (value);
    free (participants_str);
    idset_destroy (participants);
    group_call_finish (gcall, rc);
}

/* This runs in the server thread.  Take what the shell thread needs
 * from the directives here.  Some are types that codec cannot encode.
 */
pmix_status_t group_server_cb (pmix_group_operation_t op,
                               char id[],
                               const pmix_proc_t procs[],
                               size_t nprocs,
                               const pmix_info_t directives[],
                               size_t ndirs,
                               pmix_info_cbfunc_t cbfunc,
                               void *cbdata)
{
    struct group *grp = global_group_ctx;
    bool assign_ctxid = false;
    bool local_only = false;
    const void *data = NULL;
    size_t ndata = 0;
    json_t *xprocs = NULL;
    json_t *xdata = NULL;
    json_t *xcbfunc = NULL;
    json_t *xcbdata = NULL;
    int rc = PMIX_SUCCESS;

    for (size_t i = 0; i < ndirs; i++) {
        const pmix_info_t *info = &directives[i];
        if (PMIX_CHECK_KEY (info, PMIX_GROUP_ASSIGN_CONTEXT_ID))
            assign_ctxid = PMIX_INFO_TRUE (info);
        else if (PMIX_CHECK_KEY (info, PMIX_GROUP_LOCAL_ONLY))
            local_only = PMIX_INFO_TRUE (info);
        else if (PMIX_CHECK_KEY (info, PMIX_GROUP_ENDPT_DATA)
                 && info->value.type == PMIX_BYTE_OBJECT) {
            data = info->value.data.bo.bytes;
            ndata = info->value.data.bo.size;
        }
    }
    /* openpmix has destructed a group of local members by itself.  It
     * tells the host so that the host can track the group.  The host
     * has nothing to do.  openpmix 4.2 and 5.0 call the host a second
     * time for this operation if the host returns PMIX_SUCCESS.  Thus,
     * answer here.
     */
    if (op == PMIX_GROUP_DESTRUCT && local_only)
        return PMIX_OPERATION_SUCCEEDED;
    if (!(xprocs = codec_proc_array_encode (procs, nprocs))
        || !(xdata = codec_data_encode (data, ndata))
        || !(xcbfunc = codec_pointer_encode (cbfunc))
        || !(xcbdata = codec_pointer_encode (cbdata))
        || interthread_send_pack (grp->it,
                                  "group_upcall",
                                  "{s:i s:s s:O s:b s:b s:O s:O s:O}",
                                  "op", (int)op,
                                  "id", id,
                                  "procs", xprocs,
                                  "assign_ctxid", assign_ctxid,
                                  "local_only", local_only,
                                  "data", xdata,
                                  "cbfunc", xcbfunc,
                                  "cbdata", xcbdata) < 0) {
        fprintf (stderr, "error sending group_upcall interthread message\n");
        rc = PMIX_ERROR;
    }
    json_decref (xprocs);
    json_decref (xdata);
    json_decref (xcbfunc);
    json_decref (xcbdata);
    return rc;
}

void group_destroy (struct group *grp)
{
    if (grp) {
        int saved_errno = errno;
        while (grp->calls) {
            struct group_call *gcall = grp->calls;
            grp->calls = gcall->next;
            group_call_destroy (gcall);
        }
        jobdict_tags_destroy (grp->tags);
        free (grp);
        errno = saved_errno;
        global_group_ctx = NULL;
    }
}

struct group *group_create (flux_plugin_t *p, struct interthread *it, int k)
{
    flux_shell_t *shell = flux_plugin_get_shell (p);
    struct group *grp;
    flux_jobid_t id;

    if (!(grp = calloc (1, sizeof (*grp))))
        return NULL;
    grp->shell = shell;
    grp->it = it;
    if (!(grp->tags = jobdict_tags_create ()))
        goto error;
    if (flux_shell_info_unpack (shell,
                                "{s:I s:i s:i}",
                                "jobid", &id,
                                "rank", &grp->shell_rank,
                                "size", &grp->shell_size) < 0)
        goto error;
    /* The namespace is the jobid in F58, as in main.c.
     */
    if (flux_job_id_encode (id, "f58", grp->nspace, sizeof (grp->nspace)) < 0)
        goto error;
    if (!(grp->taskmap = flux_shell_get_taskmap (shell)))
        goto error;
    snprintf (grp->key, sizeof (grp->key), "%d", grp->shell_rank);
    if (interthread_register (it, "group_upcall", group_shell_cb, grp) < 0)
        goto error;
    if (flux_plugin_add_handler (p,
                                 GROUP_EXIT_TOPIC,
                                 exchange_exit_cb,
                                 grp) < 0)
        goto error;
    if (jobdict_create (shell, GROUP_JOBDICT, k) < 0)
        goto error;
    global_group_ctx = grp;
    return grp;
error:
    group_destroy (grp);
    return NULL;
}

#endif // HAVE_PMIX_GROUP

// vi:ts=4 sw=4 expandtab
