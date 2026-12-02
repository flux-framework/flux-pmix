#!/bin/sh

test_description='Exercise the server query callback

PMIx_Query_info (Standard 7.1) asks the server for a list of keys.
The server answers what it can and hands the rest to the host
(17.3.18).  This tests the keys that the host answers from what it knows
about the job, and what it does with other keys.
'

. `dirname $0`/sharness.sh

QUERY=${FLUX_BUILD_DIR}/t/src/query

export FLUX_SHELL_RC_PATH=${FLUX_BUILD_DIR}/t/etc

test_under_flux 2

# The host does not answer pmix.qry.qlst, the list of queues, and
# pmix.qry.auths.
test_expect_success '1n1p query of an unknown key reaches the host' '
	run_timeout 30 flux run -N1 -n1 -overbose=2 \
		${QUERY} --expect=PMIX_ERR_NOT_FOUND \
		pmix.qry.qlst 2>unknown.err &&
	grep "query_upcall" unknown.err &&
	grep "pmix.qry.qlst not found" unknown.err
'

test_expect_success '2n2p query of an unknown key fails on each rank' '
	run_timeout 30 flux run -N2 -n2 \
		${QUERY} --expect=PMIX_ERR_NOT_FOUND \
		pmix.qry.qlst 2>unknown2.err &&
	test $(grep -c "PMIx_Query_info:" unknown2.err) -eq 2
'

test_expect_success '1n1p query of two unknown keys is one upcall' '
	run_timeout 30 flux run -N1 -n1 -overbose=2 \
		${QUERY} --expect=PMIX_ERR_NOT_FOUND \
		pmix.qry.qlst pmix.qry.auths 2>two.err &&
	test $(grep -c "pmix server query_upcall" two.err) -eq 1 &&
	grep "pmix.qry.qlst not found" two.err &&
	grep "pmix.qry.auths not found" two.err
'

# A reserved key with no PMIX_PROCID qualifier is one the client does
# not resolve either, so it reaches the host like any other.
test_expect_success '1n1p query of a reserved key without a target reaches the host' '
	run_timeout 30 flux run -N1 -n1 -overbose=2 \
		${QUERY} --expect=PMIX_ERR_NOT_FOUND \
		pmix.job.size 2>notarget.err &&
	grep "pmix.job.size not found" notarget.err
'

test_expect_success '2n2p query of the namespaces' '
	run_timeout 30 flux run -N2 -n2 ${QUERY} pmix.qry.ns >ns.out &&
	flux job last >jobid &&
	test $(grep -c "^pmix.qry.ns=" ns.out) -eq 2 &&
	test $(sort -u ns.out | wc -l) -eq 1 &&
	flux job id --to=dec $(sed "s/.*=//" ns.out | head -1) >id1 &&
	flux job id --to=dec $(cat jobid) >id2 &&
	test_cmp id1 id2
'
test_expect_success '1n2p query of the namespace info' '
	run_timeout 30 flux run -N1 -n2 ${QUERY} --rank=0 pmix.qry.nsinfo \
		>nsinfo.out &&
	grep "pmix.job.size=2" nsinfo.out &&
	grep "pmix.cmd.line=.*query --rank=0 pmix.qry.nsinfo" nsinfo.out
'
test_expect_success '2n4p query of the local tasks' '
	run_timeout 30 flux run -N2 -n4 \
		${QUERY} --rank=2 --nspace=. pmix.qry.lptable >local.out &&
	test $(grep -c "pmix.qry.lptable: rank=" local.out) -eq 2 &&
	grep "rank=2 .*pid=[1-9][0-9]* state=5" local.out &&
	grep "rank=3 " local.out
'
# All ranks do the query.  A shell whose tasks are done cannot answer, and
# the tasks are then in the table with pid=0 state=20 (terminated).
test_expect_success '2n4p query of all tasks' '
	run_timeout 30 flux run -N2 -n4 \
		${QUERY} --nspace=. pmix.qry.ptable >all.out &&
	test $(grep -c "pmix.qry.ptable: rank=" all.out) -eq 16 &&
	for i in 0 1 2 3; do
		grep "rank=$i host=$(hostname) exe=.*pid=[1-9][0-9]* state=5" \
			all.out || return 1
	done
'
test_expect_success '2n4p query of all tasks when a shell has exited' '
	cat >late.sh <<-EOT &&
	#!/bin/sh
	test \$FLUX_TASK_RANK -ge 2 && exit 0
	sleep 2
	exec ${QUERY} --rank=1 --nspace=. pmix.qry.ptable
	EOT
	chmod +x late.sh &&
	run_timeout 30 flux run -N2 -n4 ./late.sh >late.out &&
	grep "rank=1 .*state=5" late.out &&
	grep "rank=2 .*pid=0 state=20" late.out &&
	grep "rank=3 .*pid=0 state=20" late.out
'
test_expect_success 'query with the name of another job is not found' '
	run_timeout 30 flux run -N1 -n1 \
		${QUERY} --expect=PMIX_ERR_NOT_FOUND --nspace=foo pmix.qry.lptable
'
test_expect_success 'query of the time that remains' '
	run_timeout 30 flux run -N1 -n1 -t 10m ${QUERY} pmix.time.remaining \
		>time.out &&
	remain=$(sed -n "s/pmix.time.remaining=//p" time.out) &&
	test $remain -gt 500 -a $remain -le 600 &&
	run_timeout 30 flux run -N1 -n1 \
		${QUERY} --expect=PMIX_ERR_NOT_FOUND pmix.time.remaining
'
# More than 2^32 seconds is too much for the uint32_t value of the key.
# A scheduler can write such an expiration for a job with no time limit.
test_expect_success 'a time limit too large for the key is not found' '
	run_timeout 30 flux run -N1 -n1 -t 54750d \
		${QUERY} --expect=PMIX_ERR_NOT_FOUND pmix.time.remaining
'
test_expect_success 'query of the supported keys' '
	run_timeout 30 flux run -N1 -n1 ${QUERY} pmix.qry.keys >keys.out &&
	grep "pmix.qry.ptable" keys.out
'

test_done
