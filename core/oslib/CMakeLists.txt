# From Flycast, changed for Deadcast by tyrannotorus since 2026-10-30: https://github.com/tyrannotorus/emulator-dreamcast-deadcast
target_sources(${PROJECT_NAME} PRIVATE
        directory.cpp
        directory.h
        host_context.h
        http_client.cpp
        http_client.h
        i18n.cpp
        i18n.h
        oslib.cpp
        oslib.h
        resources.cpp
        resources.h
        storage.cpp
        storage.h
        unwind_info.h
        virtmem.h)
