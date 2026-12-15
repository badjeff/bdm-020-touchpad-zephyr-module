# Copyright (c) 2024 badjeff
# SPDX-License-Identifier: MIT

zephyr_library_amend()

zephyr_library_sources_ifdef(CONFIG_INPUT_MICROCHIP_MAXTOUCH input_maxtouch.c)
