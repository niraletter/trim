cmake_minimum_required(VERSION 3.21)
project(trim LANGUAGES CXX)

include(GNUInstallDirs)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

if(WIN32)
  find_package(Qt6 REQUIRED COMPONENTS Core Gui Widgets Qml Quick QuickControls2 Multimedia)
else()
  find_package(Qt6 REQUIRED COMPONENTS Core Gui Qml Quick QuickControls2 Multimedia DBus Test)
endif()

# Everything but main.cpp, shared by the app and the tests, so each source
# compiles once and a new file in src/ needs no line here.
file(GLOB trim_sources CONFIGURE_DEPENDS src/*.cpp src/*.h)
list(REMOVE_ITEM trim_sources ${CMAKE_SOURCE_DIR}/src/main.cpp)
if(WIN32)
  list(REMOVE_ITEM trim_sources
    ${CMAKE_SOURCE_DIR}/src/portalfilepicker.cpp
    ${CMAKE_SOURCE_DIR}/src/portalfilepicker.h)
else()
  list(REMOVE_ITEM trim_sources
    ${CMAKE_SOURCE_DIR}/src/nativefilepicker.cpp
    ${CMAKE_SOURCE_DIR}/src/nativefilepicker.h)
endif()

add_library(trim_core STATIC ${trim_sources})
target_include_directories(trim_core PUBLIC src)
target_link_libraries(trim_core PUBLIC
  Qt6::Core Qt6::Gui Qt6::Qml Qt6::Quick Qt6::QuickControls2 Qt6::Multimedia)
if(WIN32)
  target_link_libraries(trim_core PUBLIC Qt6::Widgets dxgi)
else()
  target_link_libraries(trim_core PUBLIC Qt6::DBus)
endif()
if(MSVC)
  target_compile_options(trim_core PUBLIC /W4)
else()
  target_compile_options(trim_core PUBLIC -Wall -Wextra)
endif()

if(WIN32)
  add_executable(trim WIN32 src/main.cpp src/resources.qrc)
else()
  add_executable(trim src/main.cpp src/resources.qrc)
endif()
target_link_libraries(trim PRIVATE trim_core)

install(TARGETS trim RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
if(NOT WIN32)
  install(FILES packaging/trim.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
  install(FILES packaging/trim.svg DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps)

  # The tests read the QML they drive straight from src/, beside this file.
  enable_testing()
  add_executable(trim_tests tests/trim_tests.cpp)
  target_link_libraries(trim_tests PRIVATE trim_core Qt6::Test)
  # GCC on aarch64 notes that passing a std::pair changed ABI in GCC 10.1, which
  # only matters when linking against objects built by GCC 9 or older.
  if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    target_compile_options(trim_tests PRIVATE -Wno-psabi)
  endif()
  add_test(NAME trim_tests COMMAND trim_tests)
  set_tests_properties(trim_tests PROPERTIES ENVIRONMENT QT_QPA_PLATFORM=offscreen)
endif()
