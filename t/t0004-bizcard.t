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
# MPI_Init fails (see t/src/hnameput.c).  The test depends on the
# client openpmix:
#  - 3.x, 4.x: The key does not leave the client.  The test makes sure
#    that the put succeeds.
#  - 5.x, 6.x: The client sends the key with the commit.  The test
#    makes sure that the server keeps the ordinary key from the same
#    commit.  Each rank reads the next rank.  With -N2, the next rank
#    is on the server of the other node.
#  - 7.x: The client refuses the put.  The Standard permits this, so
#    the test is skipped.
# An openpmix 7.0 server refuses all of the commit (openpmix
# d79d4203f).  Thus, it loses the ordinary key from a 5.x or 6.x
# client, and the test is a known failure.
client_major=$(${VERSION} | sed -n 's/^\(OpenPMIx \)\{0,1\}\([0-9]*\)\..*/\2/p')
server_major=${OPENPMIX_SERVER_VERSION%%.*}
if test "${client_major:-0}" -lt 7; then
	test_set_prereq HNAME_PUT
	if test "${client_major:-0}" -ge 5 -a "${server_major:-0}" -ge 7; then
		hname_expect=test_expect_failure
	fi
fi
HNAMEPUT=${FLUX_BUILD_DIR}/t/src/hnameput
${hname_expect:-test_expect_success} HNAME_PUT '2n2p put of pmix.hname with other data is exchanged' '
	run_timeout 30 flux run -N2 -n2 \
		${HNAMEPUT} >hname2.out &&
	grep "0: card from 1: .*\.1 on " hname2.out &&
	grep "1: card from 0: .*\.0 on " hname2.out &&
	test $(grep -c "hname of" hname2.out) -eq 2
'
${hname_expect:-test_expect_success} HNAME_PUT '2n4p put of pmix.hname with other data is exchanged' '
	run_timeout 30 flux run -N2 -n4 --taskmap=cyclic \
		${HNAMEPUT} >hname4.out &&
	test $(grep -c "card from" hname4.out) -eq 4 &&
	test $(grep -c "hname of" hname4.out) -eq 4
'

test_done
