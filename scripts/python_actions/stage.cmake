#  Copyright 2027 Yurun Zi
#  SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.21)
file(READ "${CMAKE_CURRENT_LIST_DIR}/lock.json" locks)
file(MAKE_DIRECTORY "${downloads}")
foreach(package IN ITEMS cpython numpy pillow)
    string(JSON url GET "${locks}" ${system} ${package} url)
    string(JSON hash GET "${locks}" ${system} ${package} sha256)
    get_filename_component(name "${url}" NAME)
    set(${package} "${downloads}/${name}")
    # CMake checks the digest of existing downloads before reusing them offline.
    file(DOWNLOAD "${url}" "${${package}}" EXPECTED_HASH "SHA256=${hash}" TLS_VERIFY ON TIMEOUT 300)
endforeach()

get_filename_component(parent "${root}" DIRECTORY)
if(NOT root STREQUAL "${parent}/python" OR NOT IS_ABSOLUTE "${root}")
    message(FATAL_ERROR "Expected the absolute build path to the private python directory")
endif()
file(REMOVE_RECURSE "${root}")
file(ARCHIVE_EXTRACT INPUT "${cpython}" DESTINATION "${parent}")
if(system STREQUAL "windows")
    set(site "${root}/Lib/site-packages")
    file(GLOB_RECURSE symbols "${root}/*.pdb")
    if(symbols)
        file(REMOVE ${symbols})
    endif()
else()
    set(site "${root}/lib/python3.13/site-packages")
endif()
# Both locked wheels contain only site-packages entries, including their native libraries
# and dist-info licenses. No installer, dependency resolution or build hooks are needed.
foreach(wheel IN ITEMS "${numpy}" "${pillow}")
    file(ARCHIVE_EXTRACT INPUT "${wheel}" DESTINATION "${site}")
endforeach()

# codesign --deep does not find extension modules in Resources. Sign them before the app.
if(system STREQUAL "macos" AND bundle AND NOT "${identity}" STREQUAL "")
    set(time_option --timestamp=none)
    if(timestamp)
        set(time_option --timestamp)
    endif()
    file(GLOB_RECURSE libraries "${root}/*.dylib" "${root}/*.so")
    foreach(binary IN ITEMS ${libraries} "${root}/bin/python3.13")
        if(NOT IS_SYMLINK "${binary}")
            execute_process(COMMAND /usr/bin/codesign --force ${sign_options} --sign "${identity}"
                            ${time_option} "${binary}" COMMAND_ERROR_IS_FATAL ANY)
        endif()
    endforeach()
endif()
