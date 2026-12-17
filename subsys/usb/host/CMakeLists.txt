# SPDX-License-Identifier: Apache-2.0

# The MSC class is the only source in this host subsystem, so the library is
# created only when the class is enabled.  An unconditional zephyr_library()
# leaves an empty library behind and CMake warns that no sources were given.

if(CONFIG_USBH_MSC_CLASS)
  zephyr_library()
  zephyr_library_include_directories(${ZEPHYR_BASE}/subsys/usb/host)
  zephyr_library_sources(usbh_msc.c)
  zephyr_library_sources_ifdef(CONFIG_USBH_MSC_DISK usbh_msc_disk.c)
endif()
