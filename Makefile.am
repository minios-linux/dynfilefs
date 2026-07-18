# -*- Makefile -*-

AM_CPPFLAGS            = ${regular_CPPFLAGS}
AM_CFLAGS              = $(regular_CFLAGS) $(libfuse_CFLAGS)

sbin_PROGRAMS          = dynblk
dynblk_SOURCES         = dynblk.c
dynblk_LDADD           = -lfuse -lpthread -lrt -ldl

EXTRA_DIST             = \
	LICENSE \
	README.md \
	autogen.sh \
	tests/fuse.h \
	tests/test_dynblk.c \
	tests/run.sh \
	debian/changelog \
	debian/control \
	debian/copyright \
	debian/dynblk.8 \
	debian/links \
	debian/manpages \
	debian/mount.dynblk.8 \
	debian/rules \
	debian/source/format \
	buildroot/0001-libfuse-enable-static-build.patch \
	buildroot/Config.in \
	buildroot/README.md \
	buildroot/configs/dynblk_defconfig \
	buildroot/external.desc \
	buildroot/external.mk \
	buildroot/package/dynblk/Config.in \
	buildroot/package/dynblk/dynblk.mk

check-local:
	$(srcdir)/tests/run.sh

install-exec-hook:
	ln -sf dynblk $(DESTDIR)$(sbindir)/dynfilefs
	ln -sf dynblk $(DESTDIR)$(sbindir)/mount.dynblk
	ln -sf dynblk $(DESTDIR)$(sbindir)/mount.dynfilefs
