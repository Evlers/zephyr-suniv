# SPDX-License-Identifier: Apache-2.0

zephyr_library()
zephyr_library_sources(uhc_musb_suniv.c uhc_musb_suniv_transfer.c)
zephyr_library_include_directories(${ZEPHYR_BASE}/drivers/usb/uhc)
