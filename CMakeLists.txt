# The boilerplate below has to be in this order for CMake to work. The
# production app is main/ with the shared components in components/; the
# bring-up hw-test is its own project in test_apps/hw_test.
cmake_minimum_required(VERSION 3.22)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# Build only main and what it requires, not every component found.
idf_build_set_property(MINIMAL_BUILD ON)

project(facial_v2_c5)
