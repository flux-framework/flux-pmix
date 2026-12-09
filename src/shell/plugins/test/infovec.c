/************************************************************\
 * Copyright 2021 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

#if HAVE_CONFIG_H
#include "config.h"
#endif
#include <errno.h>

#include "src/common/libtap/tap.h"

#include "infovec.h"

void expansion (int count)
{
    struct infovec *iv;
    int errors;

    if (!(iv = infovec_create ()))
        BAIL_OUT ("could not create infovec");

    errors = 0;
    for (int i = 0; i < count; i++) {
        if (infovec_set_u32 (iv, "foo", i) < 0)
            errors++;
    }

    ok (errors == 0,
        "able to run infovec_set_u32 %dx with no errors", count);
    ok (infovec_count (iv) == count,
        "infovec_count returns expected size");

    errors = 0;
    for (int i = 0; i < count; i++) {
        pmix_info_t *info = infovec_info (iv);
        if (strcmp (info[i].key, "foo") != 0)
            errors++;
        if (info[i].value.type != PMIX_UINT32)
            errors++;
        if (info[i].value.data.uint32 != i)
            errors++;
    }
    ok (errors == 0,
        "infovec_info returns array with correct contents");

    infovec_destroy (iv);
}

void basic (void)
{
    struct infovec *iv;
    pmix_info_t *info;

    lives_ok ({ infovec_destroy (NULL); },
        "infovec_destroy iv=NULL doesn't crash");

    iv = infovec_create ();
    ok (iv != NULL,
        "infovec_create works");
    ok (infovec_count (iv) == 0,
        "infovec_count returns 0");
    lives_ok ({ infovec_destroy (iv); },
        "infovec_destroy doesn't crash on empty array");

    if (!(iv = infovec_create ()))
        BAIL_OUT ("infovec_create failed");

    /* u32 */
    ok (infovec_set_u32 (iv, "foo", 42) == 0,
        "infovec_set_u32 foo=42 works");
    ok (infovec_count (iv) == 1,
        "infovec_count returns 1");
    info = infovec_info (iv);
    ok (info != NULL,
        "infovec_info returns non-NULL");
    ok (strcmp (info[0].key, "foo") == 0,
        "key is set correctly");
    ok (info[0].value.type == PMIX_UINT32,
        "value type is set correctly");
    ok (info[0].value.data.uint32 == 42,
        "value data is set correctly");

    /* bool */
    ok (infovec_set_bool (iv, "bar", true) == 0,
        "infovec_set_bool bar=true works");
    ok (infovec_count (iv) == 2,
        "infovec_count returns 2");
    info = infovec_info (iv);
    ok (strcmp (info[1].key, "bar") == 0,
        "key is set correctly");
    ok (info[1].value.type == PMIX_BOOL,
        "value type is set correctly");
    ok (info[1].value.data.flag == true,
        "value data is set correctly");

    /* str */
    ok (infovec_set_str (iv, "baz", "oof") == 0,
        "infovec_set_str baz=oof works");
    ok (infovec_count (iv) == 3,
        "infovec_count returns 3");
    info = infovec_info (iv);
    ok (strcmp (info[2].key, "baz") == 0,
        "key is set correctly");
    ok (info[2].value.type == PMIX_STRING,
        "value type is set correctly");
    ok (info[2].value.data.string != NULL
        && strcmp (info[2].value.data.string, "oof") == 0,
        "value data is set correctly");

    /* rank */
    ok (infovec_set_rank (iv, "erg", PMIX_RANK_WILDCARD) == 0,
        "infovec_set_rank erg=PMIX_RANK_WILDCARD works");
    ok (infovec_count (iv) == 4,
        "infovec_count returns 4");
    info = infovec_info (iv);
    ok (strcmp (info[3].key, "erg") == 0,
        "key is set correctly");
    ok (info[3].value.type == PMIX_PROC_RANK,
        "value type is set correctly");
    ok (info[3].value.data.rank == PMIX_RANK_WILDCARD,
        "value data is set correctly");

    /* byte object */
    char * bo_bytes = strdup("blob");
    size_t bo_size = strlen(bo_bytes) + 1;
    ok (infovec_set_byte_object_new (iv, "blo", bo_bytes, bo_size) == 0,
        "infovec_set_byte_object_new blo=blog works");
    ok (infovec_count (iv) == 5,
        "infovec_count returns 5");
    info = infovec_info (iv);
    ok (strcmp (info[4].key, "blo") == 0,
        "key is set correctly");
    ok (info[4].value.type == PMIX_BYTE_OBJECT,
        "value type is set correctly");
    ok (info[4].value.data.bo.size == bo_size,
        "size is set correctly");
    ok (info[4].value.data.bo.bytes != NULL
        && memcmp (info[4].value.data.bo.bytes, bo_bytes, bo_size) == 0,
        "bytes are set correctly");

    /* proc array */
    struct idset *ids = idset_decode ("0,2-3");
    if (!ids)
        BAIL_OUT ("idset_decode failed");
    ok (infovec_set_procs (iv, "pa", "ns", ids) == 0,
        "infovec_set_procs pa=ns.{0,2,3} works");
    ok (infovec_count (iv) == 6,
        "infovec_count returns 6");
    info = infovec_info (iv);
    ok (strcmp (info[5].key, "pa") == 0,
        "key is set correctly");
    ok (info[5].value.type == PMIX_DATA_ARRAY
        && info[5].value.data.darray != NULL
        && info[5].value.data.darray->type == PMIX_PROC,
        "value is a PMIX_PROC array");
    ok (info[5].value.data.darray->size == 3,
        "array size is 3");
    pmix_proc_t *procs = info[5].value.data.darray->array;
    ok (procs != NULL
        && strcmp (procs[0].nspace, "ns") == 0 && procs[0].rank == 0
        && strcmp (procs[1].nspace, "ns") == 0 && procs[1].rank == 2
        && strcmp (procs[2].nspace, "ns") == 0 && procs[2].rank == 3,
        "procs are set correctly");
    idset_destroy (ids);

    /* size */
    ok (infovec_set_size (iv, "sz", 1UL << 33) == 0,
        "infovec_set_size sz=2^33 works");
    ok (infovec_count (iv) == 7,
        "infovec_count returns 7");
    info = infovec_info (iv);
    ok (strcmp (info[6].key, "sz") == 0
        && info[6].value.type == PMIX_SIZE
        && info[6].value.data.size == 1UL << 33,
        "key, type, and value are set correctly");

    /* proc array copy */
    pmix_proc_t src[2];
    memset (src, 0, sizeof (src));
    strcpy (src[0].nspace, "a");
    src[0].rank = 7;
    strcpy (src[1].nspace, "b");
    src[1].rank = PMIX_RANK_WILDCARD;
    ok (infovec_set_proc_array (iv, "pc", src, 2) == 0,
        "infovec_set_proc_array pc={a.7,b.*} works");
    info = infovec_info (iv);
    ok (strcmp (info[7].key, "pc") == 0
        && info[7].value.type == PMIX_DATA_ARRAY
        && info[7].value.data.darray->type == PMIX_PROC
        && info[7].value.data.darray->size == 2,
        "value is a PMIX_PROC array of size 2");
    procs = info[7].value.data.darray->array;
    ok (procs != src
        && strcmp (procs[0].nspace, "a") == 0 && procs[0].rank == 7
        && strcmp (procs[1].nspace, "b") == 0
        && procs[1].rank == PMIX_RANK_WILDCARD,
        "procs are a copy");

    infovec_destroy (iv);
}

void empty_procs (void)
{
    struct infovec *iv;
    struct idset *ids;
    pmix_info_t *info;

    if (!(iv = infovec_create ()) || !(ids = idset_create (0, 0)))
        BAIL_OUT ("setup failed");
    ok (infovec_set_procs (iv, "pa", "ns", ids) == 0,
        "infovec_set_procs with an empty idset works");
    info = infovec_info (iv);
    ok (info[0].value.data.darray->size == 0,
        "array size is 0");
    idset_destroy (ids);
    infovec_destroy (iv);
}

void nested (void)
{
    struct infovec *iv1 = NULL;
    struct infovec *iv2 = NULL;
    struct infovec *iv3 = NULL;

    if (!(iv1 = infovec_create ())
        || !(iv2 = infovec_create ())
        || !(iv3 = infovec_create ()))
        BAIL_OUT ("infovec_create failed");

    if (infovec_set_str (iv3, "foo", "bar") < 0
        || infovec_set_str (iv3, "foo2", "bar2") < 0)
        BAIL_OUT ("infovec_set_str failed");

    ok (infovec_set_infovec_new (iv2, "iv3", iv3) == 0
        && infovec_set_infovec_new (iv1, "iv2", iv2) == 0,
        "infovec_set_infovec_new works");

    infovec_destroy (iv1);
}

void arrays (void)
{
    struct infovec *iv;
    pmix_proc_info_t *table;
    pmix_info_t *info;

    if (!(iv = infovec_create ()))
        BAIL_OUT ("infovec_create failed");

    if (!(table = calloc (1, sizeof (*table)))
        || !(table[0].hostname = strdup ("host"))
        || !(table[0].executable_name = strdup ("exe")))
        BAIL_OUT ("out of memory");
    ok (infovec_set_proc_table_new (iv, "table", table, 1) == 0,
        "infovec_set_proc_table_new works");

    info = infovec_info (iv);
    ok (info[0].value.type == PMIX_DATA_ARRAY
        && info[0].value.data.darray->type == PMIX_PROC_INFO
        && info[0].value.data.darray->size == 1,
        "table has expected type and size");

    errno = 0;
    ok (infovec_set_proc_table_new (iv, "foo", NULL, 1) < 0 && errno == EINVAL,
        "infovec_set_proc_table_new table=NULL fails with EINVAL");

    infovec_destroy (iv);
}

void badarg (void)
{
    struct infovec *iv;

    if (!(iv = infovec_create ()))
        BAIL_OUT ("infovec_create failed");

    errno = 0;
    ok (infovec_set_u16 (NULL, "foo", 42) < 0 && errno == EINVAL,
        "infovec_set_u16 iv=NULL fails with EINVAL");
    errno = 0;
    ok (infovec_set_u16 (iv, NULL, 42) < 0 && errno == EINVAL,
        "infovec_set_u16 key=NULL fails with EINVAL");
    errno = 0;
    ok (infovec_set_u32 (NULL, "foo", 42) < 0 && errno == EINVAL,
        "infovec_set_u32 iv=NULL fails with EINVAL");
    errno = 0;
    ok (infovec_set_u32 (iv, NULL, 42) < 0 && errno == EINVAL,
        "infovec_set_u32 key=NULL fails with EINVAL");
    errno = 0;
    ok (infovec_set_bool (NULL, "foo", false) < 0 && errno == EINVAL,
        "infovec_set_bool iv=NULL fails with EINVAL");
    errno = 0;
    ok (infovec_set_bool (iv, NULL, true) < 0 && errno == EINVAL,
        "infovec_set_bool key=NULL fails with EINVAL");
    errno = 0;
    ok (infovec_set_rank (NULL, "foo", 2) < 0 && errno == EINVAL,
        "infovec_set_rank iv=NULL fails with EINVAL");
    errno = 0;
    ok (infovec_set_rank (iv, NULL, 2) < 0 && errno == EINVAL,
        "infovec_set_rank key=NULL fails with EINVAL");
    errno = 0;
    ok (infovec_set_str (NULL, "foo", "bar") < 0 && errno == EINVAL,
        "infovec_set_str iv=NULL fails with EINVAL");
    errno = 0;
    ok (infovec_set_str (iv, NULL, "bar") < 0 && errno == EINVAL,
        "infovec_set_str key=NULL fails with EINVAL");
    errno = 0;
    ok (infovec_set_str (iv, "foo", NULL) < 0 && errno == EINVAL,
        "infovec_set_str value=NULL fails with EINVAL");

    struct idset *ids = idset_create (0, 0);
    if (!ids)
        BAIL_OUT ("idset_create failed");
    ok (infovec_set_procs (NULL, "foo", "ns", ids) < 0 && errno == EINVAL,
        "infovec_set_procs iv=NULL fails with EINVAL");
    ok (infovec_set_procs (iv, NULL, "ns", ids) < 0 && errno == EINVAL,
        "infovec_set_procs key=NULL fails with EINVAL");
    ok (infovec_set_procs (iv, "foo", NULL, ids) < 0 && errno == EINVAL,
        "infovec_set_procs nspace=NULL fails with EINVAL");
    ok (infovec_set_procs (iv, "foo", "ns", NULL) < 0 && errno == EINVAL,
        "infovec_set_procs ranks=NULL fails with EINVAL");
    idset_destroy (ids);
    errno = 0;
    ok (infovec_set_size (NULL, "foo", 1) < 0 && errno == EINVAL,
        "infovec_set_size iv=NULL fails with EINVAL");
    errno = 0;
    ok (infovec_set_proc_array (iv, "foo", NULL, 1) < 0 && errno == EINVAL,
        "infovec_set_proc_array procs=NULL nprocs=1 fails with EINVAL");
    errno = 0;
    ok (infovec_set_infovec_new (NULL, "foo", iv) < 0 && errno == EINVAL,
        "infovec_set_infovec_new iv=NULL fails with EINVAL");
    errno = 0;
    ok (infovec_set_infovec_new (iv, NULL, iv) < 0 && errno == EINVAL,
        "infovec_set_infovec_new key=NULL fails with EINVAL");
    errno = 0;
    ok (infovec_set_infovec_new (iv, "foo", NULL) < 0 && errno == EINVAL,
        "infovec_set_infovec_new value=NULL fails with EINVAL");

    infovec_destroy (iv);
}

int main (int argc, char **argv)
{
    plan (NO_PLAN);

    basic ();
    nested ();
    empty_procs ();
    expansion (32); // make it > INFOVEC_CHUNK (8)
    arrays ();
    badarg ();

    done_testing ();
    return 0;
}

// vi:ts=4 sw=4 expandtab
