AM_CFLAGS = \
	$(WARNING_CFLAGS) \
	$(CODE_COVERAGE_CFLAGS)

AM_LDFLAGS = \
	$(CODE_COVERAGE_LIBS)

AM_CPPFLAGS = \
	-I$(top_srcdir) \
	$(FLUX_OPTPARSE_CFLAGS) \
	$(FLUX_IDSET_CFLAGS) \
	$(MPI_CFLAGS) \
	$(PMIX_CLIENT_CFLAGS)
	$(HWLOC_CFLAGS)

check_PROGRAMS = \
	barrier \
	dmodex \
	bizcard \
	hnameput \
	version \
	getkey \
	abort \
	notify \
	event \
	pmixlog \
	requests \
	query \
	alloc \
	pmix_group \
	topo \
	mpi_version

if HAVE_MPI
check_PROGRAMS += \
	mpi_hello \
	mpi_abort \
	mpi_pingpong \
	mpi_sessions
endif

check_LTLIBRARIES = libtestutil.la

libtestutil_la_SOURCES = \
	log.c \
	log.h \
	monotime.c \
	monotime.h

test_ldadd = \
	$(builddir)/libtestutil.la \
	$(top_builddir)/src/common/libutil/libutil.la \
	$(FLUX_OPTPARSE_LIBS) \
	$(FLUX_IDSET_LIBS) \
	$(MPI_LIBS) \
	$(PMIX_CLIENT_LIBS)

barrier_SOURCES = barrier.c
barrier_LDADD = $(test_ldadd)

dmodex_SOURCES = dmodex.c
dmodex_LDADD = $(test_ldadd)

bizcard_SOURCES = bizcard.c
bizcard_LDADD = $(test_ldadd)

hnameput_SOURCES = hnameput.c
hnameput_LDADD = $(test_ldadd)

version_SOURCES = version.c
version_LDADD = $(test_ldadd)

getkey_SOURCES = getkey.c
getkey_LDADD = $(test_ldadd)

abort_SOURCES = abort.c
abort_LDADD = $(test_ldadd)

notify_SOURCES = notify.c
notify_LDADD = $(test_ldadd)

event_SOURCES = event.c
event_LDADD = $(test_ldadd)

pmixlog_SOURCES = pmixlog.c
pmixlog_LDADD = $(test_ldadd)

requests_SOURCES = requests.c
requests_LDADD = $(test_ldadd)

query_SOURCES = query.c
query_LDADD = $(test_ldadd)

alloc_SOURCES = alloc.c
alloc_LDADD = $(test_ldadd)

pmix_group_SOURCES = pmix_group.c
pmix_group_LDADD = $(test_ldadd)

topo_SOURCES = topo.c
topo_LDADD = $(test_ldadd) $(HWLOC_LIBS)

mpi_hello_SOURCES = mpi_hello.c
mpi_hello_LDADD = $(test_ldadd)

mpi_version_SOURCES = mpi_version.c
mpi_version_LDADD = $(test_ldadd)

mpi_sessions_SOURCES = mpi_sessions.c
mpi_sessions_LDADD = $(test_ldadd)

mpi_abort_SOURCES = mpi_abort.c
mpi_abort_LDADD = $(test_ldadd)

mpi_pingpong_SOURCES = mpi_pingpong.c
mpi_pingpong_LDADD = $(test_ldadd)
