#!/bin/sh

test_description='Exercise empty fence (barrier).'

. `dirname $0`/sharness.sh

BARRIER=${FLUX_BUILD_DIR}/t/src/barrier
VERSION=${FLUX_BUILD_DIR}/t/src/version
export FLUX_SHELL_RC_PATH=${FLUX_BUILD_DIR}/t/etc

test_under_flux 2

test_expect_success 'print pmix library version' '
	${VERSION}
'

# Single-shell barriers do not trigger fence server upcall,
# so the 1n2p tests are just checking openpmix behavior

test_expect_success '1n2p barrier works' '
	run_timeout 30 flux run -N1 -n2 \
		${BARRIER}
'

test_expect_success '1n2p barrier tolerates pmix.timeout=2' '
	run_timeout 30 flux run -N1 -n2 -overbose=2 \
		${BARRIER} --timeout=2
'

test_expect_success '1n2p barrier tolerates pmix.collect=false' '
	run_timeout 30 flux run -N1 -n2 \
		${BARRIER} --collect-data=false
'

# A fence over the ranks of this node, as MPICH issues at init,
# completes in openpmix without reaching the server, but only if every
# local rank is registered when the fence arrives.  If the first task
# fences before the second is registered, openpmix parks the fence and
# the registration hands it to the server, which rejects a fence over
# explicit ranks.  Delay the second task's init so the first is well
# into its fence before the second is registered.  The server
# registers all local ranks before any task starts, so the delay
# changes nothing.
test_expect_success '1n2p barrier over local ranks survives a late task' '
	mkdir -p late &&
	cat >late/rc.lua <<-EOT &&
	plugin.register {
	  name = "late",
	  handlers = {
	    { topic = "task.init",
	      fn = function ()
	        if task.info.localid == 1 then os.execute ("sleep 1") end
	      end }
	  }
	}
	source ("${FLUX_BUILD_DIR}/t/etc/rc.lua")
	EOT
	FLUX_SHELL_RC_PATH=$(pwd)/late run_timeout 30 flux run -N1 -n2 \
		${BARRIER} --procs=0-1
'

# This works but it shouldn't per spec v5 sec 3.2.10
test_expect_success XFAIL '1n2p barrier rejects required unknown option' '
	test_must_fail run_timeout 30 flux run -N1 -n2 \
		${BARRIER} --unknown=+42
'

test_expect_success '1n2p barrier tolerates pmix.collect.gen=false' '
	run_timeout 30 flux run -N1 -n2 \
		${BARRIER} --collect-job-info=false
'

# Multi-shell barrier

test_expect_success '2n2p barrier works' '
	run_timeout 30 flux run -N2 -n2 \
		-overbose=2 \
		${BARRIER}
'

test_expect_success '2n2p barrier tolerates optional pmix.timeout=2' '
	run_timeout 30 flux run -N2 -n2 \
		-overbose=2 \
		${BARRIER} --timeout=2
'

test_expect_success '2n2p barrier tolerates optional pmix.collect=false' '
	run_timeout 30 flux run -N2 -n2 \
		${BARRIER} --collect-data=false
'

test_expect_success '2n2p barrier tolerates optional pmix.collect.gen=false' '
	run_timeout 30 flux run -N2 -n2 \
		${BARRIER} --collect-job-info=false
'

# This works but it shouldn't per spec v5 sec 3.2.10
# N.B. PMIX_INFO_REQD flag is clear when it reaches our callback
test_expect_success XFAIL '2n2p barrier rejects required pmix.collect.gen=false' '
	test_must_fail run_timeout 30 flux run -N2 -n2 \
		-overbose=2 \
		${BARRIER} --collect-job-info=+false
'

test_expect_success '2n2p barrier tolerates optional unknown attr' '
	run_timeout 30 flux run -N2 -n2 \
		${BARRIER} --unknown=42
'

# A fence over explicit procs that names all ranks is an exchange
# among all shells.  Its tag identifies the ranks.
test_expect_success '2n2p barrier with all procs explicitly set works' '
	run_timeout 30 flux run -N2 -n2 \
		-overbose=2 \
		${BARRIER} --procs=0-1 2>explicit.err &&
	grep "flux-shell\[0\].*completed pmix exchange 0-1:0:" explicit.err &&
	grep "flux-shell\[1\].*completed pmix exchange 0-1:0:" explicit.err
'

# Fences over a proper subset.  The barrier program calls PMIx_Fence()
# directly, so these tests do not need flux-pmi(1).  t0008-upmi.t does
# more tests through flux-pmi(1).  Ranks that are not in --procs do
# not enter the fence.  With -N2 -n4, shell 0 hosts ranks 0-1 and
# shell 1 hosts ranks 2-3.  --check-data makes each member put a key
# before the fence, and get the key of each member after the fence.
test_expect_success '2n4p fence over ranks on both shells works' '
	run_timeout 30 flux run -N2 -n4 -overbose=2 \
		${BARRIER} --procs=1,2 --collect-data=true --check-data=span \
		2>span.err &&
	grep "flux-shell\[0\].*completed pmix exchange 1-2:0:" span.err &&
	grep "flux-shell\[1\].*completed pmix exchange 1-2:0:" span.err &&
	test $(grep -c "checked span from 2 procs" span.err) -eq 2
'
# openpmix completes a fence over the ranks of one shell, and does not
# send it to the host.
test_expect_success '2n4p fence over ranks on one shell stays local' '
	run_timeout 30 flux run -N2 -n4 -overbose=2 \
		${BARRIER} --procs=2-3 2>local.err &&
	test_must_fail grep "pmix exchange" local.err
'
# Two fences use the same shells, and the two shells see them in
# opposite orders.  Ranks 0,2 do a fence together, and ranks 1,3 do a
# fence together.  Ranks 0 and 3 enter late.  Thus, shell 0 sees the
# 1,3 fence first, and shell 1 sees the 0,2 fence first.  If the tag
# identified shells, the shells would pair the wrong fences, and ranks
# 1 and 2 would not wait for the delay.
#
# The fences collect data.  Both fences on a shell are in progress at
# the same time, and each puts its blob under the same jobdict key.
# Each member must get the key of each member of its own fence.
test_expect_success 'create script for crossed fences' '
	cat >crossed.sh <<-"EOT" &&
	#!/bin/sh
	case $FLUX_TASK_RANK in
	    0) procs=0,2; delay=2 ;;
	    2) procs=0,2; delay=0 ;;
	    1) procs=1,3; delay=0 ;;
	    3) procs=1,3; delay=2 ;;
	esac
	sleep $delay
	start=$(date +%s.%N)
	$BARRIER --procs=$procs --collect-data=true --check-data=crossed \
	    2>/dev/null || exit 1
	end=$(date +%s.%N)
	echo "$FLUX_TASK_RANK $start $end" | awk "{printf \"%d waited %.3f\\n\", \$1, \$3 - \$2}"
	EOT
	chmod +x crossed.sh
'
test_expect_success '2n4p crossed fences complete in step' '
	BARRIER=${BARRIER} run_timeout 30 flux run -N2 -n4 -overbose=2 \
		./crossed.sh >crossed.out 2>crossed.err &&
	cat crossed.out &&
	test $(wc -l <crossed.out) -eq 4 &&
	awk "\$1 == 1 || \$1 == 2 { if (\$3 < 1.5) exit 1 }" crossed.out &&
	grep "flux-shell\[0\].*completed pmix exchange 0,2:0:" crossed.err &&
	grep "flux-shell\[1\].*completed pmix exchange 0,2:0:" crossed.err &&
	grep "flux-shell\[0\].*completed pmix exchange 1,3:0:" crossed.err &&
	grep "flux-shell\[1\].*completed pmix exchange 1,3:0:" crossed.err
'

test_expect_success '2n4p barrier works with pmix.exchange.k=1' '
	run_timeout 30 flux run -N2 -n4 \
		-overbose=2 -o pmix.exchange.k=1 \
		${BARRIER} 2>k1.err &&
	grep "using k=1" k1.err
'

test_expect_success 'pmix.exchange.k rejects a non-integer' '
	test_must_fail flux run -N1 -n1 -o pmix.exchange.k=x ${BARRIER} \
		2>kbad.err &&
	grep "pmix.exchange.k must be an integer" kbad.err
'

# Try a larger size for fun

test_expect_success '2n3p barrier works' '
	run_timeout 30 flux run -N2 -n3 \
		-overbose=2 \
		${BARRIER}
'

test_expect_success '2n4p barrier works' '
	run_timeout 30 flux run -N2 -n4 \
		-overbose=2 \
		${BARRIER}
'

# The pmix.* shell options narrow what the server offers, to work
# around version skew between a client and the server, see
# flux-shell-pmix(7).

test_expect_success 'pmix.store=hash offers only the hash store' '
	flux run -N1 -n1 -o pmix.store=hash printenv PMIX_GDS_MODULE \
		>store.out &&
	test_cmp - store.out <<-EOT
	hash
	EOT
'

test_expect_success 'pmix.wire=v3 leaves the client only the v3 URI' '
	flux run -N1 -n1 -o pmix.wire=v3 printenv >wire.out &&
	grep ^PMIX_SERVER_URI3= wire.out &&
	test_must_fail grep ^PMIX_SERVER_URI41= wire.out
'

# Every client of 4.0 or later also speaks v3, so a v3-only server
# bootstraps any client version.  This one is whatever we were built
# against.
test_expect_success '1n2p barrier works with pmix.wire=v3' '
	run_timeout 30 flux run -N1 -n2 -o pmix.wire=v3 ${BARRIER}
'

test_expect_success 'pmix.wire rejects an encoding it does not know' '
	test_must_fail flux run -N1 -n1 -o pmix.wire=v99 ${BARRIER} \
		2>bad.err &&
	grep "unknown encoding" bad.err
'

# A known encoding this server does not have fails the job at init,
# since openpmix is left no bfrops component to select.  Which ones a
# server has depends on its version, so pick by asking.  The wording
# of the error varies by version; all of them name the framework.
test_expect_success 'pmix.wire fails if the server does not have it' '
	flux run -N1 -n1 printenv >uris.out &&
	if grep -q ^PMIX_SERVER_URI61= uris.out; then
		missing=v2
	else
		missing=v61
	fi &&
	test_must_fail flux run -N1 -n1 -o pmix.wire=$missing ${BARRIER} \
		2>none.err &&
	grep -i "bfrops" none.err
'

test_expect_success 'pmix.auth=native leaves the client only native' '
	flux run -N1 -n1 -o pmix.auth=native printenv PMIX_SECURITY_MODE \
		>auth.out &&
	test_cmp - auth.out <<-EOT
	native
	EOT
'

# A method this server does not have is like a missing encoding: with
# none of the list left, openpmix fails init and names the framework.
test_expect_success 'pmix.auth fails if the server does not have it' '
	test_must_fail flux run -N1 -n1 -o pmix.auth=bogus ${BARRIER} \
		2>noauth.err &&
	grep -i "psec" noauth.err
'

# openpmix offers the none method only when asked for by name, and
# a version may drop it, so find out rather than assume.  The probe
# may fail only for that reason.
test_expect_success 'probe for the none auth method' '
	if flux run -N1 -n1 -o pmix.auth=none printenv PMIX_SECURITY_MODE \
		>none.out 2>none.err; then
		test_set_prereq PSEC_NONE
	else
		grep -i "psec" none.err
	fi
'

test_expect_success PSEC_NONE 'pmix.auth=none leaves the client only none' '
	test_cmp - none.out <<-EOT
	none
	EOT
'

test_expect_success PSEC_NONE '1n2p barrier works with pmix.auth=none' '
	run_timeout 30 flux run -N1 -n2 -o pmix.auth=none ${BARRIER}
'

# A shared memory store hands every client a blob in the server's
# encoding, so a client that has the store but selected an older
# encoding fails in PMIx_Init.  The hash store packs in the client's
# encoding and avoids that.  No real client is in this position: the
# encoding a client selects is the newest it knows, and every client
# that has a shared memory store knows the server's.  It is imitated
# by leaving a newer client only the v3 URI.  Which URI variables a
# client looks for depends on its version, so every variable but
# PMIX_SERVER_URI3 is removed rather than a fixed list.
test_expect_success '1n2p barrier works with a v3-only client and hash' '
	cat >v3wrap.sh <<-EOT &&
	#!/bin/sh
	for v in \$(env | sed -n "s/^\\(PMIX_SERVER_URI[0-9]*\\)=.*/\\1/p"); do
	    case \$v in PMIX_SERVER_URI3) ;; *) unset \$v ;; esac
	done
	exec "\$@"
	EOT
	chmod +x v3wrap.sh &&
	run_timeout 30 flux run -N1 -n2 -o pmix.store=hash \
		./v3wrap.sh ${BARRIER}
'

# pmix.wire=v3 avoids the same failure from the other side: the
# server then packs in v3, which the client selected, whatever store
# it offers.
test_expect_success '1n2p barrier works with a v3-only client and wire=v3' '
	run_timeout 30 flux run -N1 -n2 -o pmix.wire=v3 \
		./v3wrap.sh ${BARRIER}
'

test_done
