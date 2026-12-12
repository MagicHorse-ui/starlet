add_executable(starlet_ios_tests ios_tests.cpp)
target_link_libraries(starlet_ios_tests PRIVATE starlet::ios)
add_test(NAME starlet_ios COMMAND starlet_ios_tests)
set_tests_properties(starlet_ios PROPERTIES TIMEOUT 30)
