# The AG32 images that the C5 programs over SWD (hdl repo
# docs/FIRMWARE_UPDATE.md): the MCU firmware, the bitstream and the SRAM flash
# loader, with their manifest. hdl repo scripts/ag32_release.sh packs them
# into a release directory, which the AG32_RELEASE_DIR environment variable
# names. There is no default, so neither repository assumes where the other is
# checked out, and nothing generated is committed to this repository.
idf_component_register(SRCS "ag32_images.cpp"
                    INCLUDE_DIRS "."
                    PRIV_REQUIRES mbedtls log)

set(release_dir "$ENV{AG32_RELEASE_DIR}")
if(NOT release_dir)
    message(FATAL_ERROR "AG32_RELEASE_DIR is not set: point it at the directory that the hdl repo's "
                        "scripts/ag32_release.sh wrote (by default its build/ag32_release)")
endif()
if(NOT EXISTS "${release_dir}/manifest.json")
    message(FATAL_ERROR "no AG32 release in AG32_RELEASE_DIR (${release_dir}): run the hdl repo's scripts/ag32_release.sh")
endif()

idf_build_get_property(python PYTHON)

set(images "${release_dir}/ag32_firmware.bin" "${release_dir}/ag32_bitstream.bin" "${release_dir}/ag32_loader.bin")
add_custom_command(OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/ag32_manifest.inc
                   COMMAND ${python} ${CMAKE_CURRENT_SOURCE_DIR}/gen_manifest.py
                           ${release_dir} ${CMAKE_CURRENT_BINARY_DIR}/ag32_manifest.inc
                   DEPENDS ${release_dir}/manifest.json ${images} gen_manifest.py
                   VERBATIM)
add_custom_target(ag32_manifest DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/ag32_manifest.inc)
add_dependencies(${COMPONENT_LIB} ag32_manifest)
target_include_directories(${COMPONENT_LIB} PRIVATE ${CMAKE_CURRENT_BINARY_DIR})

# Embedded as _binary_ag32_<item>_bin_start/_end, without a terminator.
foreach(image ${images})
    target_add_binary_data(${COMPONENT_LIB} ${image} BINARY)
endforeach()
