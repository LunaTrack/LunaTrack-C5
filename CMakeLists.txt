# The boilerplate below has to be in this order for CMake to work. The
# production app is main/ with the shared components in components/; the
# bring-up hw-test is its own project in test_apps/hw_test.
cmake_minimum_required(VERSION 3.22)

# The build version: the release number and git describe --dirty, as the AG32
# firmware has it. esp_app_get_description() returns it; main/build_identity.cpp
# appends the ELF hash for the reported identity. git runs when CMake
# configures, so the -dirty flag can lag behind; the hash never does.
#
# --exclude=* leaves tags out: a commit after an annotated tag, such as
# v1.0.0-1-g1a2b3c4, would not fit the 32-byte version field of DEVICE_INFO.
# Keep it one argument, or the MSYS2 git expands the * to file names.
set(FV2_RELEASE "1.0.0")
execute_process(COMMAND git describe --always --dirty --abbrev=7 --exclude=*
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

project(lunatrack)
