/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* mpi_sessions.c - exercise MPI-4 Sessions over PMIx.
 *
 * Usage: mpi_sessions [--probe | TEST]
 *
 * Each TEST initializes an MPI Session, builds communicators from
 * process sets, and checks each communicator with traffic: a ring of
 * point-to-point messages and an allreduce.  A wrong endpoint or a
 * wrong context ID fails the test or hangs it.
 *
 * TEST is one of:
 *   basic         WORLD, then even ranks, then odd ranks in reverse.
 *                 This is the default.
 *   subset-first  A subset before any communicator over WORLD.  No
 *                 earlier exchange gave the members each other's
 *                 endpoints.
 *   overlap       Groups that overlap, built in a different order on
 *                 different ranks.
 *   reuse         One stringtag, created and freed many times.
 *   intercomm     MPI_Intercomm_create_from_groups() over even and
 *                 odd ranks.
 *   split         MPI_Comm_split() and MPI_Comm_dup() of a session
 *                 communicator.
 *
 * Open MPI >= 5.0 builds a communicator with a PMIx group construct.
 * MPICH >= 5.0 with the ch4 device uses a PMIx fence over the node
 * roots of the group.  See t1003-mpi-sessions.t.
 *
 * Run with '--probe' to test only whether MPI-4 Sessions were compiled in
 * (returns 0) or not (returns 77 to skip); no MPI runtime is required.
 */

#if HAVE_CONFIG_H
#include "config.h"
#endif
#include <mpi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

/* Open MPI 5.0 implements Sessions but reports MPI_VERSION 3.
 * Thus, also test for MPI_SESSION_NULL.
 */
#if (!defined(MPI_VERSION) || MPI_VERSION < 4) && !defined(MPI_SESSION_NULL)

int main (int argc, char *argv[])
{
    fprintf (stderr, "MPI-4 Sessions not supported by this MPI\n");
    return 77; // skip
}

#else

static int world_rank = -1;

/* The session uses MPI_ERRORS_RETURN, so every call must be checked or a
 * failure is silently swallowed.  Print the message, then the MPI error
 * string for 'rc' (which with MPICH includes an error stack), and exit.
 * The output is assembled in one buffer and written with one call so
 * that it is not interleaved with other ranks' output on unbuffered
 * stderr.
 */
static void die (int rc, const char *fmt, ...)
{
    char msg[256];
    char errstr[MPI_MAX_ERROR_STRING] = "";
    char buf[sizeof (msg) + sizeof (errstr) + 8];
    int len;
    va_list ap;

    va_start (ap, fmt);
    (void)vsnprintf (msg, sizeof (msg), fmt, ap);
    va_end (ap);
    if (rc != MPI_SUCCESS && MPI_Error_string (rc, errstr, &len) != MPI_SUCCESS)
        errstr[0] = '\0';
    snprintf (buf,
              sizeof (buf),
              "%d: %s%s%s\n",
              world_rank,
              msg,
              errstr[0] ? ": " : "",
              errstr);
    fputs (buf, stderr);
    exit (1);
}

#define CHECK(call, ...) do { \
    int rc_ = (call); \
    if (rc_ != MPI_SUCCESS) \
        die (rc_, __VA_ARGS__); \
} while (0)

/* Pass a token around a ring, and check an allreduce.  The token
 * carries a value that each rank checks, so a message delivered on the
 * wrong communicator is detected.
 */
static void check_comm (MPI_Comm comm, const char *name)
{
    int rank, size;
    int one = 1;
    int total = 0;

    CHECK (MPI_Comm_rank (comm, &rank), "MPI_Comm_rank %s", name);
    CHECK (MPI_Comm_size (comm, &size), "MPI_Comm_size %s", name);
    if (size > 1) {
        int next = (rank + 1) % size;
        int prev = (rank + size - 1) % size;
        int token = -1;
        int expect = 1000 + prev;
        int send = 1000 + rank;

        CHECK (MPI_Sendrecv (&send, 1, MPI_INT, next, 42,
                             &token, 1, MPI_INT, prev, 42,
                             comm, MPI_STATUS_IGNORE),
               "MPI_Sendrecv %s", name);
        if (token != expect)
            die (MPI_SUCCESS, "%s: ring token %d != %d", name, token, expect);
    }
    CHECK (MPI_Allreduce (&one, &total, 1, MPI_INT, MPI_SUM, comm),
           "MPI_Allreduce %s", name);
    if (total != size)
        die (MPI_SUCCESS, "%s: allreduce total %d != size %d", name, total, size);
}

/* Build a communicator from the world ranks in 'ranks'.  Return
 * MPI_COMM_NULL if this rank is not a member.
 */
static MPI_Comm comm_from_ranks (MPI_Group world_group,
                                 int n,
                                 const int *ranks,
                                 const char *name)
{
    MPI_Group sub;
    MPI_Comm comm = MPI_COMM_NULL;
    char stringtag[64];
    int subrank;

    snprintf (stringtag, sizeof (stringtag), "flux.sessions.%s", name);
    CHECK (MPI_Group_incl (world_group, n, ranks, &sub),
           "MPI_Group_incl %s", name);
    CHECK (MPI_Group_rank (sub, &subrank), "MPI_Group_rank %s", name);
    if (subrank != MPI_UNDEFINED) {
        CHECK (MPI_Comm_create_from_group (sub,
                                           stringtag,
                                           MPI_INFO_NULL,
                                           MPI_ERRORS_RETURN,
                                           &comm),
               "MPI_Comm_create_from_group %s", name);
    }
    CHECK (MPI_Group_free (&sub), "MPI_Group_free %s", name);
    return comm;
}

static MPI_Comm comm_world (MPI_Group world_group)
{
    MPI_Comm comm;
    CHECK (MPI_Comm_create_from_group (world_group,
                                       "flux.sessions.world",
                                       MPI_INFO_NULL,
                                       MPI_ERRORS_RETURN,
                                       &comm),
           "MPI_Comm_create_from_group world");
    return comm;
}

static void comm_free (MPI_Comm *comm, const char *name)
{
    if (*comm != MPI_COMM_NULL)
        CHECK (MPI_Comm_free (comm), "MPI_Comm_free %s", name);
}

/* Fill ranks with the even ranks in [0, size).  Return the count.
 */
static int even_ranks (int size, int *ranks)
{
    int n = 0;
    for (int r = 0; r < size; r += 2)
        ranks[n++] = r;
    return n;
}

/* Fill ranks with the odd ranks in [0, size), highest first.
 * MPICH lists the node roots in communicator rank order, so a
 * descending group gives a descending list (flux-core issue #7888).
 */
static int odd_ranks_reversed (int size, int *ranks)
{
    int n = 0;
    for (int r = (size - 1) % 2 ? size - 1 : size - 2; r >= 1; r -= 2)
        ranks[n++] = r;
    return n;
}

/* Build a communicator from 'n' world ranks, check it, and free it.
 */
static void subset_test (MPI_Group world_group,
                         int n,
                         const int *ranks,
                         const char *name)
{
    MPI_Comm comm = comm_from_ranks (world_group, n, ranks, name);
    if (comm != MPI_COMM_NULL) {
        check_comm (comm, name);
        comm_free (&comm, name);
    }
}

static void test_basic (MPI_Group world_group, int size)
{
    int *ranks;
    int n;
    MPI_Comm world = comm_world (world_group);

    check_comm (world, "world");
    if (size >= 2) {
        if (!(ranks = malloc (size * sizeof (int))))
            die (MPI_SUCCESS, "out of memory");
        n = even_ranks (size, ranks);
        subset_test (world_group, n, ranks, "even");
        n = odd_ranks_reversed (size, ranks);
        subset_test (world_group, n, ranks, "odd-reversed");
        free (ranks);
    }
    comm_free (&world, "world");
}

/* The first communicator is over the last half of the ranks.  With
 * block placement, those are on the last shells.
 */
static void test_subset_first (MPI_Group world_group, int size)
{
    int *ranks;
    int n = 0;

    if (!(ranks = malloc (size * sizeof (int))))
        die (MPI_SUCCESS, "out of memory");
    for (int r = size / 2; r < size; r++)
        ranks[n++] = r;
    subset_test (world_group, n, ranks, "upper");
    n = even_ranks (size, ranks);
    subset_test (world_group, n, ranks, "even");
    free (ranks);
}

/* Three groups that overlap: the lower ranks, the upper ranks, and all.
 * Odd ranks build them in the reverse order of even ranks.  Thus, the
 * operations on the groups are in progress at the same time.  All
 * three communicators exist at once.
 */
static void test_overlap (MPI_Group world_group, int size)
{
    int lo[size], hi[size], all[size];
    int nlo = 0, nhi = 0, nall = 0;
    MPI_Comm comms[3];
    const char *names[3] = { "lower", "upper", "all" };

    if (size < 3)
        die (MPI_SUCCESS, "overlap needs at least 3 ranks");
    for (int r = 0; r < size; r++) {
        if (r <= size / 2)
            lo[nlo++] = r;
        if (r >= size / 2)
            hi[nhi++] = r;
        all[nall++] = r;
    }
    /* A rank can block in a group operation until all members enter
     * it.  The group order must not form a cycle among the ranks.  Each
     * rank builds 'all' last, and the lower and upper groups share only
     * the middle rank.  The middle rank is even or odd, so it waits on
     * one order only.
     */
    if (world_rank % 2 == 0) {
        comms[0] = comm_from_ranks (world_group, nlo, lo, names[0]);
        comms[1] = comm_from_ranks (world_group, nhi, hi, names[1]);
    }
    else {
        comms[1] = comm_from_ranks (world_group, nhi, hi, names[1]);
        comms[0] = comm_from_ranks (world_group, nlo, lo, names[0]);
    }
    comms[2] = comm_from_ranks (world_group, nall, all, names[2]);
    for (int i = 0; i < 3; i++) {
        if (comms[i] != MPI_COMM_NULL)
            check_comm (comms[i], names[i]);
    }
    for (int i = 0; i < 3; i++)
        comm_free (&comms[i], names[i]);
}

#define REUSE_COUNT 20

static void test_reuse (MPI_Group world_group, int size)
{
    int ranks[size];
    int n = even_ranks (size, ranks);

    for (int i = 0; i < REUSE_COUNT; i++)
        subset_test (world_group, n, ranks, "reuse");
}

static void test_intercomm (MPI_Group world_group, int size)
{
    int evens[size], odds[size];
    int neven = 0, nodd = 0;
    MPI_Group even_group, odd_group;
    MPI_Group local, remote;
    MPI_Comm inter;
    int remote_size;
    int local_rank;
    int expect;
    int value;
    int got = -1;

    if (size < 2)
        die (MPI_SUCCESS, "intercomm needs at least 2 ranks");
    for (int r = 0; r < size; r++) {
        if (r % 2 == 0)
            evens[neven++] = r;
        else
            odds[nodd++] = r;
    }
    CHECK (MPI_Group_incl (world_group, neven, evens, &even_group),
           "MPI_Group_incl even");
    CHECK (MPI_Group_incl (world_group, nodd, odds, &odd_group),
           "MPI_Group_incl odd");
    local = world_rank % 2 == 0 ? even_group : odd_group;
    remote = world_rank % 2 == 0 ? odd_group : even_group;
    CHECK (MPI_Intercomm_create_from_groups (local,
                                             0,
                                             remote,
                                             0,
                                             "flux.sessions.inter",
                                             MPI_INFO_NULL,
                                             MPI_ERRORS_RETURN,
                                             &inter),
           "MPI_Intercomm_create_from_groups");
    CHECK (MPI_Comm_remote_size (inter, &remote_size), "MPI_Comm_remote_size");
    if (remote_size != (world_rank % 2 == 0 ? nodd : neven))
        die (MPI_SUCCESS, "intercomm remote size %d is wrong", remote_size);
    CHECK (MPI_Comm_rank (inter, &local_rank), "MPI_Comm_rank inter");
    /* Rank 0 of each side sends its world rank to rank 0 of the other.
     */
    if (local_rank == 0) {
        value = world_rank;
        expect = world_rank % 2 == 0 ? odds[0] : evens[0];
        CHECK (MPI_Sendrecv (&value, 1, MPI_INT, 0, 43,
                             &got, 1, MPI_INT, 0, 43,
                             inter, MPI_STATUS_IGNORE),
               "MPI_Sendrecv inter");
        if (got != expect)
            die (MPI_SUCCESS, "intercomm got %d != %d", got, expect);
    }
    CHECK (MPI_Comm_free (&inter), "MPI_Comm_free inter");
    CHECK (MPI_Group_free (&even_group), "MPI_Group_free even");
    CHECK (MPI_Group_free (&odd_group), "MPI_Group_free odd");
}

static void test_split (MPI_Group world_group, int size)
{
    MPI_Comm world = comm_world (world_group);
    MPI_Comm split, dup;

    CHECK (MPI_Comm_split (world, world_rank % 2, -world_rank, &split),
           "MPI_Comm_split");
    check_comm (split, "split");
    CHECK (MPI_Comm_dup (split, &dup), "MPI_Comm_dup");
    check_comm (dup, "dup");
    comm_free (&dup, "dup");
    comm_free (&split, "split");
    comm_free (&world, "world");
}

struct test {
    const char *name;
    void (*fn)(MPI_Group world_group, int size);
};

static const struct test tests[] = {
    { "basic", test_basic },
    { "subset-first", test_subset_first },
    { "overlap", test_overlap },
    { "reuse", test_reuse },
    { "intercomm", test_intercomm },
    { "split", test_split },
    { NULL, NULL },
};

int main (int argc, char *argv[])
{
    MPI_Session sh;
    MPI_Group world_group;
    const char *name = "basic";
    const struct test *t;
    int size;

    if (argc > 1 && strcmp (argv[1], "--probe") == 0)
        return 0; // MPI-4 Sessions compiled in
    if (argc > 1)
        name = argv[1];
    for (t = tests; t->name != NULL; t++) {
        if (!strcmp (t->name, name))
            break;
    }
    if (!t->name) {
        fprintf (stderr, "unknown test: %s\n", name);
        return 1;
    }

    CHECK (MPI_Session_init (MPI_INFO_NULL, MPI_ERRORS_RETURN, &sh),
           "MPI_Session_init");
    CHECK (MPI_Group_from_session_pset (sh, "mpi://WORLD", &world_group),
           "MPI_Group_from_session_pset mpi://WORLD");
    CHECK (MPI_Group_rank (world_group, &world_rank), "MPI_Group_rank world");
    CHECK (MPI_Group_size (world_group, &size), "MPI_Group_size world");

    t->fn (world_group, size);

    if (world_rank == 0)
        printf ("MPI Sessions test %s OK: size=%d\n", t->name, size);
    CHECK (MPI_Group_free (&world_group), "MPI_Group_free world");
    CHECK (MPI_Session_finalize (&sh), "MPI_Session_finalize");
    return 0;
}

#endif

// vi: ts=4 sw=4 expandtab
