#!/bin/sh

test_description='Exercise server direct_modex callback

A direct modex is a get of a key that a rank on another node has
committed, but that no fence has exchanged.  The shell that hosts the
requesting rank asks the shell that hosts the target rank for its data.

The dmodex program does a fence before finalize unless --no-fence is
given.  Without that fence, a target can exit before a request for its
data reaches its shell.'

. `dirname $0`/sharness.sh

DMODEX=${FLUX_BUILD_DIR}/t/src/dmodex

export FLUX_SHELL_RC_PATH=${FLUX_BUILD_DIR}/t/etc

test_under_flux 2

# A 3.2 client cannot read direct modex data from a 4.2 or 5.0 server.
# The server packs the data with its own encoding, not the client's.
# A 4.2.8 or later 4.2 server also stores it where a ds21 client does
# not look.  With such a pair, offer only the encodings and the store
# that the 3.2 client can use.  openpmix 7.0 uses the client's encoding,
# so it does not need this.
client_major=$(${FLUX_BUILD_DIR}/t/src/version \
	| sed -n 's/^\(OpenPMIx \)\{0,1\}\([0-9]*\)\..*/\2/p')
server_major=${OPENPMIX_SERVER_VERSION%%.*}
if test "${client_major:-0}" -eq 3 -a "${server_major:-0}" -ge 4 \
	-a "${server_major:-0}" -lt 7; then
	DMODEX_OPTS="-o pmix.wire=v3,v21 -o pmix.store=hash"
fi

test_expect_success '2n2p get of a committed key on another node works' '
	run_timeout 30 flux run ${DMODEX_OPTS} -N2 -n2 -overbose=2 \
		${DMODEX} --get=0 --from=1 key1 2>key1.err &&
	grep "got key1 from 1 ranks" key1.err &&
	grep "dmodex_upcall" key1.err
'
test_expect_success '2n2p each rank gets the key of the other' '
	run_timeout 30 flux run ${DMODEX_OPTS} -N2 -n2 \
		${DMODEX} key2 2>key2.err &&
	test $(grep -c "got key2 from 2 ranks" key2.err) -eq 2
'
# With --taskmap=cyclic, shell 0 hosts ranks 0,2 and shell 1 ranks 1,3.
test_expect_success '2n4p get from ranks on another node with cyclic taskmap' '
	run_timeout 30 flux run ${DMODEX_OPTS} -N2 -n4 --taskmap=cyclic \
		${DMODEX} --get=0,2 --from=1,3 key3 2>key3.err &&
	test $(grep -c "got key3 from 2 ranks" key3.err) -eq 2
'
# The hosting server holds the request until the target commits.
test_expect_success '2n2p get waits for a later commit' '
	run_timeout 30 flux run ${DMODEX_OPTS} -N2 -n2 \
		${DMODEX} --get=0 --from=1 --put-delay=2 key4 2>key4.err &&
	grep "got key4 from 1 ranks" key4.err
'
# The hosting server returns all data that the target committed.  It does
# not wait for a key that is not there.
test_expect_success '2n2p get of a key the target did not put fails' '
	cat >nokey.sh <<-"EOT" &&
	#!/bin/sh
	if test $FLUX_TASK_RANK -eq 1; then
	    exec $DMODEX --put=1 --get=1 --from=1 --no-fence other
	fi
	sleep 1
	exec $DMODEX --put=0 --get=0 --from=1 --no-fence nokey
	EOT
	chmod +x nokey.sh &&
	test_must_fail run_timeout 30 env DMODEX=${DMODEX} \
		flux run ${DMODEX_OPTS} -N2 -n2 -o exit-timeout=none \
		./nokey.sh 2>nokey.err &&
	grep "PMIx_Get nokey from rank 1: PMIX_ERR_NOT_FOUND" nokey.err
'
test_expect_success 'create script for a target that does not commit' '
	cat >nocommit.sh <<-"EOT" &&
	#!/bin/sh
	if test $FLUX_TASK_RANK -eq 1; then
	    exec sleep $SLEEP
	fi
	exec $DMODEX --put=0 --get=0 --from=1 --no-fence $ARGS
	EOT
	chmod +x nocommit.sh
'
# Clients before openpmix 4.1.3 report PMIX_ERR_NOT_FOUND for each
# error that the server returns for a get.
test_expect_success '2n2p get with PMIX_TIMEOUT from a target that does not commit fails' '
	test_must_fail run_timeout 30 env DMODEX=${DMODEX} SLEEP=10 \
		ARGS="--timeout=2 never" \
		flux run ${DMODEX_OPTS} -N2 -n2 -o exit-timeout=none \
		./nocommit.sh 2>timeout.err &&
	grep -E "PMIx_Get never from rank 1: PMIX_ERR_(TIMEOUT|NOT_FOUND) after 2" \
		timeout.err
'
# Before openpmix 7.0, the hosting server keeps such a request until the
# job ends.  The hosting shell answers it when the task exits.
test_expect_success '2n2p get from a target that exits without commit fails' '
	test_must_fail run_timeout 30 env DMODEX=${DMODEX} SLEEP=1 ARGS=gone \
		flux run ${DMODEX_OPTS} -N2 -n2 -o exit-timeout=none \
		./nocommit.sh 2>gone.err &&
	grep "PMIx_Get gone from rank 1: PMIX_ERR_NOT_FOUND" gone.err
'

# The target connects to its server, then exits without commit.  Its get
# fails since rank 0 does not put that key.  openpmix 7.0 answers the
# pending request with PMIX_ERR_LOST_CONNECTION when the client goes.
# The hosting shell reports PMIX_ERR_NOT_FOUND, like other versions.
test_expect_success 'create script for a target that connects but does not commit' '
	cat >connected.sh <<-"EOT" &&
	#!/bin/sh
	if test $FLUX_TASK_RANK -eq 1; then
	    exec $DMODEX --put=0 --get=1 --from=0 --no-fence --timeout=5 other
	fi
	exec $DMODEX --put=0 --get=0 --from=1 --no-fence $ARGS
	EOT
	chmod +x connected.sh
'
test_expect_success '2n2p get from a connected target that exits without commit fails' '
	test_must_fail run_timeout 30 env DMODEX=${DMODEX} ARGS=lost \
		flux run ${DMODEX_OPTS} -N2 -n2 -o exit-timeout=none \
		./connected.sh 2>lost.err &&
	grep "PMIx_Get lost from rank 1: PMIX_ERR_NOT_FOUND" lost.err
'

test_done
