# Everything but the main loop, so that it can be tested
add_library(finkit_stream)

target_sources(
  finkit_stream
  PUBLIC FILE_SET CXX_MODULES FILES stream.cppm
  PRIVATE stream.cpp)

target_link_libraries(finkit_stream PUBLIC redis++::redis++_static)

target_compile_features(finkit_stream PUBLIC cxx_std_20)

add_library(finkit::stream ALIAS finkit_stream)

add_executable(finkit-stream main.cpp)

target_link_libraries(finkit-stream PRIVATE finkit::stream)
