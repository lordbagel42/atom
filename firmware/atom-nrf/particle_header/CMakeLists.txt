zephyr_library()
zephyr_library_sources(../src/particle/module_info.c)
zephyr_include_directories(../src/particle)
zephyr_linker_sources(ROM_START SORT_KEY 0x1particle ../src/particle/module_info.ld)
