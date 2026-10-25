# The boilerplate below has to be in this order for CMake to work. The
# production app is main/ with the shared components in components/; the
# bring-up hw-test is its own project in test_apps/hw_test.
cmake_minimum_required(VERSION 3.22)

# The version reported to the PC: the release number and the commit, as the
# AG32 firmware does. esp_app_get_description() returns it.
set(FV2_RELEASE "0.1.0")
execute_process(COMMAND git rev-parse --short=7 HEAD
                WORKING_DIRECTORY "${CMAKE_CURRENT_LIST_DIR}"
                OUTPUT_VARIABLE FV2_COMMIT
                OUTPUT_STRIP_TRAILING_WHITESPACE
                ERROR_QUIET)
if(FV2_COMMIT)
    set(PROJECT_VER "${FV2_RELEASE}+g${FV2_COMMIT}")
else()
    set(PROJECT_VER "${FV2_RELEASE}")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# Build only main and what it requires, not every component found.
idf_build_set_property(MINIMAL_BUILD ON)

project(facial_v2_c5)
