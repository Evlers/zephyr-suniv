zephyr_library_amend()
zephyr_library_sources(spi_suniv.c)

# spi_context is private to the in-tree SPI drivers, not a public header.
zephyr_library_include_directories(${ZEPHYR_BASE}/drivers/spi)
