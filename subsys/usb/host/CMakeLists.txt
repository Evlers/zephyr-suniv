zephyr_library()
zephyr_library_include_directories(${ZEPHYR_BASE}/subsys/usb/host)
zephyr_library_sources_ifdef(CONFIG_USBH_MSC_CLASS usbh_msc.c)
