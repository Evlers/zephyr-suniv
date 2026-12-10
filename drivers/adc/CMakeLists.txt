# SPDX-License-Identifier: Apache-2.0

zephyr_library_amend()
# adc_context.h is a private ADC helper shared by the upstream ADC drivers.
zephyr_library_include_directories(${ZEPHYR_BASE}/drivers/adc)
zephyr_library_sources(adc_lradc_suniv.c)
