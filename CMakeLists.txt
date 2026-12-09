cmake_minimum_required(VERSION 3.16.0)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(esp32-talk)
# libopus (esphome/micro-opus) trips a false-positive -Wmaybe-uninitialized in silk/NLSF2A.c under
# IDF's -Werror=all. Silence that one warning for the libopus target only. (Spelled differently from
# the global -Wno-error=maybe-uninitialized in platformio.ini, which PlatformIO would de-duplicate
# and so place before -Werror=all, where it has no effect.)
idf_component_get_property(opus_lib esphome__micro-opus COMPONENT_LIB)
target_compile_options(${opus_lib} PRIVATE -Wno-maybe-uninitialized)
