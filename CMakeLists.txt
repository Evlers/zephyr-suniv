# SPDX-License-Identifier: Apache-2.0

# Out-of-tree Allwinner suniv (F1C100s / F1C200s) Zephyr module.
#
# SoC, board and devicetree roots are discovered through zephyr/module.yml;
# this file pulls in the DT binding headers and peripheral drivers.

zephyr_include_directories(include)

add_subdirectory(drivers)
add_subdirectory(subsys)
