# From Flycast, changed for Deadcast by tyrannotorus since 2026-10-30: https://github.com/tyrannotorus/emulator-dreamcast-deadcast
target_sources(${PROJECT_NAME} PRIVATE
        audiobackend_alsa.cpp
        audiobackend_null.cpp
        audiobackend_sdl2.cpp
        audiostream.cpp
        audiostream.h)
