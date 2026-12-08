#!/bin/sh

test_description='Exercise the server allocate callback

PMIx_Allocation_request (Standard 9.1) asks the host for more resources.
The openpmix server hands the request to the host.  The host answers
every request with PMIX_ERR_NOT_SUPPORTED for now.
'

. `dirname $0`/sharness.sh

ALLOC=${FLUX_BUILD_DIR}/t/src/alloc

export FLUX_SHELL_RC_PATH=${FLUX_BUILD_DIR}/t/etc

test_under_flux 2

test_expect_success '1n1p allocation request reaches the host' '
	run_timeout 30 flux run -N1 -n1 -overbose=2 \
		${ALLOC} --expect-status=PMIX_ERR_NOT_SUPPORTED \
		>one.out 2>one.err &&
	grep -x "alloc: PMIX_ERR_NOT_SUPPORTED" one.out &&
	grep "alloc_upcall" one.err
'

test_expect_success '2n2p allocation request fails on each rank' '
	run_timeout 30 flux run -N2 -n2 \
		${ALLOC} --expect-status=PMIX_ERR_NOT_SUPPORTED >two.out &&
	test $(grep -c "^alloc: PMIX_ERR_NOT_SUPPORTED$" two.out) -eq 2
'

test_done
