# The embedding build can supply its selected observation service.
set(CODEX_OBSERVATION_SOURCE "" CACHE PATH "Local vnm_filesystem_observation source override")
if(NOT TARGET vnm_framework::vnm_filesystem_observation)
    if(CODEX_OBSERVATION_SOURCE)
        add_subdirectory("${CODEX_OBSERVATION_SOURCE}" "${CMAKE_CURRENT_BINARY_DIR}/filesystem_observation")
    else()
        find_package(vnm_filesystem_observation CONFIG QUIET)
        if(NOT TARGET vnm_framework::vnm_filesystem_observation)
            include(FetchContent)
            FetchContent_Declare(vnm_filesystem_observation
                GIT_REPOSITORY https://github.com/Varinomics/vnm_filesystem_observation.git
                GIT_TAG master
                GIT_SHALLOW TRUE)
            FetchContent_MakeAvailable(vnm_filesystem_observation)
        endif()
    endif()
endif()
find_package(Qt6 6.12 REQUIRED COMPONENTS Core)
logonomic_cli_addon_add_filesystem_observer()
