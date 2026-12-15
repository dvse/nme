## Process this file with automake to produce Makefile.in
# Makefile.am for The Machine Emulator host/plan9:

AUTOMAKE_OPTIONS = 1.4 gnu

if HAVE_PLAN9
pkglib_LTLIBRARIES = @PACKAGE@_host_plan9.la
endif
@PACKAGE@_host_plan9_la_SOURCES = plan9-display.c plan9-fs.c plan9-impl.h
@PACKAGE@_host_plan9_la_LIBADD = $(@PACKAGE@_LIBS)

include $(top_srcdir)/modules.mk
