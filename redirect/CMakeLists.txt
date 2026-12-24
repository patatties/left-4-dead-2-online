add_library(redirect SHARED redirect.cpp vfs.cpp)
set_target_properties(redirect PROPERTIES OUTPUT_NAME l4d2mod_redirect)
target_link_libraries(redirect PRIVATE kernel32 user32 advapi32 bcrypt)

# Test-only fake game (never shipped): exercises the redirect rules without starting L4D2.
add_executable(fakegame tests/fakegame.cpp)
target_link_libraries(fakegame PRIVATE advapi32)
set_target_properties(fakegame PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/tests)
add_library(latedll SHARED tests/latedll.cpp)
set_target_properties(latedll PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/tests)
# Test-only stand-in for steam.exe (never shipped): the launcher's "start Steam and wait for the login" route.
add_executable(fakesteam WIN32 tests/fakesteam.cpp)
target_link_libraries(fakesteam PRIVATE advapi32)
set_target_properties(fakesteam PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/tests)
