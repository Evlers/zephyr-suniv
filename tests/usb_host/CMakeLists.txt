# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(suniv_usb_host)

set(uhc_dir ${CMAKE_CURRENT_SOURCE_DIR}/../../drivers/usb/uhc)
target_include_directories(app PRIVATE
	${uhc_dir}
	${ZEPHYR_BASE}/drivers/usb/uhc
	${ZEPHYR_BASE}/subsys/usb/host
)
# The test device supplies RAM-backed registers in place of a suniv DT node.
target_compile_definitions(app PRIVATE
	CONFIG_UHC_MUSB_SUNIV_STACK_SIZE=4096
	CONFIG_UHC_MUSB_SUNIV_FIFO_RAM_SIZE=2048
)
target_sources(app PRIVATE src/main.c ${uhc_dir}/uhc_musb_suniv_transfer.c)
