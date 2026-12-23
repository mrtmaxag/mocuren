# ESP32-S3 N16R8 INMP441 streamer
cmake_minimum_required(VERSION 3.16.0)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# Build only "main" and the components it actually requires. This keeps the
# clean build much shorter on slow machines and reduces the image size.
idf_build_set_property(MINIMAL_BUILD ON)

project(microphone_test)
