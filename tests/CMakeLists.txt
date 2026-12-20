#  SPDX-License-Identifier: MIT
#
#  ES-DE Frontend
#  CMakeLists.txt (tests)
#
#  Automated unit test targets for CTest.
#

include_directories(${COMMON_INCLUDE_DIRS})

add_executable(es-de-tests
    ${CMAKE_CURRENT_SOURCE_DIR}/FileSystemUtilTests.cpp
    ${PROJECT_SOURCE_DIR}/es-core/src/Log.cpp
    ${PROJECT_SOURCE_DIR}/es-core/src/utils/FileSystemUtil.cpp
    ${PROJECT_SOURCE_DIR}/es-core/src/utils/StringUtil.cpp
)

if(APPLE)
    target_link_libraries(es-de-tests PRIVATE
        ${PROJECT_SOURCE_DIR}/libicudata.78.dylib
        ${PROJECT_SOURCE_DIR}/libicui18n.78.dylib
        ${PROJECT_SOURCE_DIR}/libicuuc.78.dylib
    )
    set_target_properties(es-de-tests PROPERTIES BUILD_RPATH "${PROJECT_SOURCE_DIR};@executable_path")
elseif(WIN32)
    target_link_libraries(es-de-tests PRIVATE
        ${PROJECT_SOURCE_DIR}/icudt.lib
        ${PROJECT_SOURCE_DIR}/icuin.lib
        ${PROJECT_SOURCE_DIR}/icuuc.lib
    )
else()
    target_link_libraries(es-de-tests PRIVATE ${ICU_LIBRARIES})
endif()

add_test(NAME FileSystemUtilTests COMMAND es-de-tests)
