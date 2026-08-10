################################################################################
#
# dynblk
#
################################################################################

DYNBLK_VERSION = 4.5.1
DYNBLK_SITE = $(BR2_EXTERNAL_DYNBLK_PATH)/..
DYNBLK_SITE_METHOD = local
DYNBLK_LICENSE = GPL-2.0+
DYNBLK_LICENSE_FILES = LICENSE
DYNBLK_DEPENDENCIES = libfuse
DYNBLK_AUTORECONF = YES
DYNBLK_CONF_ENV = LDFLAGS="$(TARGET_LDFLAGS) -static"

$(eval $(autotools-package))
