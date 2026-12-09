#!/bin/sh

test_description='Exercise event notification

The shell logs the events that reach its default handler.  It relays
an event with a range wider than the node to the other shells in the
range, which deliver it to their local clients.
'

. `dirname $0`/sharness.sh

NOTIFY=${FLUX_BUILD_DIR}/t/src/notify
EVENT=${FLUX_BUILD_DIR}/t/src/event

export FLUX_SHELL_RC_PATH=${FLUX_BUILD_DIR}/t/etc

test_under_flux 4

# N.B. if these tests start hanging, perhaps openpmix has caught up
# with the spec (see comment in plugin notify.c)
test_expect_success '1n1p event notify triggers warning on stderr' '
	run_timeout 30 flux run \
		${NOTIFY} --status=69 2>warn.err &&
	grep event-status=69 warn.err
'

test_expect_success '1n1p event notify with message works' '
	run_timeout 30 flux run \
		${NOTIFY} --status=69 --message="lorem ipsum" 2>message.err &&
	grep "lorem ipsum" message.err
'

# check_got FILE RANK:N...
# Check that each RANK got the event N times, and that no other rank
# printed a line.
check_got() {
	file=$1; shift
	test $(wc -l <$file) -eq $# || return 1
	for want; do
		rank=${want%%:*}
		n=${want#*:}
		grep -q "^$rank: got $n\( \|$\)" $file || return 1
	done
}

# With block placement, ranks 0-1 are on shell 0 and ranks 2-3 on shell 1.
test_expect_success '2n4p namespace event reaches the ranks on both nodes' '
	run_timeout 30 flux run -N2 -n4 ${EVENT} --range=namespace >ns.out &&
	check_got ns.out 1:1 2:1 3:1 &&
	test $(grep -c "from 0$" ns.out) -eq 3
'
test_expect_success '2n4p namespace event from the second node' '
	run_timeout 30 flux run -N2 -n4 ${EVENT} --sender=3 \
		--range=namespace >ns3.out &&
	check_got ns3.out 0:1 1:1 2:1 &&
	test $(grep -c "from 3$" ns3.out) -eq 3
'
for range in session global undef; do
	test_expect_success "2n4p $range event reaches the job" "
		run_timeout 30 flux run -N2 -n4 \${EVENT} --range=$range \
			>$range.out &&
		check_got $range.out 1:1 2:1 3:1
	"
done
test_expect_success '2n4p local event stays on the node' '
	run_timeout 30 flux run -N2 -n4 ${EVENT} --range=local >local.out &&
	check_got local.out 1:1 2:0 3:0
'
test_expect_success '2n4p custom event reaches only its targets' '
	run_timeout 30 flux run -N2 -n4 ${EVENT} --range=custom \
		--targets=3 >custom.out &&
	check_got custom.out 1:0 2:0 3:1
'
test_expect_success '2n4p custom event with the wildcard rank reaches the job' '
	run_timeout 30 flux run -N2 -n4 ${EVENT} --range=custom \
		--targets=all >wild.out &&
	check_got wild.out 1:1 2:1 3:1
'
test_expect_success '2n4p custom event with one proc not in an array' '
	run_timeout 30 flux run -N2 -n4 ${EVENT} --range=custom \
		--targets=3 --single >single.out &&
	check_got single.out 1:0 2:0 3:1
'
# A proc of another job and a rank that is not in the job are skipped.
# Another info key next to the range does not matter.
test_expect_success '2n4p custom event skips procs that are not in the job' '
	run_timeout 30 flux run -N2 -n4 ${EVENT} --range=custom \
		--targets=2,7 --foreign --message="lorem ipsum" >foreign.out &&
	check_got foreign.out 1:0 2:1 3:0
'
# The shell cannot read the range, so it sends the event to no shell.
# openpmix 7.0 refuses the event already, in the client or the server.
test_expect_success '2n4p custom event with a range of the wrong type' '
	run_timeout 30 flux run -N2 -n4 ${EVENT} --range=custom \
		--targets=3 --bad-range >bad.out &&
	grep -x "2: got 0" bad.out &&
	grep -x "3: got 0" bad.out
'
test_expect_success '3n3p custom event skips a shell with no target' '
	run_timeout 30 flux run -N3 -n3 -overbose=2 ${EVENT} --range=custom \
		--targets=2 >skip.out 2>skip.err &&
	check_got skip.out 1:0 2:1 &&
	grep "relayed event .* range custom to 1 other shells" skip.err &&
	test_must_fail grep "flux-shell\[1\].*delivering event .* range custom" \
		skip.err
'
test_expect_success '2n4p proc-local event reaches no other rank' '
	run_timeout 30 flux run -N2 -n4 ${EVENT} --range=proc-local \
		>proclocal.out &&
	check_got proclocal.out 1:0 2:0 3:0
'
test_expect_success '4n4p namespace event reaches every node once' '
	run_timeout 30 flux run -N4 -n4 -overbose=2 ${EVENT} \
		--range=namespace >four.out 2>four.err &&
	check_got four.out 1:1 2:1 3:1 &&
	grep "relayed event .* range namespace to 3 other shells" four.err &&
	for shell in 1 2 3; do
		grep "flux-shell\[$shell\].*delivering event .* from .*\.0" \
			four.err || return 1
	done
'
# Each shell's default handler sees the event.  Only the shell of the
# source logs it.
test_expect_success 'a relayed event is logged by the source shell only' '
	run_timeout 30 flux run -N2 -n2 ${EVENT} --range=namespace \
		>log.out 2>log.err &&
	check_got log.out 1:1 &&
	grep "flux-shell\[0\].*notify source=.*\.0 event-status=" log.err &&
	test_must_fail grep "flux-shell\[1\].*notify source=" log.err
'

test_done
