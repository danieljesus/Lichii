# SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
# SPDX-License-Identifier: GPL-3.0-or-later

add_executable(qt_profile_select_tests
    profile_select.cpp
    ../../lichii/applets/qt_profile_select.cpp
    ../../lichii/spotlight/big_picture.cpp
    ../../lichii/spotlight/dialog.cpp
    ../../lichii/spotlight/theme.cpp
    ../../lichii/spotlight/widgets.cpp
    ../../lichii/util/controller_navigation.cpp
)
target_include_directories(qt_profile_select_tests PRIVATE ../..)
target_link_libraries(qt_profile_select_tests PRIVATE
    common core frontend_common input_common video_core Qt6::Widgets Qt6::Test SDL3::SDL3
    ${PLATFORM_LIBRARIES}
)
if(NOT MSVC)
    target_compile_options(qt_profile_select_tests PRIVATE -Wno-unused-variable)
endif()
add_test(NAME qt_profile_select COMMAND qt_profile_select_tests)
set_tests_properties(qt_profile_select PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 30)
