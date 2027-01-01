# SPDX-FileCopyrightText: Copyright 2026 Lichii Project
# SPDX-License-Identifier: GPL-3.0-or-later

add_executable(save_backups_tests
    save_backups.cpp
    ../../frontend_common/save_files.cpp
    ../../qt_common/util/save_backups.cpp
)
target_include_directories(save_backups_tests PRIVATE ../..)
target_link_libraries(save_backups_tests PRIVATE
    common QuaZip::QuaZip ZLIB::ZLIB OpenSSL::Crypto
    Qt6::Core Qt6::Test
    ${PLATFORM_LIBRARIES}
)
add_test(NAME save_backups COMMAND save_backups_tests)

add_executable(console_saves_tests
    console_saves.cpp
    ../../frontend_common/save_files.cpp
    ../../qt_common/util/console_saves.cpp
    ../../qt_common/util/save_backups.cpp
)
target_include_directories(console_saves_tests PRIVATE ../..)
target_link_libraries(console_saves_tests PRIVATE
    common QuaZip::QuaZip ZLIB::ZLIB OpenSSL::Crypto
    Qt6::Core Qt6::Test
    ${PLATFORM_LIBRARIES}
)
add_test(NAME console_saves COMMAND console_saves_tests)

add_executable(save_manager_tests
    save_manager.cpp
    ../../lichii/save_manager.cpp
    ../../lichii/save_manager.h
)
target_include_directories(save_manager_tests PRIVATE ../..)
target_link_libraries(save_manager_tests PRIVATE
    qt_common frontend_common core common video_core Qt6::Core Qt6::Widgets Qt6::Test
    ${PLATFORM_LIBRARIES}
)
# needed for vma
if (NOT MSVC)
    target_compile_options(save_manager_tests PRIVATE
        -Wno-conversion -Wno-unused-variable -Wno-unused-parameter
        -Wno-missing-field-initializers)
endif()
add_test(NAME save_manager COMMAND save_manager_tests)
