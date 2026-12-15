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

    # HTTPS for hosted model providers. The core already needs OpenSSL, so this is normally found.
    find_package(OpenSSL QUIET COMPONENTS Crypto SSL)
    if(OpenSSL_FOUND)
        target_compile_definitions(modules PRIVATE AICOMPANION_HTTPS)
        target_link_libraries(modules PRIVATE OpenSSL::SSL OpenSSL::Crypto)
        message(STATUS "[mod-ai-companion] HTTPS enabled")
    else()
        message(STATUS "[mod-ai-companion] OpenSSL not found: only http:// endpoints will work")
    endif()

    message(STATUS "[mod-ai-companion] configured")
endif()
