add_library(starlet_ios STATIC
    bluetooth.cpp
    di.cpp
    es.cpp
    fs.cpp
    kernel.cpp
    stm.cpp
    title.cpp)
add_library(starlet::ios ALIAS starlet_ios)
target_include_directories(starlet_ios PUBLIC "${PROJECT_SOURCE_DIR}/include")
target_compile_features(starlet_ios PUBLIC cxx_std_17)
set_target_properties(starlet_ios PROPERTIES CXX_EXTENSIONS OFF)
target_link_libraries(starlet_ios PUBLIC starlet::disc)
