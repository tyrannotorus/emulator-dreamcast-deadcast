# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright 2026 tyrannotorus, from Deadcast (built on Flycast): https://github.com/tyrannotorus/emulator-dreamcast-deadcast
target_sources(${PROJECT_NAME} PRIVATE
        codecache.cpp
        codecache.h
        device.cpp
        discs.cpp
        device.h
        link.cpp
        link.h
        link_bluetooth.cpp
        link_core.h
        link_usb.cpp
        menu.cpp
        menu.h
        netplay.cpp
        netplay.h
        osd.cpp
        osd.h
        profiler.cpp
        profiler.h
        rows.cpp
        rows.h
        shaders.h
        uploadworker.cpp
        uploadworker.h
        waitloops.cpp
        waitloops.h
        mmuwindows.cpp
        mmuwindows.h)
