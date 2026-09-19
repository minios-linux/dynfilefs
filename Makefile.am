# -*- Makefile -*-

AM_CPPFLAGS            = ${regular_CPPFLAGS}
AM_CFLAGS              = $(regular_CFLAGS) $(libfuse_CFLAGS)

sbin_PROGRAMS          = dynfilefs
dynfilefs_SOURCES         = dynfilefs.c
dynfilefs_LDADD           = -lfuse -lpthread -lrt -ldl

EXTRA_DIST             = \
	LICENSE \
	README.md \
	autogen.sh \
	tests/fuse.h \
	tests/fuse-reclaim.py \
	tests/backing-reclaim.py \
	tests/test_dynfilefs.c \
	tests/run.sh \
	tests/metadata.sh \
	debian/changelog \
	debian/control \
	debian/copyright \
	debian/dynfilefs.8 \
	debian/manpages \
	debian/mount.dynfilefs.8 \
	debian/rules \
	debian/source/format \
	buildroot/0001-libfuse-enable-static-build.patch \
	buildroot/Config.in \
	buildroot/README.md \
	buildroot/configs/dynfilefs_defconfig \
	buildroot/external.desc \
	buildroot/external.mk \
	buildroot/package/dynfilefs/Config.in \
	buildroot/package/dynfilefs/dynfilefs.mk

check-local:
	$(srcdir)/tests/run.sh

install-exec-hook:
	ln -sf dynfilefs $(DESTDIR)$(sbindir)/mount.dynfilefs
