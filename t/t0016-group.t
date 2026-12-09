#!/bin/sh

test_description='Exercise the server group callback

PMIx_Group_construct and PMIx_Group_destruct (Standard 14.1) are
collective over the members of a group.  The server gives the
operation to the host when all local members have entered it.  The
host exchanges the endpoint data of the members among the shells that
host them, and assigns a context ID on request.

flux-pmix implements this for openpmix 4.2.4 and later 4.x servers,
and 5.x servers.  An older server does not give the membership to the
client.  A 6.x or later
server uses another protocol.  flux-pmix does not register the
callback with these servers, so they refuse the construct.
'

. `dirname $0`/sharness.sh

GROUP=${FLUX_BUILD_DIR}/t/src/pmix_group

export FLUX_SHELL_RC_PATH=${FLUX_BUILD_DIR}/t/etc

if ! ${GROUP} --help >/dev/null 2>&1; then
	skip_all='skipping group tests - the client has no PMIx groups'
	test_done
fi
case "$OPENPMIX_SERVER_VERSION" in
4.2.[4-9]*|4.2.[1-9][0-9]*|4.[3-9]*|5.*)
	test_set_prereq GROUP
	;;
esac

test_under_flux 4

# Each member prints a line for each group.  The members of a group must
# print the same line.  check_agree FILE COUNT checks that FILE has
# COUNT lines and one distinct line for each group.
check_agree() {
	test $(wc -l <$1) -eq $2 &&
	test $(cut -d: -f1 $1 | sort -u | wc -l) -eq \
		$(sort -u $1 | wc -l)
}

test_expect_success GROUP 'a group on one shell gets a context ID' '
	run_timeout 30 flux run -N1 -n2 -overbose=2 ${GROUP} \
		>one.out 2>one.err &&
	check_agree one.out 2 &&
	grep -x "grp.0: ctxid=0x100000000 members=0-1" one.out &&
	grep "completed pmix group exchange construct:grp.0:0-1:0:" one.err
'
test_expect_success GROUP 'a group across shells gets a context ID' '
	run_timeout 30 flux run -N2 -n4 -overbose=2 ${GROUP} \
		>two.out 2>two.err &&
	check_agree two.out 4 &&
	grep -x "grp.0: ctxid=0x100000000 members=0-3" two.out &&
	for shell in 0 1; do
		grep "flux-shell\[$shell\].*completed pmix group exchange construct:grp.0:0-3:0: .* PMIX_SUCCESS" two.err &&
		grep "flux-shell\[$shell\].*completed pmix group exchange destruct:grp.0:0-3:0: .* PMIX_SUCCESS" two.err ||
		return 1
	done
'
test_expect_success GROUP 'the leader assigns consecutive context IDs' '
	run_timeout 30 flux run -N2 -n4 ${GROUP} --count=3 >seq.out &&
	check_agree seq.out 12 &&
	grep -x "grp.0: ctxid=0x100000000 members=0-3" seq.out &&
	grep -x "grp.1: ctxid=0x100000001 members=0-3" seq.out &&
	grep -x "grp.2: ctxid=0x100000002 members=0-3" seq.out
'
# With block placement, ranks 2-3 are on shell 1.  Shell 1 leads.
test_expect_success GROUP 'the lowest shell of the members leads' '
	run_timeout 30 flux run -N2 -n4 ${GROUP} --procs=2-3 >lead.out &&
	check_agree lead.out 2 &&
	grep -x "grp.0: ctxid=0x200000000 members=2-3" lead.out
'
# Ranks 0 and 3 are on different shells.  Ranks 1 and 2 take no part,
# so a shell enters the exchange for one of its two ranks.
test_expect_success GROUP 'a group of some ranks of each shell' '
	run_timeout 30 flux run -N2 -n4 ${GROUP} --procs=0,3 >ends.out &&
	check_agree ends.out 2 &&
	grep -x "grp.0: ctxid=0x100000000 members=0,3" ends.out
'
# Four shells with tree fanout 2 give the exchange an interior node.
test_expect_success GROUP 'a group over four shells with k=2' '
	run_timeout 30 flux run -N4 -n8 -o pmix.exchange.k=2 \
		${GROUP} --count=2 >k2.out &&
	check_agree k2.out 16 &&
	grep -x "grp.1: ctxid=0x100000001 members=0-7" k2.out
'
test_expect_success GROUP 'a group of shells 1 and 3 skips shell 2' '
	run_timeout 30 flux run -N4 -n4 -overbose=2 ${GROUP} --procs=1,3 \
		>skip.out 2>skip.err &&
	check_agree skip.out 2 &&
	grep -x "grp.0: ctxid=0x200000000 members=1,3" skip.out &&
	test_must_fail grep "flux-shell\[2\].*pmix group exchange" skip.err
'
# Disjoint groups with the same ID on different shells.  The leaders
# differ, so the context IDs differ.
test_expect_success GROUP 'disjoint groups get different context IDs' '
	{
		run_timeout 30 flux run -N4 -n4 ${GROUP} --procs=0-1 \
			--name=a >a.out &
	} &&
	run_timeout 30 flux run -N4 -n4 ${GROUP} --procs=2-3 --name=b \
		>b.out &&
	wait &&
	grep -x "a.0: ctxid=0x100000000 members=0-1" a.out &&
	grep -x "b.0: ctxid=0x300000000 members=2-3" b.out
'
# One group ID is used again with other members, as Open MPI does when
# MPI_Comm_create_from_group() gets the same string tag for groups with
# the same first member and size.  Shell 2 takes no part in the first
# group, so the tag must not depend on how many times a shell saw the
# ID alone.
test_expect_success GROUP 'a group ID is used again with other members' '
	run_timeout 30 flux run -N3 -n3 -overbose=2 ${GROUP} --same-id \
		--name=x --procs=0-1 --procs=0,2 --count=4 \
		>reuse.out 2>reuse.err &&
	test $(wc -l <reuse.out) -eq 8 &&
	test $(grep -c "^x\.[02]: ctxid=.* members=0-1$" reuse.out) -eq 4 &&
	test $(grep -c "^x\.[13]: ctxid=.* members=0,2$" reuse.out) -eq 4 &&
	grep "flux-shell\[2\].*completed pmix group exchange construct:x:0,2:1:" \
		reuse.err
'
# With block placement, ranks 2-3 are on shell 1.  All members are local,
# so openpmix completes the group itself and tells the host.
test_expect_success GROUP 'a local-only group is acknowledged without an exchange' '
	run_timeout 30 flux run -N2 -n4 -overbose=2 ${GROUP} --procs=2-3 \
		--local-only=0 --no-ctxid >lo.out 2>lo.err &&
	check_agree lo.out 2 &&
	grep -x "grp.0: ctxid=none members=2-3" lo.out &&
	grep "flux-shell\[1\].*pmix group construct grp.0 is local" lo.err &&
	test_must_fail grep "pmix group exchange" lo.err
'
test_expect_success GROUP 'a local-only group that asks for a context ID gets one' '
	run_timeout 30 flux run -N2 -n4 ${GROUP} --procs=2-3 \
		--local-only=0 >lo2.out &&
	check_agree lo2.out 2 &&
	grep -x "grp.0: ctxid=0x200000000 members=2-3" lo2.out
'
# The local group and the exchanged group have the same leader, shell 0.
test_expect_success GROUP 'local and exchanged groups never share a context ID' '
	run_timeout 30 flux run -N2 -n4 ${GROUP} --procs=0-1 --procs=0-3 \
		--local-only=0 --count=2 >lo3.out &&
	grep -x "grp.0: ctxid=0x100000000 members=0-1" lo3.out &&
	grep -x "grp.1: ctxid=0x100000001 members=0-3" lo3.out
'
test_expect_success GROUP 'group info is accepted' '
	run_timeout 30 flux run -N2 -n4 ${GROUP} --info --count=2 >info.out &&
	check_agree info.out 8
'
# openpmix 4.2 and 5.0 clients store group info without its qualifier,
# so a qualified get of it fails, under PRRTE too.  Run it only to see
# that it does not hang.
test_expect_success GROUP 'a qualified get of group info does not hang' '
	test_might_fail run_timeout 30 flux run -N2 -n4 \
		${GROUP} --info --check-info
'
test_expect_success GROUP 'a member outside the job is refused' '
	run_timeout 30 flux run -N1 -n2 ${GROUP} --procs=0-2 \
		--expect-status=PMIX_ERR_BAD_PARAM >outside.out 2>outside.err &&
	grep -x "grp.0: PMIX_ERR_BAD_PARAM" outside.out &&
	grep "group grp.0 names rank 2, which is not in the job" outside.err
'
test_expect_success !GROUP 'a server without group support refuses a construct' '
	run_timeout 30 flux run -N1 -n2 ${GROUP} \
		--expect-status=PMIX_ERR_NOT_SUPPORTED >refuse.out &&
	grep -x "grp.0: PMIX_ERR_NOT_SUPPORTED" refuse.out
'

test_done
