/************************************************************\
 * Copyright 2021 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* main.c - main entry point for flux pmix shell plugin
 */

#if HAVE_CONFIG_H
#include "config.h"
#endif
#include <argz.h>
#include <errno.h>
#include <limits.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <jansson.h>
#include <flux/shell.h>
#include <flux/taskmap.h>
#include <flux/idset.h>

#include <pmix_server.h>
#include <pmix.h>

#ifndef PMIX_PROC_INFO_ARRAY
#define PMIX_PROC_INFO_ARRAY PMIX_PROC_DATA // needed for pmix 3.2.3
#endif
#ifndef PMIX_REINCARNATION
#define PMIX_REINCARNATION "pmix.reinc" // added in pmix 4.0
#endif
#ifndef PMIX_NODE_OVERSUBSCRIBED
#define PMIX_NODE_OVERSUBSCRIBED "pmix.ndosub" // added in pmix 4.0
#endif
#ifndef PMIX_APP_ARGV
#define PMIX_APP_ARGV "pmix.app.argv" // added in pmix 4.0
#endif

#include "src/common/libutil/strlcpy.h"

#include "infovec.h"
#include "maps.h"
#include "interthread.h"
#include "fence.h"
#include "abort.h"
#include "notify.h"
#include "dmodex.h"
#include "group.h"
#include "query.h"
#include "alloc.h"
#include "capture.h"
#include "log.h"
#include "topo.h"

struct px {
    flux_shell_t *shell;
    flux_jobid_t id;
    char nspace[PMIX_MAX_NSLEN + 1];
    int shell_rank;
    int local_nprocs;
    int total_nprocs;
    const struct taskmap *taskmap;
    const char *job_tmpdir;
    char *nsdir;            // PMIX_NSDIR, under job_tmpdir
    bool server_initialized;
    struct interthread *it;
    struct fence *fence;
    struct abort *abort;
    struct notify *notify;
    struct dmodex *dmodex;
#ifdef HAVE_PMIX_GROUP
    struct group *group;
#endif
    struct query *query;
    struct alloc *alloc;
    const char *wire;       // pmix.wire option, or NULL
    struct capture *capture;
    struct log *log;
    struct topo *topo;      // topology shared with clients, or NULL
    bool nomap;             // pmix.nomap: omit PMIX_ANL_MAP
};

/* PMIx_server_init() copies the module with the library's own sizeof,
 * and each openpmix major appends members, so a library newer than
 * the build reads past the module.  The pad makes what it reads NULL,
 * which every openpmix treats as "not provided", so a load that
 * version_check() lets through does not hand the library stray
 * pointers as callbacks.  16 covers 3.2 to 7.0 twice over.
 */
static struct {
    pmix_server_module_t module;
    void *pad[16];
} server_callbacks;

static void px_destroy (struct px *px)
{
    if (px) {
        int rc;
        int saved_errno = errno;
        notify_destroy (px->notify);
        if (px->server_initialized) {
            if ((rc = PMIx_server_finalize ()) != PMIX_SUCCESS)
                shell_warn ("PMIx_server_finalize: %s", PMIx_Error_string (rc));
        }
        abort_destroy (px->abort);
        fence_destroy (px->fence);
        dmodex_destroy (px->dmodex);
#ifdef HAVE_PMIX_GROUP
        group_destroy (px->group);
#endif
        query_destroy (px->query);
        alloc_destroy (px->alloc);
        log_destroy (px->log);
        capture_destroy (px->capture);
        interthread_destroy (px->it);
        topo_destroy (px->topo); // after finalize: the server borrows it
        free (px->nsdir);
        free (px);
        errno = saved_errno;
    }
}

static int set_lpeers (struct infovec *iv,
                       const char *key,
                       const struct taskmap *taskmap,
                       int shell_rank)
{
    const struct idset *ids;
    char *s;

    if (!(ids = taskmap_taskids (taskmap, shell_rank))
        || !(s = idset_encode (ids, 0)))
        return -1;
    shell_debug ("local_peers = %s", s);
    if (infovec_set_str_new (iv, key, s) < 0) { // steals s
        free (s);
        return -1;
    }
    return 0;
}

/* Join the command of the job's one application with spaces, as
 * OpenPMIx does for a spawned application (pmix_pfexec.c).  The
 * Standard requires PMIX_APP_ARGV of every registration (17.2.3.1)
 * and, with one application, lets it stand as an individual entry.
 */
static int set_app_argv (struct infovec *iv,
                         const char *key,
                         flux_shell_t *shell)
{
    json_t *command;
    size_t index;
    json_t *arg;
    char *argz = NULL;
    size_t argz_len = 0;

    if (flux_shell_info_unpack (shell,
                                "{s:{s:[{s:o}]}}",
                                "jobspec",
                                "tasks",
                                "command", &command) < 0)
        return -1;
    json_array_foreach (command, index, arg) {
        const char *s = json_string_value (arg);
        if (!s || argz_add (&argz, &argz_len, s) != 0) {
            free (argz);
            return -1;
        }
    }
    if (!argz)
        return -1;
    argz_stringify (argz, argz_len, ' ');
    shell_debug ("app_argv = %s", argz);
    if (infovec_set_str_new (iv, key, argz) < 0) { // steals argz
        free (argz);
        return -1;
    }
    return 0;
}

/* The PMI-1 process mapping of RFC 13.  MPICH builds its node map
 * from this key when it fetches it and the server provides it, and
 * otherwise resolves the map itself with PMIx_Resolve_nodes() and one
 * PMIx_Resolve_peers() per node from every rank.  pmix.nomap omits
 * the key so that path can be exercised.
 */
static int set_anl_map (struct infovec *iv,
                        const char *key,
                        const struct taskmap *taskmap)
{
    char *s;

    if (!(s = taskmap_encode (taskmap, TASKMAP_ENCODE_PMI)))
        return -1;
    shell_debug ("anl_map = %s", s);
    if (infovec_set_str_new (iv, key, s) < 0) { // steals s
        free (s);
        return -1;
    }
    return 0;
}

static int set_node_list (struct infovec *iv,
                          const char *key,
                          char **nodenames)
{
    char *s = NULL;
    size_t len = 0;

    for (int i = 0; nodenames[i]; i++) {
        if (argz_add (&s, &len, nodenames[i]) != 0) {
            free (s);
            return -1;
        }
    }
    argz_stringify (s, len, ',');
    if (infovec_set_str_new (iv, key, s) < 0) { // steals s
        free (s);
        return -1;
    }
    return 0;
}

static int set_node_map (struct infovec *iv,
                         const char *key,
                         flux_shell_t *shell)
{
    char *raw;
    char *cooked;
    int rc;

    if (!(raw = maps_node_create (shell)))
        return -1;
    shell_debug ("node_map = %s", raw);
    if ((rc = PMIx_generate_regex (raw, &cooked)) != PMIX_SUCCESS) {
        free (raw);
        shell_warn ("PMIx_generate_regex: %s", PMIx_Error_string (rc));
        return -1;
    }
    if (infovec_set_str_new (iv, key, cooked) < 0) { // steals cooked
        free (cooked);
        free (raw);
        return -1;
    }
    free (raw);
    return 0;
}

/* Register the node realm for every node in the job: hostname, nodeid,
 * local peers (as a string and as procs), local size, local leader,
 * and whether the node is oversubscribed, as the Standard lists for
 * PMIx_server_register_nspace().  openpmix can derive all of this
 * from the node and proc maps, but what each version derives differs,
 * so it is set here from the taskmap and openpmix passes it through.
 *
 * This node is also registered under its real hostname.  When several
 * shells share a host, maps_node_create() makes their names unique by
 * appending the shell rank, so the node map says "host0,host1" where
 * the host is "host".  openpmix finds "its own" node by matching
 * gethostname() against the registered names and aliases.  With no
 * alias, that match fails, and the server adds a second entry for the
 * real name on its own - so clients see three nodes for a two node
 * job, one of them with no nodeid.  Registering the real hostname as
 * an alias of this shell's node makes the match succeed.
 */
static int set_node_infos (struct infovec *iv,
                           const char *key,
                           flux_shell_t *shell,
                           const char *nspace,
                           char **nodenames,
                           const struct taskmap *taskmap,
                           int shell_rank)
{
    char hostname[HOST_NAME_MAX + 1];

    if (gethostname (hostname, sizeof (hostname)) < 0)
        return -1;
    hostname[sizeof (hostname) - 1] = '\0';

    for (int nodeid = 0; nodenames[nodeid]; nodeid++) {
        struct infovec *ni = NULL;
        const struct idset *ids;
        char *peers = NULL;
        int ncores;
        bool alias = nodeid == shell_rank
                     && strcmp (nodenames[nodeid], hostname) != 0;

        if (flux_shell_rank_info_unpack (shell,
                                         nodeid,
                                         "{s:{s:i}}",
                                         "resources",
                                         "ncores", &ncores) < 0)
            return -1;
        if (!(ids = taskmap_taskids (taskmap, nodeid))
            || !(peers = idset_encode (ids, 0))
            || !(ni = infovec_create ())
            || infovec_set_str (ni, PMIX_HOSTNAME, nodenames[nodeid]) < 0
            || infovec_set_u32 (ni, PMIX_NODEID, nodeid) < 0
            || (alias
                && infovec_set_str (ni, PMIX_HOSTNAME_ALIASES, hostname) < 0)
            || infovec_set_str (ni, PMIX_LOCAL_PEERS, peers) < 0
            || infovec_set_u32 (ni, PMIX_LOCAL_SIZE, idset_count (ids)) < 0
            || infovec_set_rank (ni, PMIX_LOCALLDR, idset_first (ids)) < 0
            || infovec_set_procs (ni, PMIX_LOCAL_PROCS, nspace, ids) < 0
            || infovec_set_bool (ni, PMIX_NODE_OVERSUBSCRIBED,
                                 idset_count (ids) > ncores) < 0
            || infovec_set_infovec_new (iv, key, ni) < 0) {
            shell_warn ("error setting %s for node %d", key, nodeid);
            infovec_destroy (ni);
            free (peers);
            return -1;
        }
        free (peers);
    }
    return 0;
}

static void nodenames_destroy (char **names)
{
    for (int i = 0; names && names[i]; i++)
        free (names[i]);
    free (names);
}

/* Split the node map into a NULL-terminated array indexed by nodeid.
 */
static char **nodenames_create (flux_shell_t *shell, int *countp)
{
    char *list;
    char **names;
    int count = 1;

    if (!(list = maps_node_create (shell)))
        return NULL;
    for (const char *s = list; *s; s++)
        if (*s == ',')
            count++;
    if (!(names = calloc (count + 1, sizeof (*names)))) {
        free (list);
        return NULL;
    }
    count = 0;
    for (char *s = strtok (list, ","); s; s = strtok (NULL, ",")) {
        if (!(names[count++] = strdup (s))) {
            nodenames_destroy (names);
            free (list);
            return NULL;
        }
    }
    free (list);
    *countp = count;
    return names;
}

static int set_proc_map (struct infovec *iv,
                         const char *key,
                         const struct taskmap *taskmap)
{
    char *raw;
    char *cooked;
    int rc;

    if (!(raw = taskmap_encode (taskmap, TASKMAP_ENCODE_RAW_DERANGED)))
        return -1;
    shell_debug ("proc_map = %s", raw);
    if ((rc = PMIx_generate_ppn (raw, &cooked)) != PMIX_SUCCESS) {
        free (raw);
        shell_warn ("PMIx_generate_ppn: %s", PMIx_Error_string (rc));
        return -1;
    }
    if (infovec_set_str_new (iv, key, cooked) < 0) { // steals cooked
        free (cooked);
        free (raw);
        return -1;
    }
    free (raw);
    return 0;
}

static int get_local_rank (const struct taskmap *taskmap,
                           int nodeid,
                           int rank)
{
    const struct idset *ranks;
    unsigned int i;
    int local_rank = 0;

    if (!(ranks = taskmap_taskids (taskmap, nodeid)))
        return -1;
    i = idset_first (ranks);
    while (i != IDSET_INVALID_ID) {
        if (i == rank)
            return local_rank;
        local_rank++;
        i = idset_next (ranks, i);
    }
    return -1;
}

/* Register the process realm for every rank, as the Standard lists
 * for PMIx_server_register_nspace().  The global and app ranks are the
 * rank, since a job is one application with no rank offset; nothing
 * is spawned or restarted.  The hostname is optional in the Standard
 * but MPICH needs it for every rank: its init asks a node realm key of
 * each rank, and openpmix 5.0 through 6.1 clients crash if the
 * hostname of the target rank is not in their cache.
 */
static int set_proc_infos (struct infovec *iv,
                           const char *key,
                           struct px *px,
                           char **nodenames)
{
    struct infovec *ri;

    for (int i = 0; i < px->total_nprocs; i++) {
        int nodeid;
        int local_rank;

        if ((nodeid = taskmap_nodeid (px->taskmap, i)) < 0
            || (local_rank = get_local_rank (px->taskmap, nodeid, i)) < 0)
            return -1;

        if (!(ri = infovec_create ())
            || infovec_set_rank (ri, PMIX_RANK, i) < 0
            || infovec_set_rank (ri, PMIX_GLOBAL_RANK, i) < 0
            || infovec_set_rank (ri, PMIX_APP_RANK, i) < 0
            || infovec_set_u32 (ri, PMIX_NODEID, nodeid) < 0
            || infovec_set_u16 (ri, PMIX_LOCAL_RANK, local_rank) < 0
            || infovec_set_u16 (ri, PMIX_NODE_RANK, local_rank) < 0
            || infovec_set_str (ri, PMIX_HOSTNAME, nodenames[nodeid]) < 0
            || infovec_set_bool (ri, PMIX_SPAWNED, false) < 0
            || infovec_set_u32 (ri, PMIX_REINCARNATION, 0) < 0
            || infovec_set_infovec_new (iv, key, ri) < 0) {
            shell_warn ("error setting %s for rank %d", key, i);
            infovec_destroy (ri);
            return -1;
        }
    }
    return 0;
}

/* The pmix.wire option names the encodings a client may select.  A
 * client picks one by which server URI variables it finds, in its
 * own fixed order, so hiding every variable but these leaves it the
 * listed ones.  The names are the encodings openpmix has shipped; a
 * release that adds one needs an entry here.
 */
static const struct {
    const char *name;
    const char *var;
} wire_encodings[] = {
    { "v2",  "PMIX_SERVER_URI2" },
    { "v21", "PMIX_SERVER_URI21" },
    { "v3",  "PMIX_SERVER_URI3" },
    { "v4",  "PMIX_SERVER_URI4" },
    { "v41", "PMIX_SERVER_URI41" },
    { "v51", "PMIX_SERVER_URI51" },
    { "v61", "PMIX_SERVER_URI61" },
};

static bool wire_known (const char *name)
{
    for (size_t i = 0; i < sizeof (wire_encodings) / sizeof (wire_encodings[0]); i++) {
        if (!strcmp (wire_encodings[i].name, name))
            return true;
    }
    return false;
}

/* Check that every name in a comma separated list is an encoding we
 * know how to select.  Returns 0 if so, -1 if not.
 */
static int wire_list_check (const char *list)
{
    char *argz = NULL;
    size_t argz_len;
    const char *entry = NULL;
    int rc = 0;

    if (argz_create_sep (list, ',', &argz, &argz_len) != 0)
        return -1;
    while ((entry = argz_next (argz, argz_len, entry))) {
        if (!wire_known (entry)) {
            rc = -1;
            break;
        }
    }
    free (argz);
    return rc;
}

/* Leave the task only the URI variables for the encodings in 'list',
 * so that it selects among those.  Returns -1 if the server offered
 * none of them, since the task would then have no server to find.
 */
static int wire_list_apply (const char *list, flux_cmd_t *cmd)
{
    size_t n = sizeof (wire_encodings) / sizeof (wire_encodings[0]);
    bool keep[sizeof (wire_encodings) / sizeof (wire_encodings[0])];
    bool any = false;
    char *argz = NULL;
    size_t argz_len;
    const char *entry = NULL;

    memset (keep, 0, sizeof (keep));
    if (argz_create_sep (list, ',', &argz, &argz_len) != 0)
        return -1;
    while ((entry = argz_next (argz, argz_len, entry))) {
        for (size_t i = 0; i < n; i++) {
            if (!strcmp (wire_encodings[i].name, entry))
                keep[i] = true;
        }
    }
    free (argz);
    for (size_t i = 0; i < n; i++) {
        if (keep[i]) {
            if (flux_cmd_getenv (cmd, wire_encodings[i].var))
                any = true;
        }
        else
            flux_cmd_unsetenv (cmd, wire_encodings[i].var);
    }
    return any ? 0 : -1;
}

static bool member_of_csv (const char *list, const char *name)
{
    char *argz = NULL;
    size_t argz_len;

    if (argz_create_sep (list, ',', &argz, &argz_len) == 0) {
        const char *entry = NULL;

        while ((entry = argz_next (argz, argz_len, entry))) {
            if (!strcmp (entry, name)) {
                free (argz);
                return true;
            }
        }
        free (argz);
    }
    return false;
}

/* The plugin is built against one openpmix and may load another, since
 * every version since 2.x has the same soname.  Within a major series
 * the interface the plugin uses is unchanged, so a minor or release
 * difference is only worth a warning, and -o pmix.version-check=off
 * quiets it.  Across majors it is not: pmix_server_module_t gains
 * members, and before 4.0 PMIx_Register_event_handler() returned
 * nothing.  Refuse the combination, since it is untested and may
 * crash, unless -o pmix.version-check=off accepts it; the pad on
 * server_callbacks keeps the module copy safe at least.
 *
 * PMIx_Get_version() returns "3.2.5a1" on 3.2 and "OpenPMIx 5.0.7a1
 * (...)" on later versions; the numbers follow the optional name.
 */
/* Parse the major version of the openpmix the plugin is running on,
 * from PMIx_Get_version(), or return -1.
 */
static int runtime_major (void)
{
    const char *s = PMIx_Get_version ();
    unsigned major;

    if (!strncmp (s, "OpenPMIx ", 9))
        s += 9;
    if (sscanf (s, "%u.", &major) != 1)
        return -1;
    return major;
}

static int version_check (flux_shell_t *shell, int shell_rank)
{
    const char *opt = NULL;
    const char *s = PMIx_Get_version ();
    unsigned major, minor, release;

    if (flux_shell_getopt_unpack (shell,
                                  "pmix",
                                  "{s?s}",
                                  "version-check", &opt) < 0
        || (opt && strcmp (opt, "on") != 0 && strcmp (opt, "off") != 0)) {
        shell_log_error ("pmix.version-check must be \"on\" or \"off\"");
        return -1;
    }
    if (opt && !strcmp (opt, "off"))
        return 0;
    if (!strncmp (s, "OpenPMIx ", 9))
        s += 9;
    /* Every rank fails, so none initializes the server on the wrong
     * library, but one message is enough.
     */
    if (sscanf (s, "%u.%u.%u", &major, &minor, &release) != 3) {
        if (shell_rank == 0)
            shell_log_error ("cannot parse openpmix version \"%s\""
                             " (-o pmix.version-check=off to skip the check)",
                             s);
        return -1;
    }
    if (major != PMIX_VERSION_MAJOR) {
        if (shell_rank == 0)
            shell_log_error ("built against openpmix %ld.%ld.%ld but running"
                             " %u.%u.%u: the major versions must match"
                             " (-o pmix.version-check=off to run anyway)",
                             (long)PMIX_VERSION_MAJOR,
                             (long)PMIX_VERSION_MINOR,
                             (long)PMIX_VERSION_RELEASE,
                             major,
                             minor,
                             release);
        return -1;
    }
    if (minor != PMIX_VERSION_MINOR || release != PMIX_VERSION_RELEASE) {
        if (shell_rank == 0)
            shell_warn ("built against openpmix %ld.%ld.%ld but running"
                        " %u.%u.%u (-o pmix.version-check=off to silence)",
                        (long)PMIX_VERSION_MAJOR,
                        (long)PMIX_VERSION_MINOR,
                        (long)PMIX_VERSION_RELEASE,
                        major,
                        minor,
                        release);
    }
    return 0;
}

/* Allow each local rank, with our uid/gid, to connect to the server.
 * SECURITY: By default openpmix uses its "native" authentication method
 * which we should verify does some something meaningful to prevent other
 * users from claiming to be this user on connect.
 */
static int register_clients (struct px *px)
{
    const struct idset *ids;
    pmix_proc_t proc;
    unsigned int rank;
    int rc;

    if (!(ids = taskmap_taskids (px->taskmap, px->shell_rank)))
        return -1;
    snprintf (proc.nspace, sizeof (proc.nspace), "%s", px->nspace);
    rank = idset_first (ids);
    while (rank != IDSET_INVALID_ID) {
        proc.rank = rank;
        if ((rc = PMIx_server_register_client (&proc,
                                               getuid (),
                                               getgid (),
                                               NULL,
                                               NULL,
                                               NULL)) != PMIX_OPERATION_SUCCEEDED) {
            shell_warn ("PMIx_server_register_client %s.%d: %s",
                        proc.nspace,
                        proc.rank,
                        PMIx_Error_string (rc));
            return -1;
        }
        rank = idset_next (ids, rank);
    }
    return 0;
}

static int px_init (flux_plugin_t *p,
                    const char *topic,
                    flux_plugin_arg_t *arg,
                    void *data)
{
    flux_shell_t *shell = flux_plugin_get_shell (p);
    const char *pmi_opt = NULL;
    struct px *px;
    int rc;
    pmix_info_t info[5];
    int ninfo = 0;
    struct infovec *iv;
    char **nodenames;
    int nnodes;
    char cwd[PATH_MAX + 1];

    if (flux_shell_getopt_unpack (shell, "pmi", "s", &pmi_opt) < 0) {
        shell_log_error ("pmi shell option must be a string");
        return -1;
    }
    if (!pmi_opt || !member_of_csv (pmi_opt, "pmix"))
        return 0; // plugin disabled

    shell_debug ("server is enabled");

    if (!(px = calloc (1, sizeof (*px)))
        || flux_plugin_aux_set (p, "px", px, (flux_free_f)px_destroy) < 0) {
        px_destroy (px);
        return -1;
    }
    px->shell = shell;

    /* -o pmix.topo=restrict|node|none selects what the server shares
     * with clients as the node topology (flux-shell-pmix(7)):
     *
     *   restrict  the shell's cached hwloc XML, cut down to the
     *             cores R allocates to this shell (default)
     *   node      the same, uncut
     *   none      nothing; clients discover the node themselves
     *
     * Like the shell's affinity builtin, this plugin builds its own
     * topology from the shell's cached XML and shapes it for its own
     * consumer.  The hwloc.* shell options belong to the hwloc builtin
     * and control the task environment; they have no bearing on what
     * the server shares.
     *
     */
    const char *topo_opt = "restrict";
    if (flux_shell_getopt_unpack (shell, "pmix", "{s?s}", "topo", &topo_opt) < 0) {
        shell_log_error ("pmix.topo must be a string");
        return -1;
    }
    if (!strcmp (topo_opt, "restrict") || !strcmp (topo_opt, "node")) {
        bool do_restrict = !strcmp (topo_opt, "restrict");
        if (!(px->topo = topo_create (shell, do_restrict))) {
            shell_log_error ("pmix.topo=%s: %s", topo_opt, strerror (errno));
            return -1;
        }
    }
    else if (strcmp (topo_opt, "none") != 0) {
        shell_log_error ("pmix.topo=%s: expected restrict, node, or none",
                         topo_opt);
        return -1;
    }

    /* -o pmix.nomap omits PMIX_ANL_MAP, as pmi-simple.nomap omits
     * PMI_process_mapping.  It is a flag: flux run -o pmix.nomap sets
     * it to 1, and a value other than an integer is rejected.
     */
    int nomap = 0;
    if (flux_shell_getopt_unpack (shell, "pmix", "{s?i}", "nomap", &nomap) < 0) {
        shell_log_error ("pmix.nomap must be an integer");
        return -1;
    }
    px->nomap = nomap != 0;
    /* openpmix 7.0 computes PMIX_ANL_MAP itself for a client that asks
     * and finds it missing, so the option cannot do what it says.  Fail
     * rather than let the job run with the map it asked to withhold.
     */
    if (px->nomap && runtime_major () >= 7) {
        shell_log_error ("pmix.nomap is not supported with openpmix 7.0"
                         " or later, which provides the process mapping"
                         " itself");
        return -1;
    }

    /* -o pmix.exchange.k=N sets the fanout of the fence exchange tree.
     * This is the same as pmi-simple.exchange.k for PMI-1.
     */
    int exchange_k = 0; // 0 selects the jobdict default
    if (flux_shell_getopt_unpack (shell,
                                  "pmix",
                                  "{s?{s?i}}",
                                  "exchange", "k", &exchange_k) < 0) {
        shell_log_error ("pmix.exchange.k must be an integer");
        return -1;
    }

    if (flux_shell_info_unpack (shell,
                                "{s:I s:i s:i}",
                                "jobid", &px->id,
                                "rank", &px->shell_rank,
                                "ntasks", &px->total_nprocs) < 0)
        return -1;
    shell_debug ("jobid = %ju", (uintmax_t)px->id);
    shell_debug ("shell_rank = %d", px->shell_rank);
    if (flux_job_id_encode (px->id, "f58", px->nspace, sizeof (px->nspace)) < 0)
        return -1;
    if (flux_shell_rank_info_unpack (shell,
                                     px->shell_rank,
                                     "{s:i}",
                                     "ntasks",
                                     &px->local_nprocs) < 0)
        return -1;
    shell_debug ("local_nprocs = %d", px->local_nprocs);
    shell_debug ("total_nprocs = %d", px->total_nprocs);
    if (!(px->job_tmpdir = flux_shell_getenv (shell, "FLUX_JOB_TMPDIR")))
        return -1;
    /* PMIX_NSDIR is the job's directory under PMIX_TMPDIR, which is
     * the job tmpdir here since a shell hosts one job and Flux has no
     * session.  It gets its own subdirectory rather than the tmpdir
     * itself: Open MPI takes the key as its job session directory and
     * unlinks what is in it at finalize, and the server's rendezvous
     * files live in the tmpdir.  The shell removes the tmpdir, and
     * this with it, at job exit (PMIX_TDIR_RMCLEAN).
     */
    if (asprintf (&px->nsdir, "%s/pmix", px->job_tmpdir) < 0)
        return -1;
    if (mkdir (px->nsdir, 0700) < 0 && errno != EEXIST) {
        shell_log_errno ("mkdir %s", px->nsdir);
        return -1;
    }

    if (!(px->taskmap = flux_shell_get_taskmap (shell))) {
        shell_log_error ("failed to get taskmap");
        return -1;
    }

    if (px->shell_rank == 0) {
        const char *s = PMIx_Get_version ();
        const char *cp = strchr (s, ',');
        int len = cp ? cp - s : strlen (s);
        shell_debug ("server outsourced to %.*s", len, s);
    }
    if (version_check (shell, px->shell_rank) < 0)
        return -1;
    if (!(px->it = interthread_create (shell))) {
        shell_log_error ("could not create interthread message channel ");
        return -1;
    }
    if (!(px->fence = fence_create (p, px->it, exchange_k))) {
        shell_log_error ("could not create fence handler");
        return -1;
    }
    server_callbacks.module.fence_nb = fence_server_cb;
    if (!(px->abort = abort_create (shell, px->it))) {
        shell_log_error ("could not create abort handler");
        return -1;
    }
    server_callbacks.module.abort = abort_server_cb;
    if (!(px->dmodex = dmodex_create (shell, px->it, px->nspace))) {
        shell_log_error ("could not create dmodex handler");
        return -1;
    }
    server_callbacks.module.direct_modex = dmodex_server_cb;
#ifdef HAVE_PMIX_GROUP
    if (!(px->group = group_create (p, px->it, exchange_k))) {
        shell_log_error ("could not create group handler");
        return -1;
    }
    server_callbacks.module.group = group_server_cb;
#endif
    if (!(px->query = query_create (shell, px->it))) {
        shell_log_error ("could not create query handler");
        return -1;
    }
    server_callbacks.module.query = query_server_cb;
    if (!(px->alloc = alloc_create (shell, px->it))) {
        shell_log_error ("could not create alloc handler");
        return -1;
    }
    server_callbacks.module.allocate = alloc_server_cb;
    if (!(px->log = log_create (shell, px->it))) {
        shell_log_error ("could not create log handler");
        return -1;
    }
    server_callbacks.module.log = log_server_cb;
    server_callbacks.module.notify_event = notify_event_server_cb;
    /* openpmix's own syslog plog module claims the syslog channels
     * before the log callback is reached, and writes them to the
     * node's syslog instead of the job.  In 3.x it then marks each
     * entry complete, so the callback never sees it and the message
     * is lost from the job's output; in 4.x and later the mark is
     * gone, so the entry arrives here as well and the message is
     * written twice, once to each place.  Neither is wanted: the
     * server belongs to the job, so its log is the job's record.
     * Exclude the module so the channels reach the callback and are
     * written only there.  This overrides any PMIX_MCA_plog in the
     * environment: the node's syslog is not the job's, so there is no
     * setting of it that is right here.
     */
    if (setenv ("PMIX_MCA_plog", "^syslog", 1) < 0) {
        shell_log_error ("setenv PMIX_MCA_plog: %s", strerror (errno));
        return -1;
    }
    /* Capture is off unless asked for, and a failure to set it up is
     * reported but does not stop the job: it is a diagnostic.
     */
    errno = 0;
    if (!(px->capture = capture_create (shell)) && errno != 0)
        shell_warn ("could not enable pmix capture: %s", strerror (errno));

    /* The pmix shell option can narrow what the server offers, for
     * clients that cannot cope with its defaults (flux-shell-pmix(7)):
     *
     *   -o pmix.store=LIST   gds modules offered (default: openpmix's)
     *   -o pmix.auth=LIST    psec modules offered (default: native)
     *   -o pmix.wire=LIST    encodings offered (default: openpmix's)
     *
     * store and auth pass through to PMIX_MCA_gds and PMIX_MCA_psec
     * before PMIx_server_init(), so they accept whatever this openpmix
     * accepts.  The PMIX_GDS_MODULE info key would not do for store:
     * it names the server's internal store, not what is offered.
     *
     * auth defaults to native rather than to what openpmix was built
     * with.  A client takes the offered list as a requirement and
     * fails to start if it lacks one, so offering munge beside native
     * breaks clients built without munge, and since the client picks
     * from the list, it protects nothing that native alone does not.
     *
     * wire passes through to PMIX_MCA_bfrops the same way, but that
     * alone is not enough.  A client selects its encoding from which
     * server URI variables it finds, not from any MCA setting, and
     * a server of 5.0.9 or earlier advertises every encoding it was
     * built with whether active or not; a client that picks an
     * inactive one cannot connect.  So px_task_init() also hides the variables
     * for the encodings not listed.  The names must be known here to
     * do that, so an unknown one fails the job at init rather than
     * leaving a task with no server to find.
     *
     *   -o pmix.legacy=on|off  take pre-7.0 clients (default: on)
     *
     * openpmix 7.0 takes clients of earlier releases only when built
     * with --enable-legacy-clients and then asked to at run time.
     * legacy passes through to PMIX_MCA_ptl_base_legacy_peers rather
     * than the PMIX_SERVER_LEGACY_PEERS info key: the key fails
     * PMIx_server_init() on a library built without that support,
     * which the plugin cannot detect, while the parameter asks only
     * for what the library was built with.  Before 7.0 the parameter
     * does not exist and is ignored.
     */
    const char *store = NULL;
    const char *auth = "native";
    const char *legacy = "on";
    if (flux_shell_getopt_unpack (shell,
                                  "pmix",
                                  "{s?s s?s s?s s?s}",
                                  "store", &store,
                                  "auth", &auth,
                                  "wire", &px->wire,
                                  "legacy", &legacy) < 0) {
        shell_log_error ("pmix.store, pmix.auth, pmix.wire, and pmix.legacy"
                         " must be strings");
        return -1;
    }
    if (strcmp (legacy, "on") != 0 && strcmp (legacy, "off") != 0) {
        shell_log_error ("pmix.legacy must be \"on\" or \"off\"");
        return -1;
    }
    if (setenv ("PMIX_MCA_ptl_base_legacy_peers",
                !strcmp (legacy, "on") ? "1" : "0",
                1) < 0) {
        shell_log_error ("setenv PMIX_MCA_ptl_base_legacy_peers: %s",
                         strerror (errno));
        return -1;
    }
    if (store && setenv ("PMIX_MCA_gds", store, 1) < 0) {
        shell_log_error ("setenv PMIX_MCA_gds: %s", strerror (errno));
        return -1;
    }
    if (setenv ("PMIX_MCA_psec", auth, 1) < 0) {
        shell_log_error ("setenv PMIX_MCA_psec: %s", strerror (errno));
        return -1;
    }
    if (px->wire) {
        if (wire_list_check (px->wire) < 0) {
            shell_log_error ("pmix.wire=%s: unknown encoding", px->wire);
            return -1;
        }
        if (setenv ("PMIX_MCA_bfrops", px->wire, 1) < 0) {
            shell_log_error ("setenv PMIX_MCA_bfrops: %s", strerror (errno));
            return -1;
        }
    }

    strlcpy (info[ninfo].key, PMIX_SERVER_TMPDIR, sizeof (info[ninfo].key));
    info[ninfo].value.type = PMIX_STRING;
    info[ninfo].value.data.string = (char *)px->job_tmpdir;
    info[ninfo].flags = 0;
    ninfo++;

    strlcpy (info[ninfo].key, PMIX_SERVER_RANK, sizeof (info[ninfo].key));
    info[ninfo].value.type = PMIX_PROC_RANK;
    info[ninfo].value.data.rank = px->shell_rank;
    info[ninfo].flags = 0;
    ninfo++;

    /* Ensure pmix sockets are restricted to localhost to restrict the
     * impact of issues with psec authentication, which is not under our
     * control.  openpmix would otherwise choose the interface based on
     * ptl MCA parameters, which may be set in the environment or in a
     * user owned configuration file.  This info key is applied after
     * those and overrides them.
     * N.B. openpmix fails init rather than letting this win if an
     * if_exclude setting is also in effect.
     * N.B. the subnet alone would not be safe.  openpmix resolves it by
     * walking the addressed interfaces, so in a container namespace
     * where loopback is down or unaddressed it matches nothing, and an
     * include list that resolves to nothing is dropped entirely - the
     * listener then falls back to any interface, including a routable
     * one.  The device name is matched by link instead of by address,
     * so it still rejects the routable interface in that case and init
     * fails rather than quietly opening up.  Hence both forms.
     */
    strlcpy (info[ninfo].key, PMIX_TCP_IF_INCLUDE, sizeof (info[ninfo].key));
    info[ninfo].value.type = PMIX_STRING;
    info[ninfo].value.data.string = "lo,127.0.0.0/8";
    info[ninfo].flags = 0;
    ninfo++;

    if (px->topo) {
        int n = topo_server_info (px->topo,
                                  &info[ninfo],
                                  sizeof (info) / sizeof (info[0]) - ninfo);
        if (n < 0) {
            shell_log_error ("error setting up topology sharing");
            return -1;
        }
        ninfo += n;
    }

    if ((rc = PMIx_server_init (&server_callbacks.module, info, ninfo)) != PMIX_SUCCESS) {
        shell_warn ("PMIx_server_init: %s", PMIx_Error_string (rc));
        return -1;
    }
    px->server_initialized = true;

    if (!(px->notify = notify_create (shell, px->it, px->nspace))) {
        shell_log_error ("could not create notify handler");
        return -1;
    }

    /* N.B. the shell is started in the job's working directory, so
     * getcwd() is the value spawned processes would have inherited
     * anyway.  Register it because the spec requires it, not to change
     * what any process sees.
     */
    if (!getcwd (cwd, sizeof (cwd))) {
        shell_log_error ("getcwd: %s", strerror (errno));
        return -1;
    }

    if (!(nodenames = nodenames_create (shell, &nnodes))) {
        shell_log_error ("error creating node list");
        return -1;
    }

    if (!(iv = infovec_create ())
        || infovec_set_str (iv, PMIX_JOBID, px->nspace) < 0
        || infovec_set_str (iv, PMIX_WDIR, cwd) < 0
        || set_app_argv (iv, PMIX_APP_ARGV, shell) < 0
        /* N.B. the node info arrays must precede the node-realm keys
         * passed as individual entries (PMIX_LOCAL_PEERS,
         * PMIX_LOCAL_SIZE).  openpmix files such a key under the node
         * its hostname resolves to, creating one if none exists;
         * registering the aliased node first is what lets that
         * resolution find it.
         */
        || set_node_infos (iv, PMIX_NODE_INFO_ARRAY, shell, px->nspace,
                           nodenames, px->taskmap, px->shell_rank) < 0
        || set_lpeers (iv, PMIX_LOCAL_PEERS, px->taskmap, px->shell_rank) < 0
        || infovec_set_u32 (iv, PMIX_NUM_NODES, nnodes) < 0
        || set_node_list (iv, PMIX_NODE_LIST, nodenames) < 0
        || set_node_map (iv, PMIX_NODE_MAP, shell) < 0
        || set_proc_map (iv, PMIX_PROC_MAP, px->taskmap) < 0
        || (!px->nomap && set_anl_map (iv, PMIX_ANL_MAP, px->taskmap) < 0)
        || infovec_set_bool (iv, PMIX_TDIR_RMCLEAN, true) < 0
        || infovec_set_u32 (iv, PMIX_JOB_NUM_APPS, 1) < 0
        || infovec_set_str (iv, PMIX_TMPDIR, px->job_tmpdir) < 0
        || infovec_set_str (iv, PMIX_NSDIR, px->nsdir) < 0
        || infovec_set_u32 (iv, PMIX_LOCAL_SIZE, px->local_nprocs) < 0
        /* A PMIx session is a scheduler allocation, which a server
         * hosting several jobs uses to tell them apart; the Standard
         * requires the id only then, and assigns no meaning to any
         * value.  A shell hosts one job, so there is no session.
         * UINT32_MAX is what openpmix means by that: its store treats
         * it as the default session and any other value, including 0,
         * as a real one.  openpmix 5.0 and later fill it in when none
         * is given; set it so earlier versions see the same.
         */
        || infovec_set_u32 (iv, PMIX_SESSION_ID, UINT32_MAX) < 0
        || infovec_set_u32 (iv, PMIX_UNIV_SIZE, px->total_nprocs) < 0
        || infovec_set_u32 (iv, PMIX_JOB_SIZE, px->total_nprocs) < 0
        || infovec_set_u32 (iv, PMIX_APPNUM, 0) < 0
        || set_proc_infos (iv, PMIX_PROC_INFO_ARRAY, px, nodenames) < 0) {
        shell_log_error ("error creating namespace");
        goto error;
    }

    if ((rc = PMIx_server_register_nspace (px->nspace,
                                           px->local_nprocs,
                                           infovec_info (iv),
                                           infovec_count (iv),
                                           NULL,
                                           NULL)) != PMIX_OPERATION_SUCCEEDED) {
        shell_warn ("PMIx_server_register_nspace: %s", PMIx_Error_string (rc));
        goto error;
    }
    infovec_destroy (iv);
    nodenames_destroy (nodenames);

    /* Register every local rank now, before any task runs.  openpmix
     * counts the local participants of a fence over explicit ranks
     * only once all local clients are registered.  A rank that
     * reaches such a fence first parks it, and the registration that
     * completes the count then hands the fence to the host, even when
     * every participant is local and the fence could complete in the
     * library.  MPICH fences over the ranks of its node at init, so
     * registering in task.init, just before each fork, let the first
     * task race the second's registration.
     */
    if (register_clients (px) < 0)
        goto error;
    return 0;
error:
    infovec_destroy (iv);
    nodenames_destroy (nodenames);
    return -1;
}

static int px_task_init (flux_plugin_t *p,
                         const char *topic,
                         flux_plugin_arg_t *args,
                         void *arg)
{
    flux_shell_t *shell;
    struct px *px;
    flux_shell_task_t *task;
    flux_cmd_t *cmd;
    pmix_proc_t proc;
    char **env = NULL;
    int rank;
    int rc;

    if (!(px = flux_plugin_aux_get (p, "px")))
        return 0; // plugin disabled
    if (!(shell = flux_plugin_get_shell (p))
        || !(task = flux_shell_current_task (shell))
        || !(cmd = flux_shell_task_cmd (task))
        || flux_shell_task_info_unpack (task, "{s:i}", "rank", &rank) < 0)
        return -1;

    proc.rank = rank;
    snprintf (proc.nspace, sizeof (proc.nspace), "%s", px->nspace);

    if (px->capture && capture_task_init (px->capture, task) < 0)
        shell_warn ("could not capture rank %d: %s", rank, strerror (errno));

    /* Fetch this task's PMIX_* environment and add to task's
     * subprocess command.
     */
    if ((rc = PMIx_server_setup_fork (&proc, &env)) != PMIX_SUCCESS) {
        shell_warn ("PMIx_server_setup_fork %s.%d: %s",
                    proc.nspace,
                    proc.rank,
                    PMIx_Error_string (rc));
        return -1;
    }
    if (env) {
        int i;
        for (i = 0; env[i] != NULL; i++) {
            char *name = env[i];
            char *value = strchr (name, '=');
            if (!value) { // no '=' separator - nothing to set
                shell_warn ("ignoring malformed environment entry %s", name);
                continue;
            }
            *value++ = '\0';
            if (flux_cmd_setenvf (cmd, 1, name, "%s", value) < 0) {
                shell_warn ("flux_cmd_setenvf %s failed", name);
                return -1;
            }
        }
        free (env);
    }

    /* pmix.wire: leave the task only the URI variables for the listed
     * encodings, so it selects among those (see px_init).
     */
    if (px->wire && wire_list_apply (px->wire, cmd) < 0) {
        shell_warn ("pmix.wire=%s: server offered none of these", px->wire);
        return -1;
    }

    return 0;
}

static int px_exit (flux_plugin_t *p,
                    const char *topic,
                    flux_plugin_arg_t *args,
                    void *arg)
{
    struct px *px;

    if (!(px = flux_plugin_aux_get (p, "px")))
        return 0; // plugin disabled
    log_summary (px->log);
    return 0;
}

/* A local task exited.  Answer requests from other shells for its
 * data.  If the task did not commit, they could wait until the job ends.
 */
static int px_task_exit (flux_plugin_t *p,
                         const char *topic,
                         flux_plugin_arg_t *args,
                         void *arg)
{
    flux_shell_t *shell;
    flux_shell_task_t *task;
    struct px *px;
    int rank;

    if (!(px = flux_plugin_aux_get (p, "px")))
        return 0; // plugin disabled
    if (!(shell = flux_plugin_get_shell (p))
        || !(task = flux_shell_current_task (shell))
        || flux_shell_task_info_unpack (task, "{s:i}", "rank", &rank) < 0)
        return -1;
    dmodex_task_exit (px->dmodex, rank);
    return 0;
}

int flux_plugin_init (flux_plugin_t *p)
{
    if (flux_plugin_set_name (p, FLUX_SHELL_PLUGIN_NAME) < 0
        || flux_plugin_add_handler (p, "shell.init", px_init, NULL) < 0
        || flux_plugin_add_handler (p, "task.init",  px_task_init, NULL) < 0
        || flux_plugin_add_handler (p, "task.exit",  px_task_exit, NULL) < 0
        || flux_plugin_add_handler (p, "shell.exit",  px_exit, NULL) < 0) {
        return -1;
    }

    return 0;
}

// vi:ts=4 sw=4 expandtab
