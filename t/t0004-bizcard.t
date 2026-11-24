#!/bin/sh

test_description='Exercise the business card exchange use case.'

. `dirname $0`/sharness.sh

BIZCARD=${FLUX_BUILD_DIR}/t/src/bizcard
VERSION=${FLUX_BUILD_DIR}/t/src/version

export FLUX_SHELL_RC_PATH=${FLUX_BUILD_DIR}/t/etc

test_under_flux 2

test_expect_success 'print pmix library version' '
	${VERSION}
'

test_expect_success '1n2p bizcard exchange works' '
       run_timeout 30 flux run -N1 -n2 \
               ${BIZCARD} 1
'

test_expect_success '2n2p bizcard exchange works' '
       run_timeout 30 flux run -N2 -n2 \
	       -overbose=2 \
               ${BIZCARD} 1
'

test_expect_success '2n3p bizcard exchange works' '
       run_timeout 30 flux run -N2 -n3 \
	       -overbose=2 \
               ${BIZCARD} 1
'

test_expect_success '2n4p bizcard exchange works' '
       run_timeout 30 flux run -N2 -n4 \
               ${BIZCARD} 1
'

# During MPI_Init, Open MPI 4.1 puts pmix.hname.  If the put fails,
# MPI_Init fails (see t/src/hnameput.c).  The program also commits an
# ordinary key with pmix.hname.  A rank on the other node must get
# this key.  If the server refuses a commit that has a reserved key,
# it loses the ordinary key too.  Each rank reads the next rank.  With
# -N2, the next rank is on the server of the other node.
HNAMEPUT=${FLUX_BUILD_DIR}/t/src/hnameput
test_expect_success '2n2p put of pmix.hname with other data is exchanged' '
	run_timeout 30 flux run -N2 -n2 \
		${HNAMEPUT} >hname2.out &&
	grep "0: card from 1: .*\.1 on " hname2.out &&
	grep "1: card from 0: .*\.0 on " hname2.out &&
	test $(grep -c "hname of" hname2.out) -eq 2
'
test_expect_success '2n4p put of pmix.hname with other data is exchanged' '
	run_timeout 30 flux run -N2 -n4 --taskmap=cyclic \
		${HNAMEPUT} >hname4.out &&
	test $(grep -c "card from" hname4.out) -eq 4 &&
	test $(grep -c "hname of" hname4.out) -eq 4
'

test_done
