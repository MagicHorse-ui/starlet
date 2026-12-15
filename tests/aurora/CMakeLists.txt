add_executable(starlet_aurora_texture_convert_tests texture_convert_tests.cpp
               "${PROJECT_SOURCE_DIR}/integrations/aurora/starlet_backend/texture_convert.cpp")
target_include_directories(starlet_aurora_texture_convert_tests PRIVATE
                           "${PROJECT_SOURCE_DIR}/integrations/aurora/starlet_backend")
target_link_libraries(starlet_aurora_texture_convert_tests PRIVATE starlet_gx)
add_test(NAME starlet_aurora_texture_convert COMMAND starlet_aurora_texture_convert_tests)

add_executable(starlet_aurora_texture_writes_tests texture_writes_tests.cpp)
target_compile_features(starlet_aurora_texture_writes_tests PRIVATE cxx_std_17)
target_include_directories(starlet_aurora_texture_writes_tests PRIVATE
                           "${PROJECT_SOURCE_DIR}/integrations/aurora/starlet_backend")
add_test(NAME starlet_aurora_texture_writes COMMAND starlet_aurora_texture_writes_tests)

add_executable(starlet_aurora_direct_limits_tests direct_limits_tests.cpp)
target_include_directories(starlet_aurora_direct_limits_tests PRIVATE
                           "${PROJECT_SOURCE_DIR}/integrations/aurora/starlet_backend")
target_link_libraries(starlet_aurora_direct_limits_tests PRIVATE starlet_gx)
add_test(NAME starlet_aurora_direct_limits COMMAND starlet_aurora_direct_limits_tests)

add_executable(starlet_aurora_ui_blur_tests ui_blur_tests.cpp)
target_compile_features(starlet_aurora_ui_blur_tests PRIVATE cxx_std_17)
target_include_directories(starlet_aurora_ui_blur_tests PRIVATE
                           "${PROJECT_SOURCE_DIR}/integrations/aurora/starlet_backend")
add_test(NAME starlet_aurora_ui_blur COMMAND starlet_aurora_ui_blur_tests)

add_executable(starlet_aurora_rmlui_recording_tests rmlui_recording_tests.cpp
               "${PROJECT_SOURCE_DIR}/integrations/aurora/starlet_backend/rmlui_recording.cpp")
target_compile_features(starlet_aurora_rmlui_recording_tests PRIVATE cxx_std_17)
target_include_directories(starlet_aurora_rmlui_recording_tests PRIVATE
                           "${PROJECT_SOURCE_DIR}/integrations/aurora/starlet_backend")
add_test(NAME starlet_aurora_rmlui_recording COMMAND starlet_aurora_rmlui_recording_tests)
