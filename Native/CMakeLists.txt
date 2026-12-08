cmake_minimum_required(VERSION 3.24)
project(EnergyStar LANGUAGES CXX RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

set(ENERGYSTAR_VERSION "2.0.0" CACHE STRING "EnergyStar display version")
string(REGEX MATCH "^([0-9]+)\\.([0-9]+)\\.([0-9]+)" _ver_match "${ENERGYSTAR_VERSION}")
if(_ver_match)
  set(ENERGYSTAR_VER_MAJOR "${CMAKE_MATCH_1}")
  set(ENERGYSTAR_VER_MINOR "${CMAKE_MATCH_2}")
  set(ENERGYSTAR_VER_PATCH "${CMAKE_MATCH_3}")
else()
  set(ENERGYSTAR_VER_MAJOR 2)
  set(ENERGYSTAR_VER_MINOR 0)
  set(ENERGYSTAR_VER_PATCH 0)
endif()

add_compile_definitions(
  UNICODE
  _UNICODE
  WIN32_LEAN_AND_MEAN
  NOMINMAX
  _WIN32_WINNT=0x0A00
)
add_compile_options(/W4 /EHsc /utf-8 "$<$<CONFIG:Release>:/O2;/guard:cf>")

set(ICON_FILE "${CMAKE_SOURCE_DIR}/../Assets/EnergyStar.ico")
configure_file(Shared/Version.h.in "${CMAKE_BINARY_DIR}/Version.h" @ONLY)
configure_file(Assets/EnergyStar.rc.in "${CMAKE_BINARY_DIR}/EnergyStar.rc" @ONLY)
configure_file("${CMAKE_SOURCE_DIR}/UI/UI.rc.in" "${CMAKE_BINARY_DIR}/UI.rc" @ONLY)
configure_file("${CMAKE_SOURCE_DIR}/Assets/UI.manifest" "${CMAKE_BINARY_DIR}/UI.manifest" COPYONLY)
configure_file("${CMAKE_SOURCE_DIR}/UI/Resource.h" "${CMAKE_BINARY_DIR}/Resource.h" COPYONLY)

add_library(EnergyStarCore STATIC Core/Core.cpp)
target_include_directories(EnergyStarCore PUBLIC "${CMAKE_SOURCE_DIR}")

add_executable(EnergyStar WIN32
  Main.cpp
  UI/UI.cpp
  Service/Service.cpp
  Agent/Agent.cpp
  "${CMAKE_BINARY_DIR}/UI.rc"
  "${CMAKE_BINARY_DIR}/EnergyStar.rc"
)
target_link_libraries(EnergyStar PRIVATE EnergyStarCore Comctl32 Shell32 Ole32 Advapi32 Wtsapi32 Userenv)
target_include_directories(EnergyStar PRIVATE "${CMAKE_BINARY_DIR}")
target_link_options(EnergyStar PRIVATE /MANIFEST:NO /OPT:REF /DYNAMICBASE /NXCOMPAT /HIGHENTROPYVA "$<$<CONFIG:Release>:/GUARD:CF>")

set_target_properties(EnergyStar PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
  RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}/bin"
)

include(CTest)
if(BUILD_TESTING)
  add_executable(EnergyStarTests Tests/CoreTests.cpp)
  target_link_libraries(EnergyStarTests PRIVATE EnergyStarCore)
  set_target_properties(EnergyStarTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/tests"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}/tests"
  )
  add_test(NAME EnergyStarCoreTests COMMAND EnergyStarTests)
endif()
