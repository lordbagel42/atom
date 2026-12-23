/*
 * Matter settings for Atom. Atom's Thread link uses Zephyr sockets, so
 * Matter does too, and wakes its event loop with Zephyr's eventfd rather
 * than the POSIX API, whose time functions clash with Atom's wiring.cpp.
 */
#pragma once

#define CHIP_SYSTEM_CONFIG_USE_ZEPHYR_EVENTFD 1
