# SPDX-License-Identifier: Apache-2.0

# Peripheral drivers for the Allwinner suniv (F1C100s / F1C200s) platform.
#
# Each driver is compiled only when its Kconfig symbol is enabled, and the
# matching devicetree binding lives under dts/bindings/.
#
# The class subdirectories mirror the upstream drivers/ layout so that each
# driver can amend the matching Zephyr driver library instead of adding its
# sources to the main zephyr library.

add_subdirectory_ifdef(CONFIG_GPIO_SUNIV gpio)
add_subdirectory_ifdef(CONFIG_PINCTRL_SUNIV pinctrl)
add_subdirectory_ifdef(CONFIG_CLOCK_CONTROL_SUNIV clock_control)
add_subdirectory_ifdef(CONFIG_RESET_SUNIV reset)
add_subdirectory_ifdef(CONFIG_BOOT_MAILBOX_SUNIV misc)
add_subdirectory_ifdef(CONFIG_I2C_SUNIV i2c)
add_subdirectory_ifdef(CONFIG_CIR_SUNIV input)
add_subdirectory_ifdef(CONFIG_ADC_SUNIV_LRADC adc)
add_subdirectory_ifdef(CONFIG_TIMER_SUNIV timer)
add_subdirectory_ifdef(CONFIG_COUNTER_SUNIV counter)
add_subdirectory_ifdef(CONFIG_DMA_SUNIV dma)
add_subdirectory_ifdef(CONFIG_SPI_SUNIV spi)
add_subdirectory_ifdef(CONFIG_SDHC_SUNIV sdhc)
add_subdirectory_ifdef(CONFIG_PWM_SUNIV pwm)
add_subdirectory_ifdef(CONFIG_DISPLAY_SUNIV display)
add_subdirectory_ifdef(CONFIG_CODEC_SUNIV audio)
add_subdirectory_ifdef(CONFIG_WDT_SUNIV watchdog)
add_subdirectory_ifdef(CONFIG_UDC_MUSB_SUNIV usb/udc)
add_subdirectory_ifdef(CONFIG_UHC_MUSB_SUNIV usb/uhc)
add_subdirectory_ifdef(CONFIG_USB_PHY_SUNIV usb/phy)
add_subdirectory(video)
