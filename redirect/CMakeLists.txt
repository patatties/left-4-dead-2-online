add_library(redirect SHARED redirect.cpp)
set_target_properties(redirect PROPERTIES OUTPUT_NAME l4d2mod_redirect)
target_link_libraries(redirect PRIVATE kernel32)

# Test-only fake game (never shipped): exercises the redirect rules without starting L4D2.
add_executable(fakegame tests/fakegame.cpp)
set_target_properties(fakegame PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/tests)
add_library(latedll SHARED tests/latedll.cpp)
set_target_properties(latedll PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/tests)
