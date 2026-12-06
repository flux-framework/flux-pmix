#!/bin/sh

test_description='Test MPI-4 Sessions over the pmix shell plugin

This covers MPI sessions support in MPICH + PMIx + jobdict, and in
Open MPI + PMIx groups.
flux-core covers MPI sessions support in MPICH + PMI-1.2 + jobdict.

Open MPI >= 5.0 makes each communicator with PMIx_Group_construct().
It asks for a context ID.  flux-pmix implements groups only with an
openpmix 4.2.4+ or 5.x server.

MPICH >= 5 uses a PMIx fence over the ranks of the node roots to start
a subset communicator only if:
 - The ch4 device is selected
 - MPIR_CVAR_PMI_DISABLE_GROUP == 0

ch3 makes subset communicators from MPI_COMM_WORLD.  In MPICH main
after 5.0.2, the default of MPIR_CVAR_PMI_DISABLE_GROUP is 1.  Thus,
the test sets it to 0.
See t/src/mpi_sessions.c for what the program does.
'

. `dirname $0`/sharness.sh

MPI_VERSION=${FLUX_BUILD_DIR}/t/src/mpi_version
SESSIONS=${FLUX_BUILD_DIR}/t/src/mpi_sessions

export FLUX_SHELL_RC_PATH=${FLUX_BUILD_DIR}/t/etc

if ! ${MPI_VERSION} >/dev/null 2>&1; then
    skip_all='skipping MPI Sessions tests - MPI unavailable'
    test_done
fi
if ! ${SESSIONS} --probe; then
    skip_all='skipping MPI Sessions tests - MPI-4 Sessions not supported'
    test_done
fi
MPI_FLAVOR=$(${MPI_VERSION} --flavor)
case "$MPI_FLAVOR" in
mpich)
    test_set_prereq MPICH
    ;;
ompi)
    case "$OPENPMIX_SERVER_VERSION" in
    4.2.[4-9]*|4.2.[1-9][0-9]*|4.[3-9]*|5.*)
        test_set_prereq OMPI
        ;;
    *)
        skip_all="skipping MPI Sessions tests - Open MPI needs a 4.2.4+ or 5.x server for groups"
        test_done
        ;;
    esac
    ;;
*)
    skip_all="skipping MPI Sessions tests - MPI is $MPI_FLAVOR"
    test_done
    ;;
esac

# MPICH >= 5.0 with the ch4 device does fences over subsets (see above).
MPICH_MAJOR=$(${MPI_VERSION} --major)
MPICH_DEVICE=$(${MPI_VERSION} | sed -n 's/^MPICH Device:[ \t]*\([^: \t]*\).*/\1/p')
if ! test_have_prereq MPICH; then
    :
elif test "${MPICH_MAJOR:-0}" -lt 5; then
    echo "# MPICH ${MPICH_MAJOR}.x: subset fences are exercised only" \
         "with MPICH >= 5"
elif test "${MPICH_DEVICE:-unknown}" != ch4; then
    echo "# MPICH device ${MPICH_DEVICE:-unknown}: subset fences are" \
         "exercised only with ch4"
else
    test_set_prereq SUBSET_FENCE
fi

export MPIR_CVAR_PMI_DISABLE_GROUP=0

test_under_flux 4

# MPICH leaks shared memory when a job aborts.  Once all tests have
# run, remove leaked segments that no process is using.
cleanup flux python ${SHARNESS_TEST_SRCDIR}/scripts/mpich_shm_cleanup.py

test_expect_success 'MPI Sessions job runs on one node (n=2)' '
	run_timeout 60 flux run -N1 -n2 ${SESSIONS} >one.out &&
	grep "MPI Sessions test basic OK: size=2" one.out
'

test_expect_success 'MPI Sessions job runs across nodes (n=4)' '
	run_timeout 60 flux run -N2 -n4 ${SESSIONS} >two.out &&
	grep "MPI Sessions test basic OK: size=4" two.out
'

# Each broker may have only 2 cores, so use n=3 for uneven nodes.
test_expect_success 'MPI Sessions job runs with uneven nodes (n=3)' '
	run_timeout 60 flux run -N2 -n3 ${SESSIONS} >three.out &&
	grep "MPI Sessions test basic OK: size=3" three.out
'

# Each test checks every communicator with a ring of messages and an
# allreduce.  See t/src/mpi_sessions.c.
for test in subset-first overlap reuse intercomm split; do
	test_expect_success "MPI Sessions $test runs across nodes (n=4)" "
		run_timeout 60 flux run -N2 -n4 ${SESSIONS} $test >$test.out &&
		grep 'MPI Sessions test $test OK: size=4' $test.out
	"
done

# Four shells with tree fanout 2 give each exchange an interior node.
# The overlap test has three groups in progress at a time.
test_expect_success 'MPI Sessions overlap runs over four nodes with k=2' '
	run_timeout 60 flux run -N4 -n7 -o pmix.exchange.k=2 \
		${SESSIONS} overlap >k2.out &&
	grep "MPI Sessions test overlap OK: size=7" k2.out
'

# Open MPI constructs a PMIx group for each communicator, then destructs
# it.  Each shell enters an exchange for each group with members on it.
# A group with members on both shells has the leader shell 0, so its
# context ID has 1 in the high 32 bits.  The WORLD group gets the first
# counter value.  The even and odd subsets are built in turn, and each
# gets the next value.
test_expect_success OMPI 'each communicator is a group exchange on each shell' '
	run_timeout 60 flux run -N2 -n4 -overbose=2 ${SESSIONS} \
		2>ompi.err >ompi.out &&
	grep "MPI Sessions test basic OK: size=4" ompi.out &&
	for shell in 0 1; do
		grep "flux-shell\[$shell\].*completed pmix group exchange construct:flux.sessions.world-.* PMIX_SUCCESS" ompi.err &&
		grep "flux-shell\[$shell\].*completed pmix group exchange construct:flux.sessions.even-.* PMIX_SUCCESS" ompi.err &&
		grep "flux-shell\[$shell\].*completed pmix group exchange construct:flux.sessions.odd-reversed-.* PMIX_SUCCESS" ompi.err &&
		grep "flux-shell\[$shell\].*completed pmix group exchange destruct:flux.sessions.world-.* PMIX_SUCCESS" ompi.err ||
		return 1
	done
'
test_expect_success OMPI 'the shells agree on each context ID' '
	for group in world even odd-reversed; do
		grep "flux-shell\[0\].*group flux.sessions.$group-.* context ID" ompi.err \
			| sed "s/.*context ID //" >id0.$group &&
		grep "flux-shell\[1\].*group flux.sessions.$group-.* context ID" ompi.err \
			| sed "s/.*context ID //" >id1.$group &&
		test -s id0.$group &&
		test_cmp id0.$group id1.$group ||
		return 1
	done
'
test_expect_success OMPI 'the groups get different context IDs' '
	cat id0.world id0.even id0.odd-reversed >ids &&
	test $(sort -u ids | wc -l) -eq 3 &&
	test_must_fail grep -x 0x0 ids &&
	grep -x "0x1000000[0-9a-f][0-9a-f]" ids
'
# A group with members on one shell only is still exchanged, since
# Open MPI asks for a context ID.  Its leader is that shell.
test_expect_success OMPI 'a group on one shell has a context ID of that shell' '
	run_timeout 60 flux run -N1 -n2 -overbose=2 ${SESSIONS} \
		2>one.err >one.out &&
	grep "flux-shell\[0\].*group flux.sessions.world-.* context ID 0x100000000$" one.err
'
# With block placement, ranks 2-3 are on shell 1.  The first group has
# no members on shell 0, so shell 1 leads and shell 0 takes no part.
test_expect_success OMPI 'a subset first is led by its lowest shell' '
	run_timeout 60 flux run -N2 -n4 -overbose=2 ${SESSIONS} subset-first \
		2>first.err >first.out &&
	grep "flux-shell\[1\].*group flux.sessions.upper-.* context ID 0x200000000$" first.err &&
	test_must_fail grep "flux-shell\[0\].*flux.sessions.upper-" first.err
'
# Twenty communicators with one stringtag.  Open MPI makes a group ID
# for each from the stringtag and a counter, and the leader takes the
# next counter value for each.
test_expect_success OMPI 'reuse of a stringtag gets a new context ID each time' '
	run_timeout 60 flux run -N2 -n4 -overbose=2 ${SESSIONS} reuse \
		2>reuse.err >reuse.out &&
	grep "flux-shell\[0\].*group flux.sessions.reuse-.* context ID" reuse.err \
		| sed "s/.*context ID //" >reuse.ids &&
	test $(wc -l <reuse.ids) -eq 20 &&
	test $(sort -u reuse.ids | wc -l) -eq 20
'

# The WORLD communicator exchanges business cards in a fence that
# collects data.  All shells run this fence first.  ch3 does a fence
# over the wildcard rank, so the tag is all:0.  ch4 does a fence over
# the ranks of the node roots.  With -N2 -n4 and block placement,
# these ranks are 0 and 2, so the tag is 0,2:0.
test_expect_success MPICH 'the WORLD bootstrap is the first fence on each shell' '
	run_timeout 60 flux run -N2 -n4 -overbose=2 ${SESSIONS} \
		2>trace.err >trace.out &&
	grep "MPI Sessions test basic OK: size=4" trace.out &&
	grep -E "flux-shell\[0\].*completed pmix exchange (all|0,2):0:" \
		trace.err &&
	grep -E "flux-shell\[1\].*completed pmix exchange (all|0,2):0:" \
		trace.err
'

# ch4 also does a fence over the node roots of each subset.  The node
# roots of the even subset {0,2} are 0 and 2.  These are the same ranks
# as for WORLD, so the tag is 0,2:1.  The node roots of the descending
# odd subset (3,1) are 3 and 1, so the tag is 1,3:0.  Both shells are
# in each exchange.
test_expect_success SUBSET_FENCE 'even subset fenced on both shells' '
	grep "flux-shell\[0\].*completed pmix exchange 0,2:1:" trace.err &&
	grep "flux-shell\[1\].*completed pmix exchange 0,2:1:" trace.err
'
test_expect_success SUBSET_FENCE 'descending odd subset fenced on both shells' '
	grep "flux-shell\[0\].*completed pmix exchange 1,3:0:" trace.err &&
	grep "flux-shell\[1\].*completed pmix exchange 1,3:0:" trace.err
'
# The first communicator is over ranks 2-3, which are on shell 1.  ch4
# sets up the fabric for the first bootstrap communicator with a fence
# over the node roots of the job, ranks 0 and 2.  Both shells are in it,
# though shell 0 hosts no member.  The upper ranks are on one node, so
# ch4 does no fence of its own for them.
test_expect_success SUBSET_FENCE 'a subset first fences over the node roots of the job' '
	run_timeout 60 flux run -N2 -n4 -overbose=2 ${SESSIONS} subset-first \
		2>first.err >first.out &&
	grep "MPI Sessions test subset-first OK: size=4" first.out &&
	grep "flux-shell\[0\].*completed pmix exchange 0,2:0:" first.err &&
	grep "flux-shell\[1\].*completed pmix exchange 0,2:0:" first.err
'
# MPICH 4.x and ch3 do not do subset fences.  If one occurs, the
# prereq is wrong.
test_expect_success MPICH,!SUBSET_FENCE 'client without subset fences used only whole-job fences' '
	test_must_fail grep "completed pmix exchange 0,2:1:" trace.err &&
	test_must_fail grep "completed pmix exchange 1,3:0:" trace.err
'

test_done
