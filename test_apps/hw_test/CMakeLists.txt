# facial_v2 C5 hw-test app (board bring-up stages 5 to 7). It shares the
# firmware components of the production app in ../../components.
cmake_minimum_required(VERSION 3.22)

set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../components")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# Build only main and what it requires, not every component found.
idf_build_set_property(MINIMAL_BUILD ON)

project(facial_v2_c5_hw_test)
