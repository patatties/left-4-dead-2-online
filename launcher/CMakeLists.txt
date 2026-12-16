# Builds the launcher stub and the redirect DLL (32-bit, like left4dead2.exe).
# Output layout = mod package layout: <build>/package/{launcher/, display/, twofly.json}
cmake_minimum_required(VERSION 3.20)
project(l4d2mod_native LANGUAGES C CXX RC)

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 4)
  message(FATAL_ERROR "Build for x86 (32-bit): left4dead2.exe is 32-bit. Use build.cmd.")
endif()

set(MOD_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/..)
file(READ ${MOD_ROOT}/twofly.json TWOFLY_JSON)
string(JSON L4D2MOD_VERSION GET ${TWOFLY_JSON} version)
execute_process(COMMAND git -C ${MOD_ROOT} rev-parse --short HEAD
  OUTPUT_VARIABLE L4D2MOD_COMMIT OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
if(NOT L4D2MOD_COMMIT)
  set(L4D2MOD_COMMIT nogit)
endif()
option(L4D2MOD_RELEASE "Release build (version label without hash)" OFF)
# left-4-dead-2.ico is our own drawing (launcher/tools/make-icon.ps1). The private repack build passes the game's icon
# instead; that one is never committed.
set(L4D2MOD_ICON "" CACHE FILEPATH "Other .ico for the launcher (repack build only; never committed)")
if(NOT L4D2MOD_ICON)
  set(L4D2MOD_ICON "${CMAKE_CURRENT_SOURCE_DIR}/left-4-dead-2.ico")
endif()
set(L4D2MOD_PRODUCT "Left 4 Dead 2 Online launcher" CACHE STRING "ProductName in the version resource")
set(L4D2MOD_FILE_VERSION "" CACHE STRING "Override FileVersion/ProductVersion (repack build: the repack version)")
set(L4D2MOD_ORIGINAL_FILENAME "left-4-dead-2.exe" CACHE STRING "OriginalFilename in the version resource")
if(L4D2MOD_FILE_VERSION)
  set(L4D2MOD_FV "${L4D2MOD_FILE_VERSION}")
  set(L4D2MOD_FV_STRING "${L4D2MOD_FILE_VERSION}")
else()
  set(L4D2MOD_FV "${L4D2MOD_VERSION}")
  set(L4D2MOD_FV_STRING "${L4D2MOD_VERSION}+${L4D2MOD_COMMIT}")
endif()
string(REPLACE "." "," L4D2MOD_VERSION_COMMAS "${L4D2MOD_FV},0")
message(STATUS "l4d2mod version ${L4D2MOD_VERSION} (${L4D2MOD_COMMIT}) release=${L4D2MOD_RELEASE}")

set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")   # /MT: no VC++ redistributable needed
set(PKG ${CMAKE_BINARY_DIR}/package)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${PKG}/launcher)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${PKG}/launcher)
add_compile_options(/W3 /utf-8 /EHsc /O2)
add_compile_definitions(UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS)

set(L4D2MOD_ICON_LINE "1 ICON \"${L4D2MOD_ICON}\"")
configure_file(launcher.rc.in ${CMAKE_BINARY_DIR}/launcher.rc @ONLY)
configure_file(launcher.manifest ${CMAKE_BINARY_DIR}/launcher.manifest COPYONLY)

# Updater (mod\updater, owned by the updater agent): compiled here as x86 from its sources,
# because the launcher must be x86 to inject into the 32-bit game.
file(GLOB UPDATER_SOURCES ${MOD_ROOT}/updater/src/*.cpp)
add_library(l4d2updater STATIC ${UPDATER_SOURCES})
set_target_properties(l4d2updater PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
target_compile_definitions(l4d2updater PRIVATE WIN32_LEAN_AND_MEAN)

add_executable(launcher WIN32 launcher.cpp ${CMAKE_BINARY_DIR}/launcher.rc)
set_target_properties(launcher PROPERTIES OUTPUT_NAME left-4-dead-2)
target_compile_definitions(launcher PRIVATE
  L4D2MOD_VERSION="${L4D2MOD_VERSION}" L4D2MOD_COMMIT="${L4D2MOD_COMMIT}"
  L4D2MOD_RELEASE=$<IF:$<BOOL:${L4D2MOD_RELEASE}>,1,0>)
set_target_properties(launcher PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
target_link_libraries(launcher PRIVATE l4d2updater winhttp bcrypt shell32 ole32 advapi32)
target_link_options(launcher PRIVATE /MANIFEST:NO)

add_subdirectory(${MOD_ROOT}/redirect ${CMAKE_BINARY_DIR}/redirect)

# Copy the rest of the mod package next to the binaries.
add_custom_target(package_files ALL
  COMMAND ${CMAKE_COMMAND} -E copy_directory ${MOD_ROOT}/display ${PKG}/display
  COMMAND ${CMAKE_COMMAND} -E copy ${MOD_ROOT}/twofly.json ${PKG}/twofly.json
  VERBATIM)
