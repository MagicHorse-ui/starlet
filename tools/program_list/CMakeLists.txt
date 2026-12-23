# Merges program lists for a port to ship (docs/GLES-renderer.md); built on request.
add_executable(starlet-program-list EXCLUDE_FROM_ALL program_list.cpp "${PROJECT_SOURCE_DIR}/src/gx/gles/program_list.cpp")
target_link_libraries(starlet-program-list PRIVATE starlet_gx)
