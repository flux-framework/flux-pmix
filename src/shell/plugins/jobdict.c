/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* jobdict.c - helpers for the jobdict shell plugin
 *
 * The jobdict shell plugin in flux-core provides dictionaries and
 * exchanges among shells.  This plugin uses them through the plugin
 * stack.  See flux-shell-plugins(7).
 */

#if HAVE_CONFIG_H
#include "config.h"
#endif
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdint.h>
#include <inttypes.h>
#include <errno.h>
#include <flux/core.h>
#include <flux/shell.h>

#include "jobdict.h"

/* The sequence number of the next exchange over a set.
 */
struct jobdict_seq {
    char *set;
    int seq;
    struct jobdict_seq *next;
};

struct jobdict_tags {
    struct jobdict_seq *seqs;   // one per set seen
};

int jobdict_call (flux_shell_t *shell,
                  const char *topic,
                  flux_plugin_arg_t **argsp,
                  const char *fmt,
                  ...)
{
    flux_plugin_arg_t *args;
    const char *errmsg = NULL;
    va_list ap;
    int rc;

    if (!(args = flux_plugin_arg_create ())) {
        shell_warn ("%s: error creating args", topic);
        return -1;
    }
    va_start (ap, fmt);
    rc = flux_plugin_arg_vpack (args, FLUX_PLUGIN_ARG_IN, fmt, ap);
    va_end (ap);
    if (rc < 0) {
        shell_warn ("%s: error packing args", topic);
        goto error;
    }
    if (flux_shell_plugstack_call (shell, topic, args) < 0) {
        (void)flux_plugin_arg_unpack (args,
                                      FLUX_PLUGIN_ARG_OUT,
                                      "{s:s}",
                                      "errmsg", &errmsg);
        shell_warn ("%s: %s", topic, errmsg ? errmsg : "failed");
        goto error;
    }
    if (argsp)
        *argsp = args;
    else
        flux_plugin_arg_destroy (args);
    return 0;
error:
    flux_plugin_arg_destroy (args);
    return -1;
}

int jobdict_create (flux_shell_t *shell, const char *name, int k)
{
    flux_plugin_arg_t *args;
    const char *out = NULL;

    if (jobdict_call (shell,
                      "jobdict.create",
                      &args,
                      "{s:s s:i}",
                      "name", name,
                      "k", k) < 0)
        return -1;
    /* flux_shell_plugstack_call() succeeds when no plugin handles the
     * topic.  The jobdict plugin sets name in the OUT args to show that
     * it handled jobdict.create.  If name is not set, the flux-shell has
     * no jobdict plugin.  flux-core 0.91.0 added it.
     */
    (void)flux_plugin_arg_unpack (args,
                                  FLUX_PLUGIN_ARG_OUT,
                                  "{s:s}",
                                  "name", &out);
    flux_plugin_arg_destroy (args);
    if (!out) {
        shell_log_error ("jobdict plugin not found (need flux-core >= 0.91.0)");
        errno = ENOSYS;
        return -1;
    }
    return 0;
}

/* Return the next sequence number for exchanges over set.
 * Return -1 on failure.
 */
static int seq_next (struct jobdict_tags *tags, const char *set)
{
    struct jobdict_seq *js;

    for (js = tags->seqs; js != NULL; js = js->next) {
        if (!strcmp (js->set, set))
            return js->seq++;
    }
    if (!(js = calloc (1, sizeof (*js))) || !(js->set = strdup (set))) {
        free (js);
        return -1;
    }
    js->next = tags->seqs;
    tags->seqs = js;
    return js->seq++;
}

/* The maximum length of a set in a tag.  If a set is longer, for
 * example the node roots of a large communicator, the tag has a hash
 * of the set.
 */
#define TAG_SET_MAX 64

/* 64-bit FNV-1a.
 */
static uint64_t hash_str (const char *s)
{
    uint64_t h = 0xcbf29ce484222325ULL;

    while (*s) {
        h ^= (unsigned char)*s++;
        h *= 0x100000001b3ULL;
    }
    return h;
}

/* Two exchanges that are in progress at the same time have the same
 * tag only if their sets have the same hash and their sequence numbers
 * are equal.
 */
char *jobdict_tags_next (struct jobdict_tags *tags, const char *set)
{
    char *tag;
    int seq;
    int rc;

    if ((seq = seq_next (tags, set)) < 0)
        return NULL;
    if (strlen (set) <= TAG_SET_MAX)
        rc = asprintf (&tag, "%s:%d", set, seq);
    else
        rc = asprintf (&tag, "#%016" PRIx64 ":%d", hash_str (set), seq);
    if (rc < 0)
        return NULL;
    return tag;
}

void jobdict_tags_destroy (struct jobdict_tags *tags)
{
    if (tags) {
        int saved_errno = errno;
        while (tags->seqs) {
            struct jobdict_seq *js = tags->seqs;
            tags->seqs = js->next;
            free (js->set);
            free (js);
        }
        free (tags);
        errno = saved_errno;
    }
}

struct jobdict_tags *jobdict_tags_create (void)
{
    return calloc (1, sizeof (struct jobdict_tags));
}

// vi:ts=4 sw=4 expandtab
