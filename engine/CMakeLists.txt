# SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
# Embed the page scripts as C byte arrays (re-generated when they change).
foreach(_name clear_background activity drop_files)
    file(READ ${CMAKE_CURRENT_SOURCE_DIR}/${_name}.js _js HEX)
    string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," _js "${_js}")
    string(TOUPPER ${_name} _var)
    file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/${_name}_js.h
         "static const char ${_var}_JS[] = {${_js} 0};\n")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${_name}.js)
endforeach()

add_executable(prajna-engine prajna_engine.c)
target_include_directories(prajna-engine PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
set_target_properties(prajna-engine PROPERTIES C_STANDARD 11 C_EXTENSIONS ON)
target_link_libraries(prajna-engine PRIVATE PkgConfig::WPE)
install(TARGETS prajna-engine DESTINATION ${PRAJNA_PACKAGE_LIBDIR})
