/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

#ifndef _PX_JOBDICT_H
#define _PX_JOBDICT_H

#include <flux/shell.h>

/* Call a jobdict topic through the plugin stack.
 * On success, return 0.  If argsp is set, the caller gets the args and
 * must destroy them.  On failure, log the errmsg from jobdict and
 * return -1.
 */
int jobdict_call (flux_shell_t *shell,
                  const char *topic,
                  flux_plugin_arg_t **argsp,
                  const char *fmt,
                  ...);

/* Create a jobdict with exchange tree fanout k.  A k of 0 selects the
 * jobdict default.  Fail if the shell has no jobdict plugin.
 */
int jobdict_create (flux_shell_t *shell, const char *name, int k);

/* Exchange tags.  A tag names a set and a sequence number for that
 * set.  If the set is long, the tag has a hash of the set.
 */
struct jobdict_tags *jobdict_tags_create (void);
void jobdict_tags_destroy (struct jobdict_tags *tags);

/* Return a new tag for the next exchange over set.  The caller must
 * free it.  Return NULL on failure.
 */
char *jobdict_tags_next (struct jobdict_tags *tags, const char *set);

#endif // _PX_JOBDICT_H

// vi:ts=4 sw=4 expandtab
