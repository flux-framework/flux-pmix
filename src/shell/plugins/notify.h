/************************************************************\
 * Copyright 2021 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

#ifndef _PX_NOTIFY_H
#define _PX_NOTIFY_H

#include <pmix.h>
#include <pmix_server.h>
#include "interthread.h"

/* N.B. notify_create() must be called after PMIx_server_init()
 * and notify_destroy() must be called before PMIx_server_finalize().
 * Register the pmix-notify service, which receives the events that
 * other shells relay to the local clients in nspace.
 */
struct notify *notify_create (flux_shell_t *shell,
                              struct interthread *it,
                              const char *nspace);
void notify_destroy (struct notify *notify);

/* Server notify_event callback registered with PMIx_server_init().
 * It relays an event to the other shells in its range.  It does
 * nothing until notify_create() is called.
 */
pmix_status_t notify_event_server_cb (pmix_status_t code,
                                      const pmix_proc_t *source,
                                      pmix_data_range_t range,
                                      pmix_info_t info[],
                                      size_t ninfo,
                                      pmix_op_cbfunc_t cbfunc,
                                      void *cbdata);

#endif // _PX_NOTIFY_H

// vi:ts=4 sw=4 expandtab
