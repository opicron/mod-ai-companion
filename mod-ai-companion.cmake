# Runs inline with the modules target configuration (see modules/CMakeLists.txt).
if(TARGET modules)
    # nlohmann/json, bundled so the module does not depend on another module's copy.
    target_include_directories(modules PRIVATE ${CMAKE_CURRENT_LIST_DIR}/deps)

    # cpp-httplib is header-only and lives in src/. It is included with a
    # namespace rename (see AICompanionLlm.cpp) so it cannot collide with the
    # copies other modules bundle.
    if(NOT WIN32)
        target_link_libraries(modules PRIVATE pthread)
    else()
        target_link_libraries(modules PRIVATE ws2_32 crypt32)
    endif()

    message(STATUS "[mod-ai-companion] configured")
endif()
