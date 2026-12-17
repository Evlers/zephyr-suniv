# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(suniv_usb_device)

set(udc_dir ${CMAKE_CURRENT_SOURCE_DIR}/../../drivers/usb/udc)
target_include_directories(app PRIVATE ${udc_dir} ${ZEPHYR_BASE}/drivers/usb/udc)
target_compile_definitions(app PRIVATE
	CONFIG_UDC_MUSB_SUNIV_FIFO_RAM_SIZE=2048
	CONFIG_UDC_MUSB_SUNIV_LOG_LEVEL=0
)
if(SUNIV_TEST_DPB STREQUAL "IN" OR SUNIV_TEST_DPB STREQUAL "OUT")
    target_compile_definitions(app PRIVATE CONFIG_UDC_MUSB_SUNIV_BULK_${SUNIV_TEST_DPB}_DPB=1)
endif()
target_sources(app PRIVATE src/main.c
	${udc_dir}/udc_musb_suniv_ep.c
	${udc_dir}/udc_musb_suniv_ep0.c
)
if(CONFIG_DMA)
    target_compile_definitions(app PRIVATE
        CONFIG_UDC_MUSB_SUNIV_DMA=1
        CONFIG_UDC_MUSB_SUNIV_DMA_OUT=1
    )
    target_sources(app PRIVATE ${udc_dir}/udc_musb_suniv_dma.c)
endif()
