#  Copyright 2027 Yurun Zi
#  SPDX-License-Identifier: Apache-2.0

set(actions_dir "${CMAKE_CURRENT_LIST_DIR}")
set(actions_root "${CMAKE_BINARY_DIR}/altraw/src/python")
set(actions_downloads "${CMAKE_BINARY_DIR}/python-downloads")
if(WIN32 AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(AMD64|amd64|x86_64)$")
    set(actions_system windows)
    set(actions_exe python.exe)
elseif(APPLE AND CMAKE_SYSTEM_PROCESSOR STREQUAL "arm64")
    set(actions_system macos)
    set(actions_exe bin/python3.13)
    if(ALCEDO_MACOS_BUNDLE)
        set(actions_root "${CMAKE_BINARY_DIR}/altraw/src/${ALCEDO_MACOS_BUNDLE_NAME}.app/Contents/Resources/python")
    endif()
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR STREQUAL "x86_64")
    set(actions_system linux)
    set(actions_exe bin/python3.13)
else()
    message(FATAL_ERROR "No locked Python runtime for ${CMAKE_SYSTEM_NAME} ${CMAKE_SYSTEM_PROCESSOR}")
endif()

# Keep the check independent of editable requirements or pip configuration files.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${actions_dir}/lock.json")
file(READ "${actions_dir}/lock.json" locks)
foreach(package IN ITEMS numpy pillow)
    string(JSON url GET "${locks}" ${actions_system} ${package} url)
    string(JSON hash GET "${locks}" ${actions_system} ${package} sha256)
    get_filename_component(wheel "${url}" NAME)
    set(actions_${package} "${wheel}")
    string(TOUPPER "${package}" key)
    target_compile_definitions(PythonActionsRuntime PRIVATE
        "ALTRAW_${key}_WHEEL=\"${wheel}\"" "ALTRAW_${key}_SHA256=\"${hash}\"")
endforeach()

set(sdk_dir "${CMAKE_SOURCE_DIR}/python")
set(sdk_wheel "${CMAKE_BINARY_DIR}/altraw-1.0.0-py3-none-any.whl")
add_custom_command(OUTPUT "${CMAKE_BINARY_DIR}/python-runtime.stamp" "${sdk_wheel}"
    COMMAND "${CMAKE_COMMAND}" "-Dsystem=${actions_system}" "-Droot=${actions_root}"
            "-Dbundle=${ALCEDO_MACOS_BUNDLE}" "-Didentity=${ALCEDO_MACOS_CODESIGN_IDENTITY}"
            "-Dsign_options=${ALCEDO_MACOS_CODESIGN_OPTIONS}" "-Dtimestamp=${ALCEDO_MACOS_CODESIGN_TIMESTAMP}"
            "-Ddownloads=${actions_downloads}" -P "${actions_dir}/stage.cmake"
    COMMAND "${actions_root}/${actions_exe}" -I -B "${actions_dir}/sdk.py" "${sdk_wheel}"
            --stage "${actions_root}"
    COMMAND "${actions_root}/${actions_exe}" -I -B "${actions_dir}/verify.py" "${actions_root}"
    COMMAND "${CMAKE_COMMAND}" -E touch "${CMAKE_BINARY_DIR}/python-runtime.stamp"
    DEPENDS "${actions_dir}/lock.json" "${actions_dir}/stage.cmake" "${actions_dir}/verify.py"
            "${actions_dir}/sdk.py" "${CMAKE_SOURCE_DIR}/LICENSE" "${sdk_dir}/README.md"
            "${sdk_dir}/altraw/__init__.py" "${sdk_dir}/altraw/_rpc.py"
            "${sdk_dir}/altraw/_session.py" "${sdk_dir}/altraw/_photo.py"
    COMMENT "Verify and unpack the private CPython runtime and binary wheels"
    VERBATIM)
add_custom_target(PythonActionsFiles DEPENDS "${CMAKE_BINARY_DIR}/python-runtime.stamp" "${sdk_wheel}")
add_dependencies(alcedo_main PythonActionsFiles)
add_dependencies(alcedo_cli PythonActionsFiles)

# Compile the digests of the exact resources that the build copies beside the host.
get_filename_component(actions_resources "${actions_root}" DIRECTORY)
set(extensions_root "${actions_resources}/extensions")
set(portrait_id org.altraw.portrait)
set(portrait_hashes "")
foreach(file IN ITEMS main.py manifest.json tools.json messages.json portrait.svg)
    set(source "${CMAKE_SOURCE_DIR}/plugins/${portrait_id}/${file}")
    configure_file("${source}" "${extensions_root}/${portrait_id}/${file}" COPYONLY)
    file(SHA256 "${source}" digest)
    string(APPEND portrait_hashes "{\"${file}\", \"${digest}\"},")
endforeach()
file(CONFIGURE OUTPUT "${CMAKE_BINARY_DIR}/installed_extensions.inc"
     CONTENT "{\"${portrait_id}\", {${portrait_hashes}}},\n")
target_include_directories(PythonActionsRuntime PRIVATE "${CMAKE_BINARY_DIR}")

function(install_python_actions destination)
    set(path "\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${destination}/python")
    # The macOS bundle install already includes its signed Resources directory.
    if(NOT (APPLE AND ALCEDO_MACOS_BUNDLE))
        install(DIRECTORY "${extensions_root}/${portrait_id}" DESTINATION "${destination}/extensions")
        install(DIRECTORY "${actions_root}/" DESTINATION "${destination}/python"
                USE_SOURCE_PERMISSIONS)
    endif()
    install(CODE "
        get_filename_component(installed_python \"${path}\" ABSOLUTE)
        execute_process(COMMAND \"\${installed_python}/${actions_exe}\" -I -B
            \"${actions_dir}/verify.py\" \"\${installed_python}\" COMMAND_ERROR_IS_FATAL ANY)")
endfunction()
