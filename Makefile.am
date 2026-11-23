# -*- Makefile -*-

AM_CPPFLAGS            = ${regular_CPPFLAGS}
AM_CFLAGS              = $(regular_CFLAGS) $(libfuse_CFLAGS)

sbin_PROGRAMS          = dynfilefs
dynfilefs_SOURCES      = dynfilefs.c durable.c durable.h storage.c storage.h format.c format.h bitmap.c bitmap.h journal.c journal.h migration.c info.c freeze.c freeze.h report.c report.h reclaim.c reclaim.h

dynfilefs_LDADD        = $(libfuse_LIBS) -lpthread -lrt -ldl

install-exec-hook:
	ln -sf dynfilefs $(DESTDIR)$(sbindir)/mount.dynfilefs

EXTRA_DIST = benchmarks/compare500.py benchmarks/format500-604/README.md \
    benchmarks/format500-604/results.json benchmarks/format500-604/no-auto-snapshots.json \
    benchmarks/format500-604/provenance.json README.minios.md debian/changelog debian/control \
    debian/README.source debian/copyright debian/docs debian/dynfilefs.8 debian/manpages \
    debian/mount.dynfilefs.8 debian/rules debian/source/format \
    debian/source/include-binaries debian/source/options \
    tests/minios-check.py tests/bitmap.c tests/cache.c tests/freeze.c tests/io.c \
    tests/journal.c tests/lock.c tests/powerloss.c tests/snapshots.c \
    tests/info.py tests/integration.py tests/pivot-root.py tests/powerloss.py tests/snapshots.py \
    tests/fixtures/README.md tests/fixtures/dynfilefs400.c \
    tests/reclaim.c tests/reclaim-integration.py \
    tests/upgrade.c tests/upgrade-integration.py tests/relocation.c \
    static/build.sh

check-local:
	python3 $(srcdir)/tests/minios-check.py --binary ./dynfilefs
