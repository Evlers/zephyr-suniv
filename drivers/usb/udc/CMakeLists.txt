# SPDX-License-Identifier: Apache-2.0

zephyr_library_amend()
zephyr_library_sources(
	udc_musb_suniv.c
	udc_musb_suniv_ep.c
	udc_musb_suniv_ep0.c
)

zephyr_library_sources_ifdef(CONFIG_UDC_MUSB_SUNIV_DMA udc_musb_suniv_dma.c)

# udc_common.h is private to the in-tree UDC drivers, not a public header.
zephyr_library_include_directories(${ZEPHYR_BASE}/drivers/usb/udc)
