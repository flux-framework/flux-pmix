#!/bin/sh

test_description='Check out libupmi pmix plugin.'

. `dirname $0`/sharness.sh

VERSION=${FLUX_BUILD_DIR}/t/src/version
export FLUX_SHELL_RC_PATH=${FLUX_BUILD_DIR}/t/etc

# N.B. this also affects the test_under_flux broker bootstrap,
# so be sure 'simple' comes first so the broker finds flux-start's pmi server
export FLUX_PMI_CLIENT_METHODS="simple pmix libpmi single"

test_under_flux 3

# broker.boot-method was added with upmi dso plugin support
if ! flux getattr broker.boot-method; then
    skip_all='skipping upmi tests - flux lacks external upmi plugin support'
    test_done
fi

test_expect_success 'print pmix library version' '
	${VERSION}
'

test_expect_success '1n2p barrier works and selected pmix' '
	run_timeout 30 flux run -N1 -n2 --label-io \
		flux pmi -v barrier 2>1n2p-barrier.err &&
	grep "1: pmix: barrier: success" 1n2p-barrier.err
'

test_expect_success '2n2p barrier works' '
	run_timeout 30 flux run -N2 -n2 --label-io \
		flux pmi -v barrier
'

test_expect_success '2n3p barrier works' '
	run_timeout 30 flux run -N2 -n3 --label-io \
		flux pmi -v barrier
'

test_expect_success '2n4p barrier works' '
	run_timeout 30 flux run -N2 -n4 --label-io \
		flux pmi -v barrier
'

test_expect_success '1n2p exchange works' '
	run_timeout 30 flux run -N1 -n2 --label-io \
		flux pmi -v exchange
'

test_expect_success '2n4p exchange works' '
	run_timeout 30 flux run -N2 -n4 --label-io \
		flux pmi -v exchange
'
test_expect_success 'get of unknown key fails' '
	test_must_fail flux run \
		flux pmi -v get notakey
'
# Group barriers need flux-pmi(1) with --group.  flux-core adds this
# option with upmi_barrier_group().
flux pmi barrier --help 2>&1 | grep -q -- --group && test_set_prereq GROUP

# A group barrier is a PMIx fence over the ranks of the group.  The
# server finds the shells that host these ranks.  Only these shells
# are in the exchange, and its tag identifies the ranks.  Ranks that
# are not in an idset group return and do not enter the barrier.

test_expect_success GROUP '2n4p world group barrier works' '
	run_timeout 30 flux run -N2 -n4 --label-io -overbose=2 \
		flux pmi -v barrier --group=world 2>gworld.err &&
	grep "0: pmix: barrier_group group=world: success" gworld.err &&
	grep "flux-shell\[1\].*completed pmix exchange all:0:" gworld.err
'
test_expect_success GROUP '2n4p self group barrier works' '
	run_timeout 30 flux run -N2 -n4 -overbose=2 \
		flux pmi barrier --group=self 2>gself.err &&
	test_must_fail grep "pmix exchange" gself.err
'
# The node group is a fence over the ranks of one shell.  openpmix
# completes this fence and does not send it to the host.
test_expect_success GROUP '2n4p node group barrier stays local' '
	run_timeout 30 flux run -N2 -n4 --label-io -overbose=2 \
		flux pmi -v barrier --group=node 2>gnode.err &&
	test $(grep -c "barrier_group group=node: success" gnode.err) -eq 4 &&
	test_must_fail grep "pmix exchange" gnode.err
'
test_expect_success GROUP '2n4p group over the ranks of one shell stays local' '
	run_timeout 30 flux run -N2 -n4 -overbose=2 \
		flux pmi barrier --group=2-3 2>glocal.err &&
	test_must_fail grep "pmix exchange" glocal.err
'
test_expect_success GROUP '2n4p group spanning both shells works' '
	run_timeout 30 flux run -N2 -n4 -overbose=2 \
		flux pmi barrier --group=1,2 2>gspan.err &&
	grep "flux-shell\[0\].*completed pmix exchange 1-2:0:" gspan.err &&
	grep "flux-shell\[1\].*completed pmix exchange 1-2:0:" gspan.err
'
# With three shells, a group on two shells does not include the third.
test_expect_success GROUP '3n3p group over a subset of shells works' '
	run_timeout 30 flux run -N3 -n3 -overbose=2 \
		flux pmi barrier --group=0,2 2>gsub.err &&
	grep "flux-shell\[0\].*completed pmix exchange 0,2:0:" gsub.err &&
	grep "flux-shell\[2\].*completed pmix exchange 0,2:0:" gsub.err &&
	test_must_fail grep "flux-shell\[1\].*pmix exchange" gsub.err
'
# After a group barrier, each member of the group sees the keys of the
# other members.  This is true for each barrier in a series on the same
# group.  flux-pmi(1) puts a whole-job barrier before and after each
# round.  All ranks enter these barriers, so shell 1 runs them.  But
# shell 1 hosts no members, so it does not run the group exchange.
test_expect_success GROUP '3n6p group exchange works' '
	run_timeout 30 flux run -N3 -n6 -overbose=2 \
		flux pmi exchange --group=0,1,4 --count=3 2>gxchg.err &&
	test $(grep -c "completed pmix exchange 0-1,4:[0-2]:" gxchg.err) -eq 6 &&
	test_must_fail grep "flux-shell\[1\].*pmix exchange 0-1,4:" gxchg.err
'
# Two groups use the same shells, and the two shells see them in
# opposite orders.  Ranks 0,2 do a barrier together, and ranks 1,3 do
# a barrier together.  Ranks 0 and 3 enter late.  Thus, shell 0 sees
# the 1,3 barrier first, and shell 1 sees the 0,2 barrier first.  A
# member cannot leave before the late member of its group enters.
# Thus, ranks 1 and 2 must wait for the delay.
test_expect_success GROUP 'create script for crossed group barriers' '
	cat >crossed.sh <<-"EOT" &&
	#!/bin/sh
	case $FLUX_TASK_RANK in
	    0) group=0,2; delay=2 ;;
	    2) group=0,2; delay=0 ;;
	    1) group=1,3; delay=0 ;;
	    3) group=1,3; delay=2 ;;
	esac
	start=$(date +%s.%N)
	sleep $delay
	flux pmi barrier --group=$group >/dev/null || exit 1
	end=$(date +%s.%N)
	echo "$FLUX_TASK_RANK $start $end" | awk "{printf \"%d waited %.3f\\n\", \$1, \$3 - \$2}"
	EOT
	chmod +x crossed.sh
'
test_expect_success GROUP '2n4p crossed group barriers complete in step' '
	run_timeout 30 flux run -N2 -n4 -overbose=2 \
		./crossed.sh >crossed.out 2>crossed.err &&
	cat crossed.out &&
	test $(wc -l <crossed.out) -eq 4 &&
	awk "\$1 == 1 || \$1 == 2 { if (\$3 < 1.5) exit 1 }" crossed.out &&
	grep "flux-shell\[0\].*completed pmix exchange 0,2:0:" crossed.err &&
	grep "flux-shell\[1\].*completed pmix exchange 0,2:0:" crossed.err &&
	grep "flux-shell\[0\].*completed pmix exchange 1,3:0:" crossed.err &&
	grep "flux-shell\[1\].*completed pmix exchange 1,3:0:" crossed.err
'
# If a rank set is too long for the exchange tag, the tag has a hash
# of the set.  The even ranks of 48 encode to more than 64 characters.
test_expect_success GROUP '2n48p group over a long rank set uses a hashed tag' '
	run_timeout 60 flux run -N2 --tasks-per-node=24 -overbose=2 \
		flux pmi barrier --group=$(seq -s, 0 2 46) 2>ghash.err &&
	grep "flux-shell\[0\].*completed pmix exchange #[0-9a-f]*:0:" ghash.err &&
	grep "flux-shell\[1\].*completed pmix exchange #[0-9a-f]*:0:" ghash.err
'
test_expect_success 'flux launches flux with pmix' '
	cat >method.exp <<-EOT &&
	pmix
	EOT
	flux run \
		flux start flux getattr broker.boot-method >method.out &&
	test_cmp method.exp method.out
'
test_expect_success 'flux blocks PMIX_ prefixed environment variables' '
	cat >method.exp <<-EOT &&
	pmix
	EOT
	flux run \
		flux start printenv >blockenv.out &&
	test_must_fail grep "^PMIX_" blockenv.out
'

test_done
