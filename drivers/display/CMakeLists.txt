# SPDX-License-Identifier: Apache-2.0

zephyr_library_amend()
zephyr_library_sources(
  display_suniv.c
  display_suniv_be.c
  display_suniv_tcon.c
  display_suniv_fb.c
  display_suniv_scale.c
)
zephyr_library_sources_ifdef(CONFIG_DISPLAY_SUNIV_FE display_suniv_fe.c)
zephyr_library_sources_ifdef(CONFIG_DISPLAY_SUNIV_BACKLIGHT backlight_suniv_pwm.c)
