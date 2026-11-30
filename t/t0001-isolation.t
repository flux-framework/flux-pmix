#!/bin/sh

test_description='Check that jobs use the flux-pmix in this tree

An installed flux-pmix would be loaded by the system shell initrc,
along with the openpmix it links, so test_under_flux replaces that
initrc with t/shell/initrc.lua, and the upmi plugin search path is set
to the tree for the same reason.  Check that both took, so that a
failure here, not puzzling ones later, says when they have not.'

. `dirname $0`/sharness.sh

export FLUX_SHELL_RC_PATH=${FLUX_BUILD_DIR}/t/etc

test_under_flux 1

test_expect_success 'the testsuite initrc is the job shell initrc' '
	test "$(flux getattr conf.shell_initrc)" = "$FLUX_TEST_SHELL_INITRC"
'
# PMIx_server_setup_fork() gives each task the server library version.
test_expect_success 'the server runs on the openpmix this tree is built with' '
	run_timeout 30 flux run printenv PMIX_VERSION >server.version &&
	test "$(cat server.version)" = "$OPENPMIX_SERVER_VERSION"
'
test_expect_success 'the shell loads exactly one pmix shell plugin' '
	run_timeout 30 flux run -o verbose=2 true 2>verbose.err &&
	test $(grep -c "server outsourced to" verbose.err) -eq 1
'

# The client side: libupmi loads its pmix plugin from
# FLUX_PMI_CLIENT_SEARCHPATH, set by 01-setup.sh.  Ask the loader which
# file it opened, since flux pmi does not say.
UPMI_PLUGIN=${FLUX_BUILD_DIR}/src/upmi/.libs/pmix.so
test_expect_success 'flux pmi loads the upmi plugin in this tree' '
	run_timeout 30 flux run -o pmi=pmix env LD_DEBUG=files \
		flux pmi --method=pmix barrier 2>ld.out &&
	grep "file=$UPMI_PLUGIN " ld.out &&
	test_must_fail grep "upmi/plugins/pmix.so" ld.out
'

# All openpmix libraries have the soname libpmix.so.2.  Thus, the
# plugin finds the client openpmix with the RUNPATH from the link, or
# in the system directories.  Make sure that the loader found the
# library under the client prefix from configure.  This prefix can be
# different from the server prefix.
#
# Use the loader trace from the previous test.  Do not use ldd on a
# test program.  In a build tree, the program can be a libtool wrapper
# script, and ldd shows only what the loader would load.
#
# The loader can give a path through a symbolic link.  For example, on
# EL it gives /lib64/libpmix.so.2 for a client prefix of /usr, because
# /lib64 is a link to /usr/lib64.  Thus, compare the real paths.
test_expect_success 'the upmi plugin loads the client openpmix' '
	sed -n "s/.*calling init: \([^ ]*\/libpmix\.so\.2\).*/\1/p" \
		ld.out >libpmix.out &&
	test $(wc -l <libpmix.out) -eq 1 &&
	lib=$(readlink -f $(cat libpmix.out)) &&
	prefix=$(readlink -f "$OPENPMIX_CLIENT_PREFIX") &&
	echo "loaded $lib, client prefix $prefix" &&
	case "$lib" in "$prefix"/*) ;; *) false ;; esac
'

test_done
