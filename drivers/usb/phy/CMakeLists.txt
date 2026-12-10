# SPDX-License-Identifier: Apache-2.0

# Upstream Zephyr has no drivers/usb/phy library, so create one instead of
# amending it.
zephyr_library()
zephyr_library_sources(usb_phy_suniv.c)
