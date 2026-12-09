AM_CFLAGS = \
	$(WARNING_CFLAGS) \
	$(CODE_COVERAGE_CFLAGS)
AM_LDFLAGS = \
	$(CODE_COVERAGE_LIBS)
AM_CPPFLAGS = \
	-I$(top_srcdir) \
	-DFLUX_SHELL_PLUGIN_NAME=\"pmix\" \
	-DABS_TOP_BUILDDIR=\"$(abs_top_builddir)\" \
	-DPMIX_CAPTURE_SHIM=\"$(pmix_libexecdir)/pmix-capture.so\" \
	-DPMIX_CAPTURE_SHIM_INTREE=\"$(abs_top_builddir)/src/capture/.libs/pmix-capture.so\"


shell_plugin_LTLIBRARIES = \
	pmix.la

pmix_la_SOURCES = \
	main.c \
	infovec.h \
	infovec.c \
	maps.h \
	maps.c \
	codec.h \
	codec.c \
	interthread.h \
	interthread.c \
	fence.h \
	fence.c \
	jobdict.h \
	jobdict.c \
	abort.h \
	abort.c \
	notify.h \
	notify.c \
	dmodex.h \
	dmodex.c \
	group.h \
	group.c \
	query.h \
	query.c \
	alloc.h \
	alloc.c \
	capture.h \
	capture.c \
	log.h \
	log.c \
	topo.h \
	topo.c
pmix_la_CPPFLAGS = \
	$(AM_CPPFLAGS) \
	$(FLUX_CORE_CFLAGS) \
	$(FLUX_IDSET_CFLAGS) \
	$(FLUX_HOSTLIST_CFLAGS) \
	$(FLUX_TASKMAP_CFLAGS) \
	$(PMIX_CFLAGS) \
	$(HWLOC_CFLAGS) \
	$(JANSSON_CFLAGS)
pmix_la_LIBADD = \
	$(top_builddir)/src/common/libpcapng/libpcapng.la \
	$(FLUX_CORE_LIBS) \
	$(PMIX_LIBS) \
	$(HWLOC_LIBS) \
	$(FLUX_IDSET_LIBS) \
	$(FLUX_HOSTLIST_LIBS) \
	$(FLUX_TASKMAP_LIBS) \
	$(JANSSON_LIBS) \
	$(top_builddir)/src/common/libccan/libccan.la \
	$(top_builddir)/src/common/libutil/libutil.la
pmix_la_LDFLAGS = \
	$(AM_LDFLAGS) \
	$(fluxplugin_ldflags) \
	-module

TESTS = \
	test_infovec.t \
	test_codec.t

test_ldadd = \
	$(top_builddir)/src/common/libtap/libtap.la \
	$(top_builddir)/src/common/libccan/libccan.la \
	$(top_builddir)/src/common/libutil/libutil.la

test_ldflags = \
	-no-install

test_cppflags = \
	-I$(top_srcdir)/src/common/libtap \
	$(AM_CPPFLAGS)

check_PROGRAMS = $(TESTS)

test_infovec_t_SOURCES = \
	infovec.c \
	infovec.h \
	test/infovec.c
test_infovec_t_CPPFLAGS = \
	$(PMIX_CFLAGS) \
	$(FLUX_IDSET_CFLAGS) \
	$(test_cppflags)
test_infovec_t_LDADD = \
	$(test_ldadd) \
	$(FLUX_IDSET_LIBS)
test_infovec_t_LDFLAGS = \
	$(test_ldflags)

test_codec_t_SOURCES = \
	codec.c \
	codec.h \
	test/codec.c
test_codec_t_CPPFLAGS = \
	$(PMIX_CFLAGS) \
	$(JANSSON_CFLAGS) \
	$(test_cppflags)
test_codec_t_LDADD = \
	$(test_ldadd) \
	$(JANSSON_LIBS)
test_codec_t_LDFLAGS = \
	$(test_ldflags)
